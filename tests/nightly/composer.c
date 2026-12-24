/* Composer and formatting (docs/details/FEATURES.md): the harness daemon and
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
#include <signal.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* ==== Steps on the wire ================================================================ */

/* How many mention rows message `mid` has for `user` (any user, when 0). */
static long long mentioned(ui_daemon *d, uint64_t mid, uint64_t user) {
    char sql[200];
    if (user) snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM mentions WHERE message_id=%llu AND user_id=%llu", (unsigned long long)mid, (unsigned long long)user);
    else snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM mentions WHERE message_id=%llu", (unsigned long long)mid);
    return ui_db_int(d, sql);
}

/* Mention rows of `kind` (0 person, 1 here, 2 channel, 3 everyone) message `mid` has. */
static long long q_kind(ui_daemon *d, uint64_t mid, int kind) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) > 0 FROM mentions WHERE message_id=%llu AND kind=%d", (unsigned long long)mid, kind);
    return ui_db_int(d, sql);
}

/* EDIT, answered: 0, or the ERROR's code. */
static int edit_body(person *p, uint64_t ch, uint64_t mid, const char *body) {
    static uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit e = { ch, mid, ocw_slice_str(body) };
    return ocw_encode_edit(&w, p->w.version, &e) == OCW_OK ? ask(p, buf, w.len, OCW_MSG_MSG_EDITED, 0, NULL) : -1;
}

/* The newest message's id in `ch` (any author). */
static uint64_t newest(ui_daemon *d, uint64_t ch) { return newest_in(d, ch); }

/* What `p` was told about mentions outside the channel since it last read, up to a SYNC:
 * the last MENTION_UNRESOLVED into `u` (1 when one came), and a MORE's total into `more`. */
static int told_unresolved(person *p, ocw_mention_unresolved *u, int *more) {
    static uint64_t token = 1ull << 49;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (more) *more = 0;
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return -1;
    int got = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int n = ui_wire_frame(&p->w, fr, sizeof fr);
        if (n < 0 || ocw_parse_frame(fr, (size_t)n, &h, &r) != OCW_OK) return got;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return got; continue; }
        if (h.msg_type == OCW_MSG_MENTION_UNRESOLVED && u && ocw_decode_mention_unresolved(&r, u) == OCW_OK) got = 1;
        if (h.msg_type == OCW_MSG_MENTION_UNRESOLVED_MORE && more) { ocw_mention_unresolved_more m; if (ocw_decode_mention_unresolved_more(&r, &m) == OCW_OK) *more = m.total; }
    }
}

/* Whether `p`'s activity feed holds a mention of message `mid`. */
static int in_feed(person *p, uint64_t mid) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    if (ocw_encode_list_activity(&w, p->w.version, OCW_ACTF_INVOLVED) != OCW_OK) return -1;
    synced(p);
    if (ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    int seen = 0;
    for (int i = 0; i < 2000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ACTIVITY_ENTRY) { ocw_activity_entry e; if (ocw_decode_activity_entry(&r, &e) == OCW_OK && e.message_id == mid && e.kind == OCW_ACT_MENTION) seen = 1; }
        if (t == OCW_MSG_ACTIVITY) return seen;
    }
    return -1;
}

/* mentions:
 * - An @name that matches nobody stays plain text. (Server)
 * - Mentions inside a spoiler notify nobody. (Server)
 * - Mentions match display names ignoring case; removed people and the Workspace sender are not matched. (Server)
 * - A person is mentioned once per message however often named; mentions past the limit are ignored. (Server)
 * - A message mentions you when it names you, uses your id, or names a group you are in, ignoring case. (All clients)
 * - @ a group's handle mentions its members. (All clients)
 * - @group reaches each member at sending; a group handle wins over a clashing person's name. (All clients)
 * - @ counts only at a word start (e@mail is not one); names use letters, digits, . _ - up to 63. (All clients)
 * - Mentions like <@U42> from other platforms' apps work. (All clients)
 * - Mentions are found the same way for notifications and highlighting. (All clients)
 */
static void test_mentions(void) {
    flow f;
    static const char *env[] = { "OPENCHIME_DEV_SEND_RATE=0", "OPENCHIME_NOTICE_CHANNEL_CREATED=general", NULL };
    CHECK(crowd_start(&f, 40, env) == 0);
    if (!f.d) return;
    person al, bo, ca;
    CHECK(person_in(&al, f.d, "alice") == 0 && person_in(&bo, f.d, "bob") == 0 && person_in(&ca, f.d, "carol") == 0);
    uint64_t u[41];
    for (int i = 1; i <= 40; i++) { char nm[16]; snprintf(nm, sizeof nm, "user%02d", i); u[i] = user_id(f.d, nm); }
    uint64_t m;
    /* Nobody by that name: plain. Inside a spoiler: nobody. Not at a word's start: nothing. */
    CHECK(chan_post(&ca, 1, "hello @nobody-at-all") == 0 && mentioned(f.d, newest(f.d, 1), 0) == 0);
    CHECK(chan_post(&ca, 1, "secret >!@bob!<") == 0 && mentioned(f.d, newest(f.d, 1), 0) == 0);
    CHECK(chan_post(&ca, 1, "write to bob@example.com") == 0 && mentioned(f.d, newest(f.d, 1), 0) == 0);
    /* Any case, once however often; by id too. */
    CHECK(chan_post(&ca, 1, "@BOB and @bob and @Bob") == 0);
    m = newest(f.d, 1);
    CHECK(mentioned(f.d, m, bo.id) == 1);
    char idform[48];
    snprintf(idform, sizeof idform, "ping <@U%llu> please", (unsigned long long)u[1]);
    CHECK(chan_post(&ca, 1, idform) == 0 && mentioned(f.d, newest(f.d, 1), u[1]) == 1);
    /* Past the limit: the rest ignored. */
    {
        char big[2000]; size_t o = 0;
        for (int i = 1; i <= 40; i++) o += (size_t)snprintf(big + o, sizeof big - o, "@user%02d ", i);
        CHECK(chan_post(&ca, 1, big) == 0);
        CHECK(mentioned(f.d, newest(f.d, 1), 0) == 32);
    }
    /* Not the workspace's sender; not someone removed. */
    uint64_t ws = (uint64_t)ui_db_int(f.d, "SELECT id FROM users WHERE is_system=1");
    CHECK(ws != 0 && chan_post(&ca, 1, "@Workspace hello") == 0 && mentioned(f.d, newest(f.d, 1), ws) == 0);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_user ru = { u[40] };
        CHECK(ocw_encode_remove_user(&w, al.w.version, &ru) == OCW_OK && quiet(&al, buf, w.len) == 0);
    }
    CHECK(chan_post(&ca, 1, "@user40 are you there") == 0 && mentioned(f.d, newest(f.d, 1), u[40]) == 0);
    /* A group: its members, each; and its handle wins over a person called by it
     * (a username cannot clash with a handle: each refuses the other; a display name can). */
    uint64_t pair[2] = { u[1], u[2] };
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_profile sp; memset(&sp, 0, sizeof sp);
        sp.full_name = ocw_slice_str("crew");
        CHECK(ocw_encode_set_profile(&w, bo.w.version, &sp) == OCW_OK && quiet(&bo, buf, w.len) == 0);
    }
    CHECK(group_new(&al, f.d, "user05", pair, 2) == 0);                  /* a username's: refused */
    CHECK(group_new(&al, f.d, "crew", pair, 2) != 0);
    CHECK(chan_post(&ca, 1, "over to @crew") == 0);
    m = newest(f.d, 1);
    CHECK(mentioned(f.d, m, u[1]) == 1 && mentioned(f.d, m, u[2]) == 1 && mentioned(f.d, m, bo.id) == 0);
    ui_wire_close(&al.w); ui_wire_close(&bo.w); ui_wire_close(&ca.w);
    flow_end(&f);
}

/* mentions_outside:
 * - Mentioning people who are not in the channel is reported to the sender alone, with a count for groups. (All clients)
 * - The sender is told who they mentioned that is not in the conversation, and whether they can add them. (All clients)
 * - After sending, the sender alone is told who they mentioned outside the channel, up to 8 names, every time. (All clients)
 * - When a group made the total larger than the names shown, the total is given. (All clients)
 * - Someone mentioned in a public channel they are not in still sees it in their feed; in a private channel they do not. (All clients)
 */
static void test_mentions_outside(void) {
    flow f;
    static const char *env[] = { "OPENCHIME_DEV_SEND_RATE=0", NULL };
    CHECK(crowd_start(&f, 12, env) == 0);
    if (!f.d) return;
    person al, ca, bo;
    CHECK(person_in(&al, f.d, "alice") == 0 && person_in(&ca, f.d, "carol") == 0 && person_in(&bo, f.d, "bob") == 0);
    uint64_t u[13];
    for (int i = 1; i <= 12; i++) { char nm[16]; snprintf(nm, sizeof nm, "user%02d", i); u[i] = user_id(f.d, nm); }
    ocw_channel_info pub, priv;
    CHECK(ch_create(&ca, "small-public", 1, &pub) == 0 && ch_create(&ca, "small-private", 0, &priv) == 0);
    /* bob, outside the public room: carol alone is told, and that she may add him. */
    ocw_mention_unresolved un; int more = 0;
    told_unresolved(&bo, NULL, NULL);
    CHECK(chan_post(&ca, pub.channel_id, "@bob have a look") == 0);
    uint64_t m = newest(f.d, pub.channel_id);
    CHECK(told_unresolved(&ca, &un, &more) == 1 && un.count == 1 && un.who[0].user_id == bo.id && un.can_add == 1 && un.is_private == 0);
    CHECK(told_unresolved(&bo, &un, NULL) == 0);                                  /* nobody else */
    CHECK(in_feed(&bo, m) == 1);                                                  /* public: still in his feed */
    /* Every time; in a private room, said so, and not in his feed. */
    CHECK(chan_post(&ca, priv.channel_id, "@bob a private word") == 0);
    uint64_t pm = newest(f.d, priv.channel_id);
    CHECK(told_unresolved(&ca, &un, &more) == 1 && un.is_private == 1);
    CHECK(in_feed(&bo, pm) == 0);
    /* A group of twelve, none in the room: eight named, the total given. */
    uint64_t twelve[12];
    for (int i = 0; i < 12; i++) twelve[i] = u[i + 1];
    CHECK(group_new(&al, f.d, "dozen", twelve, 12) != 0);
    CHECK(chan_post(&ca, pub.channel_id, "@dozen please read") == 0);
    CHECK(told_unresolved(&ca, &un, &more) == 1 && un.count == 8 && more == 12);
    ui_wire_close(&al.w); ui_wire_close(&ca.w); ui_wire_close(&bo.w);
    flow_end(&f);
}

/* broadcast_wire:
 * - Whether @here, @channel or @everyone notified is fixed at sending; edits do not change it. (Server)
 * - @here reaches online members; @channel and @everyone reach all. (All clients)
 * - OPENCHIME_BROADCAST_MENTIONS (everyone, admins, nobody) says who may notify a large channel; from others the mention stays text. (Operator)
 * - OPENCHIME_BROADCAST_LARGE (0 to 500) sets when a channel counts as large; 0 makes every channel large. (Operator)
 * - OPENCHIME_BROADCAST_MENTIONS and OPENCHIME_BROADCAST_MENTIONS_LARGE limit @channel, @everyone and @here in large channels to admins, or nobody. (Operator)
 */
static void test_broadcast_wire(void) {
    room r;
    static const char *env[] = { "OPENCHIME_BROADCAST_MENTIONS=admins", "OPENCHIME_BROADCAST_LARGE=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info small;
    CHECK(ch_create(&r.carol, "two-of-us", 1, &small) == 0 && ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, small.channel_id, NULL) == 0);
    /* #general has four, large here: a member's @channel stays text; an admin's notifies. */
    CHECK(chan_post(&r.carol, 1, "@channel from a member") == 0);
    uint64_t m = newest(r.f.d, 1);
    CHECK(mentioned(r.f.d, m, 0) == 0);
    CHECK(chan_post(&r.dave, 1, "@channel from an admin") == 0);
    m = newest(r.f.d, 1);
    CHECK(q_kind(r.f.d, m, 2) == 1);
    /* Edited away, it still notified; a small room takes a member's @everyone. */
    CHECK(edit_body(&r.dave, 1, m, "nothing to see") == 0 && q_kind(r.f.d, m, 2) == 1);
    CHECK(chan_post(&r.carol, small.channel_id, "@everyone in here") == 0);
    CHECK(q_kind(r.f.d, newest(r.f.d, small.channel_id), 3) == 1);
    /* @here: whoever is online; bob signs out first. */
    ui_wire_close(&r.bob.w);
    CHECK(chan_post(&r.carol, small.channel_id, "@here anyone") == 0);
    CHECK(q_kind(r.f.d, newest(r.f.d, small.channel_id), 1) == 1);
    room_close(&r);
    /* 0: every channel is large; "nobody": nobody notifies one. */
    static const char *none[] = { "OPENCHIME_BROADCAST_MENTIONS=nobody", "OPENCHIME_BROADCAST_LARGE=0", NULL };
    CHECK(room_open(&r, none) == 0);
    if (!r.f.d) return;
    CHECK(ch_create(&r.carol, "tiny", 1, &small) == 0);
    CHECK(chan_post(&r.alice, small.channel_id, "@channel from the owner") == 0 && mentioned(r.f.d, newest(r.f.d, small.channel_id), 0) == 0);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* sending_app:
 * - The cue reads "Start a new message", "Edit this message. Esc to cancel", "#name is archived, read-only", "Reply", "Message <person>" or "Message #channel". (Desktop)
 * - An empty composer shows a one-line cue. (Desktop)
 * - Enter sends by default, or adds a line; Ctrl+Enter always sends and Shift+Enter always adds a line. (All clients)
 * - "When I press Enter": Send the message (default) or Start a new line; Ctrl+Enter always sends, Shift+Enter always breaks. (Desktop)
 * - Whitespace-only messages are not sent. (Desktop)
 * - Send is disabled in archived channels or with nothing to send. (Desktop)
 * - Send is ready with text or files, never in an archived channel. (Desktop)
 * - Send posts the edit, reply or message and scrolls to the bottom. (Desktop)
 * - The composer has buttons for attaching, video messages, emoji, preview, formatting, time, @ and send. (Desktop)
 * - Formatting buttons sit above the text; action buttons below. (Desktop)
 * - The composer is live only beside a conversation, thread or call chat. (Desktop)
 * - The composer shows only where you can type. (Desktop)
 */
static void test_sending_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info old;
    CHECK(ch_create(&r.carol, "dusty", 1, &old) == 0 && ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, old.channel_id, NULL) == 0 &&
          ch_update(&r.alice, old.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
    uint64_t root = 0;
    CHECK(chan_post(&r.bob, 1, "a thread to answer") == 0);
    root = newest(r.f.d, 1);
    ocw_channel_info dm;
    uint8_t b2[64]; ocw_wbuf w2; ocw_wbuf_init(&w2, b2, sizeof b2);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w2, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, b2, w2.len, OCW_MSG_CHANNEL_INFO, 0, &dm) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0);
        /* The cue, its buttons above and below; Send not ready with nothing in the box. */
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #general") &&
                        ui_tree_has(c, "composer.format.bold", NULL, 0) && ui_tree_has(c, "composer.attach", NULL, 0) &&
                        ui_tree_has(c, "composer.emoji", NULL, 0) && ui_tree_has(c, "composer.mention", NULL, 0) &&
                        ui_tree_has(c, "composer.time", NULL, 0) && ui_tree_has(c, "composer.preview", NULL, 0) &&
                        ui_tree_has(c, "composer.send", nm, sizeof nm) && !strcmp(nm, "Send, nothing to send"));
        int l, t, rr, b, l2, t2, r2, b2b, l3, t3, r3, b3;
        CHECK(item_rect(c, "composer.format.bold", &l, &t, &rr, &b) && item_rect(c, "composer", &l2, &t2, &r2, &b2b) &&
              item_rect(c, "composer.send", &l3, &t3, &r3, &b3) && b <= t2 && t3 >= b2b);
        /* Spaces alone: not sent. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "   ") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=1") == 1);
        for (int i = 0; i < 3; i++) ui_key(c, "Backspace", 0, 0);
        /* Enter sends; Shift+Enter breaks a line; Ctrl+Enter sends. */
        CHECK(ui_text(c, "first line") == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "second line") == 0 && ui_sync(c) == 0);
        CHECK(ui_tree_has(c, "composer.send", nm, sizeof nm) && !strcmp(nm, "Send"));
        CHECK(ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, 1, "first line\nsecond line") == 1);
        /* "Start a new line": Enter breaks, Ctrl+Enter sends. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.enter.1") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "one") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_text(c, "two") == 0 && ui_sync(c) == 0);
        CHECK(said(r.f.d, 1, "one") == 0);
        CHECK(ui_key(c, "Return", 1, 0) == 0 && synced_soon(c, 20) && said(r.f.d, 1, "one\ntwo") == 1);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.enter.0") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        /* Each cue: a DM, a thread, an edit, an archived room. */
        CHECK(open_conv(c, dm.channel_id) == 0 && ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message bob"));
        CHECK(open_conv(c, 1) == 0);
        char cmd[128];
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"message.%llu\",\"button\":\"right\"}", (unsigned long long)root);
        CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_click_id(c, "menu.100") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Reply"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_click_id(c, "composer") == 0 && ui_key(c, "Up", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Edit this message. Esc to cancel"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, old.channel_id) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "#dusty is archived, read-only") &&
                        ui_tree_has(c, "composer.send", nm, sizeof nm) && strcmp(nm, "Send"));
        /* Not beside a conversation: no composer (the DMs view with none picked). */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "composer", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "composer", "sending_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* What the box holds, exactly (its Markdown), into `out`. */
static const char *box(ui_client *c, char *out, size_t cap) {
    char *t = ui_tree(c);
    out[0] = 0;
    const char *k = t ? strstr(t, "\"composer\":\"") : NULL;
    if (k) {
        k += 12;
        size_t o = 0;
        for (; *k && *k != '"' && o + 1 < cap; k++) {
            if (*k == '\\' && k[1] == 'u' && k[2] && k[3] && k[4] && k[5]) {
                char hx[5] = { k[2], k[3], k[4], k[5], 0 };
                out[o++] = (char)strtol(hx, NULL, 16);
                k += 5;
                continue;
            }
            if (*k == '\\' && k[1] == 'n') { out[o++] = '\n'; k++; continue; }
            if (*k == '\\' && k[1]) k++;
            out[o++] = *k;
        }
        out[o] = 0;
    }
    free(t);
    return out;
}


/* Whether `user` is in channel `ch`. */
static long long q_member(ui_daemon *d, uint64_t ch, uint64_t user) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu", (unsigned long long)ch, (unsigned long long)user);
    return ui_db_int(d, sql);
}



/* The name message `mid`'s row is read by, scrolling the conversation up until
 * it is on screen (up to 30 notches), into `out` ("" when never found). */
static const char *msg_name_up(ui_client *c, uint64_t mid, char *out, size_t cap) {
    char id[48];
    snprintf(id, sizeof id, "message.%llu", (unsigned long long)mid);
    for (int i = 0; i < 30 && !ui_tree_has(c, id, NULL, 0); i++) { ui_wheel(c, 600, 300, 3); ui_sync(c); }
    for (int i = 0; i < 60 && !ui_tree_has(c, id, NULL, 0); i++) { ui_wheel(c, 600, 300, -3); ui_sync(c); }
    return msg_name(c, mid, out, cap);
}

/* The id of the first table card in the box ("composer.table.<slot>"), into
 * `out`; 0 when the box holds none. Slots are the editor's own, not a count. */
static int card_id(ui_client *c, char *out, size_t cap) {
    for (int k = 0; k < 16; k++) {
        snprintf(out, cap, "composer.table.%d", k);
        if (ui_tree_has(c, out, NULL, 0)) return 1;
    }
    out[0] = 0;
    return 0;
}

/* The box emptied: select everything, delete. */
static void box_clear(ui_client *c) { ui_key(c, "a", 1, 0); ui_key(c, "Backspace", 0, 0); }

/* formatting_app:
 * - Formatting buttons: Bold (Ctrl+B), Italic (Ctrl+I), Strikethrough (Ctrl+Shift+X), Code (Ctrl+Shift+C), Quote (Ctrl+Shift+9), Bulleted list (Ctrl+Shift+8), Numbered list (Ctrl+Shift+7), Insert table. (Desktop)
 * - Pressing a format again removes it; a selection stays selected. (Desktop)
 * - With no selection, formatting applies to the word at the caret, or arms the next characters typed. (Desktop)
 * - Multi-line selections are formatted line by line; quote and list buttons toggle every line, numbering 1., 2., 3. (Desktop)
 * - A new line continues a list or quote; an empty item ends it. (Desktop)
 * - Enter at the end of a formatted run leaves the formatting behind. (Desktop)
 * - Typing at the edge of a formatted word extends it. (Desktop)
 * - Formatting trims spaces from the selection and snaps a mid-word selection to whole words. (Desktop)
 * - Bold is *, italic _, strikethrough ~, code `. (All clients)
 * - Ctrl+Left, Ctrl+Right and Ctrl+Backspace move and delete by word. (Desktop)
 * - Up and Down move by wrapped line; Home and End go to the start and end. (Desktop)
 * - Ctrl+A, C, X, V, Z, and Ctrl+Shift+Z or Ctrl+Y work as expected; Shift with arrows extends the selection. (Desktop)
 * - Undo and redo keep 16 steps each. (Desktop)
 * - Tab is never typed as text; control characters are ignored. (Desktop)
 */
static void test_formatting_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char bx[600];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* Each button's mark, on the word at the caret; again, off. */
        static const struct { const char *id, *want; } F[] = {
            { "composer.format.bold", "*word*" }, { "composer.format.italic", "_word_" },
            { "composer.format.strike", "~word~" }, { "composer.format.code", "`word`" },
        };
        for (size_t i = 0; i < sizeof F / sizeof F[0]; i++) {
            box_clear(c);
            CHECK(ui_text(c, "word") == 0 && ui_click_id(c, F[i].id) == 0 && ui_sync(c) == 0);
            CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), F[i].want));
            CHECK(ui_click_id(c, F[i].id) == 0 && ui_sync(c) == 0);
            CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "word"));
        }
        /* The shortcuts, on a selection: whole words, spaces trimmed. */
        box_clear(c);
        CHECK(ui_text(c, "some words here ") == 0);
        CHECK(ui_key(c, "Home", 0, 0) == 0);
        for (int i = 0; i < 7; i++) ui_key(c, "Right", 0, 1);                 /* "some wo": a word and a half */
        CHECK(ui_key(c, "b", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "*some words* here "));
        CHECK(ui_key(c, "i", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "_") != NULL);              /* still selected: italic too */
        /* Armed with nothing selected: the next letters typed. */
        box_clear(c);
        CHECK(ui_text(c, "plain ") == 0 && ui_key(c, "b", 1, 0) == 0 && ui_text(c, "loud") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "plain *loud*"));
        /* Typing at its edge extends it; Enter at its end leaves it behind. */
        CHECK(ui_text(c, "er") == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "after") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "plain *louder*\nafter"));
        /* Lists: every line, numbered; a new line continues; an empty item ends it. */
        box_clear(c);
        CHECK(ui_text(c, "alpha") == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "beta") == 0);
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_click_id(c, "composer.format.numbers") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "1. alpha\n2. beta"));
        CHECK(ui_key(c, "End", 1, 0) == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "gamma") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "1. alpha\n2. beta\n3. gamma"));
        CHECK(ui_key(c, "Return", 0, 1) == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "out") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "\nout") && !strstr(bx, "4."));
        box_clear(c);
        CHECK(ui_text(c, "quoted") == 0 && ui_key(c, "9", 1, 1) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "> quoted"));
        box_clear(c);
        CHECK(ui_text(c, "item") == 0 && ui_key(c, "8", 1, 1) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "- item"));
        /* Words: Ctrl+Backspace takes one; Ctrl+Left moves by one. */
        box_clear(c);
        CHECK(ui_text(c, "one two three") == 0 && ui_key(c, "Backspace", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "one two "));
        CHECK(ui_key(c, "Left", 1, 0) == 0 && ui_text(c, "X") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "one Xtwo "));
        /* Cut, paste, undo, redo; Tab types nothing. */
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_key(c, "x", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), ""));
        CHECK(ui_key(c, "v", 1, 0) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "one Xtwo one Xtwo "));
        CHECK(ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "one Xtwo "));
        CHECK(ui_key(c, "y", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "one Xtwo one Xtwo "));
        CHECK(ui_key(c, "Tab", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strchr(box(c, bx, sizeof bx), '\t'));
        /* Sixteen undos, and no more. */
        box_clear(c);
        for (int i = 0; i < 20; i++) { ui_text(c, "w"); ui_key(c, "space", 0, 0); }
        for (int i = 0; i < 30; i++) ui_key(c, "z", 1, 0);
        CHECK_BOX(c, strlen(box(c, bx, sizeof bx)) > 0);                            /* not all twenty undone */
        /* Home and End. */
        box_clear(c);
        CHECK(ui_text(c, "middle") == 0 && ui_key(c, "Home", 0, 0) == 0 && ui_text(c, "[") == 0 && ui_key(c, "End", 0, 0) == 0 && ui_text(c, "]") == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "[middle]"));
    }
    if (c) CHECK(ui_check_end(c, "composer", "formatting_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* preview_spoilers_links_app:
 * - In preview the composer is read-only: Enter sends what is shown, Esc returns to editing. (Desktop)
 * - Preview shows the message exactly as it will look, or "Nothing to preview yet." (Desktop)
 * - A Preview/Edit toggle hides formatting buttons while previewing; it resets on switching conversation. (Desktop)
 * - Ctrl+Shift+P previews the draft. (Desktop)
 * - Sending an unclosed spoiler is refused: "This spoiler is never closed, so it would be sent readable. Add !< where it ends, or write \>! for the characters themselves." (Desktop)
 * - An unclosed spoiler can be refused on send. (All clients)
 * - Clicking a spoiler reveals it; clicking again covers it. (Desktop)
 * - Covers read "Spoiler" or "Spoiler: <label>"; clicking reveals. (Desktop)
 * - Spoilers stay covered until this reader clicks one, and can be covered again; nothing is sent. (Desktop)
 * - "Show spoilers" and "Hide spoilers" toggle all of a message's spoilers. (Desktop)
 * - ```spoiler blocks take an optional label. (All clients)
 * - A labelled link asks "Open this link? This link goes to <host>." with "Open link"; labelled permalinks open directly. (Desktop)
 * - Labelled links need a one-line label; the address shows before opening. (All clients)
 * - Only http and https link; trailing punctuation is left out. (All clients)
 * - Trailing punctuation is left out of a link; a closing bracket stays when the link opened it, so Wikipedia links work. (All clients)
 * - Bare http and https addresses and labelled links are clickable, also in tables; not under a covered spoiler. (Desktop)
 */
static void test_preview_spoilers_links_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "two >!first!< and >!second!<") == 0);
    uint64_t sp = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "```spoiler The ending\nthe butler did it\n```") == 0);
    uint64_t blk = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "see [the docs](https://docs.example.com/guide) and https://en.wikipedia.org/wiki/C_(language), or ftp://old.example.com.") == 0);
    uint64_t ln = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300], id[64];
        CHECK(open_conv(c, 1) == 0);
        /* Covered, each its own; reveal one, cover it again; Show spoilers shows both. */
        snprintf(id, sizeof id, "message.%llu.spoiler.0", (unsigned long long)sp);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Show spoiler") && !ui_shows(c, "first"));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Hide spoiler"));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Show spoiler"));
        char cmd[128];
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"message.%llu\",\"button\":\"right\"}", (unsigned long long)sp);
        CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "menu.110", nm, sizeof nm) && !strcmp(nm, "Show spoilers"));
        CHECK(ui_click_id(c, "menu.110") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "message.%llu.spoiler.1", (unsigned long long)sp);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Hide spoiler"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE '%spoiler%'") <= 0);   /* nothing sent */
        CHECK_SCREEN(c, ui_shows(c, "Spoiler: The ending"));                       /* the block's label */
        CHECK(ui_check(c, "composer", "spoilers", &UI_DEFAULT) == 0);
        /* Links: the labelled one, the Wikipedia one whole, not ftp, not the full stop. */
        char want[64];
        snprintf(want, sizeof want, "message.%llu.link.0", (unsigned long long)ln);
        CHECK_SCREEN(c, ui_tree_has(c, want, nm, sizeof nm) && !strcmp(nm, "Link to https://docs.example.com/guide"));
        snprintf(want, sizeof want, "message.%llu.link.1", (unsigned long long)ln);
        CHECK_SCREEN(c, ui_tree_has(c, want, nm, sizeof nm) && !strcmp(nm, "Link to https://en.wikipedia.org/wiki/C_(language)"));
        snprintf(want, sizeof want, "message.%llu.link.2", (unsigned long long)ln);
        CHECK(!ui_tree_has(c, want, NULL, 0));
        /* A labelled link asks first, naming where it goes. */
        snprintf(want, sizeof want, "message.%llu.link.0", (unsigned long long)ln);
        CHECK(ui_click_id(c, want) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Open this link?") && ui_shows(c, "This link goes to docs.example.com.") && ui_tree_has(c, "modal.button.open link", NULL, 0));
        free(ui_platform_clear(c));
        CHECK(ui_click_id(c, "modal.button.open link") == 0 && ui_sync(c) == 0);
        char *pl = ui_platform(c);
        CHECK(pl && strstr(pl, "https://docs.example.com/guide"));
        free(pl);
        /* Preview: nothing yet; then the message as it will look, read-only, its formatting buttons gone; Esc edits again. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "p", 1, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nothing to preview yet."));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_text(c, "*bold* and >!hid!<") == 0 && ui_click_id(c, "composer.preview") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.preview", nm, sizeof nm) && !strcmp(nm, "Back to editing") && !ui_tree_has(c, "composer.format.bold", NULL, 0));
        CHECK(ui_check(c, "composer", "preview", &UI_DEFAULT) == 0);
        CHECK(ui_text(c, "zzz") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strstr(box(c, nm, sizeof nm), "zzz"));                     /* read-only */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer.format.bold", NULL, 0));
        CHECK(ui_click_id(c, "composer.preview") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, 1, "*bold* and >!hid!<") == 1);                          /* sent as shown */
        /* Switching conversation leaves preview. */
        CHECK(ui_text(c, "draft words") == 0 && ui_click_id(c, "composer.preview") == 0 && ui_sync(c) == 0);
        ocw_channel_info other;
        CHECK(ch_create(&r.carol, "other-room", 1, &other) == 0 && ui_sync(c) == 0);
        {
            char cid[32];
            snprintf(cid, sizeof cid, "conv.%llu", (unsigned long long)other.channel_id);
            for (int k = 0; k < 40 && !ui_tree_has(c, cid, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 100); ui_sync(c); }
        }
        CHECK(open_conv(c, other.channel_id) == 0 && open_conv(c, 1) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.preview", nm, sizeof nm) && !strcmp(nm, "Preview the message"));
        /* An unclosed spoiler: refused, the words kept. */
        box_clear(c);
        CHECK(ui_text(c, "the end is >!near") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "This spoiler is never closed, so it would be sent readable.") && ui_composer_has(c, ">!near"));
        CHECK(said(r.f.d, 1, "the end is") == 0);
        (void)blk;
    }
    if (c) CHECK(ui_check_end(c, "composer", "preview_spoilers_links_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* The names of the suggestions shown, comma-joined, into `out`. */
static const char *suggestions(ui_client *c, char *out, size_t cap) {
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < 16; i++) {
        char id[16], nm[96];
        snprintf(id, sizeof id, "ac.%d", i);
        if (!ui_tree_has(c, id, nm, sizeof nm)) break;
        at += (size_t)snprintf(out + at, cap - at, "%s%s", at ? "," : "", nm);
    }
    return out;
}

/* autocomplete_app:
 * - The composer completes the word before the cursor; :, @ and # count only at a word's start, so an email address opens nothing. (All clients)
 * - ":" offers up to 64 emoji and inserts the character. (All clients)
 * - "@" offers groups first, with member counts, then people by name. (All clients)
 * - "#" offers channels by name. (All clients)
 * - Clicking a suggestion accepts it; clicking elsewhere dismisses the list. (Desktop)
 * - Up and Down choose, wrapping; Enter or Tab accept; Escape closes. (Desktop)
 * - Up to 8 suggestions; accepting adds a space. (Desktop)
 * - Suggestions are headed PEOPLE, CHANNELS or EMOJI, tag agents, and hint "Tab or Enter to insert". (Desktop)
 * - Emoticon conversion is a personal setting, off by default. (All clients)
 * - Typed emoticons like :), :D, <3 and B) become emoji, from a table of 17. (All clients)
 * - An emoticon converts only as its own word, never inside code. (All clients)
 * - Conversion happens when the space after it is typed, and on send. (All clients)
 * - Emoticons On turns :) and <3 into emoji on space or send, never in code. (Desktop)
 * - The last emoticon converts on send. (Desktop)
 * - Undo restores a converted emoticon. (Desktop)
 * - Nothing converts on display; what was sent is shown. (All clients)
 * - #channel links work only for channels you can reach; a # inside a URL is part of the URL. (All clients)
 * - #channel follows the same rules; "C#" and Markdown headings are not references. (All clients)
 * - #channels are styled like mentions only when they resolve. (Desktop)
 */
static void test_autocomplete_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_MCP=on", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    uint64_t three[3] = { r.bob.id, r.dave.id, r.alice.id };
    CHECK(group_new(&r.alice, r.f.d, "boardroom", three, 3) != 0);
    ocw_channel_info gen2, hidden;
    CHECK(ch_create(&r.bob, "generalists", 1, &gen2) == 0 && ch_create(&r.alice, "hidden-room", 0, &hidden) == 0);
    CHECK(chan_post(&r.bob, 1, "go to #generalists, not C# or #hidden-room or #nowhere; see https://x.example.com/#general") == 0);
    uint64_t refs = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "sent as :) and <3") == 0);
    uint64_t raw = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char sg[600], bx[300], nm[120];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* @: the group first, with its count, then people; headed PEOPLE. */
        CHECK(ui_text(c, "@b") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "PEOPLE") && ui_shows(c, "Tab or Enter to insert") && !strncmp(suggestions(c, sg, sizeof sg), "boardroom", 9) && strstr(sg, "group, 3") && strstr(sg, "bob"));
        CHECK(ui_check(c, "composer", "autocomplete_people", &UI_DEFAULT) == 0);
        /* Down, wrapping; Tab accepts with a space. */
        CHECK(ui_key(c, "Up", 0, 0) == 0 && ui_key(c, "Down", 0, 0) == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "@boardroom "));
        /* #: channels. Clicking one takes it. */
        CHECK(ui_text(c, "#gene") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "CHANNELS") && strstr(suggestions(c, sg, sizeof sg), "general"));
        CHECK(ui_click_id(c, "ac.0") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "#general") != NULL);
        /* :: emoji, eight shown, the character inserted with Enter. */
        CHECK(ui_text(c, ":smi") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "EMOJI") && ui_tree_has(c, "ac.7", NULL, 0) && !ui_tree_has(c, "ac.8", NULL, 0));
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strstr(box(c, bx, sizeof bx), ":smi") && said(r.f.d, 1, "@boardroom") == 0);   /* inserted, not sent */
        /* Escape closes; a click elsewhere dismisses; an address opens nothing. */
        box_clear(c);
        CHECK(ui_text(c, "@ca") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "ac.0", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0 && !ui_tree_has(c, "ac.0", NULL, 0));
        CHECK(ui_text(c, "r") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "ac.0", NULL, 0));
        CHECK(ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0 && !ui_tree_has(c, "ac.0", NULL, 0));
        CHECK(ui_click_id(c, "header.members") == 0 && ui_click_id(c, "composer") == 0);
        box_clear(c);
        CHECK(ui_text(c, "mail me at carol@exa") == 0 && ui_sync(c) == 0 && !ui_tree_has(c, "ac.0", NULL, 0));
        box_clear(c);
        /* Emoticons: off by default; on, :) and <3 on a space, the last on send, never in code; undo brings one back. */
        CHECK(ui_text(c, ":) ") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), ":) "));
        box_clear(c);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.emoticons.1") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, ":) ") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "\xF0\x9F\x99\x82 "));
        CHECK(ui_key(c, "z", 1, 0) == 0 && ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);   /* the space, then the conversion */
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), ":)"));
        box_clear(c);
        CHECK(ui_text(c, "`:)` love <3") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, 1, "`:)` love \xE2\x9D\xA4") == 1);
        /* What was sent shows as sent. */
        CHECK_SCREEN(c, strstr(msg_name_up(c, raw, nm, sizeof nm), "sent as :) and <3") != NULL);
        /* #references: one that resolves is a control; C#, an unknown, a private one not hers, and a URL's # are not. */
        char lid[64];
        snprintf(lid, sizeof lid, "message.%llu.link.1", (unsigned long long)refs);
        CHECK_SCREEN(c, ui_tree_has(c, lid, nm, sizeof nm) && !strcmp(nm, "Channel #generalists"));
        snprintf(lid, sizeof lid, "message.%llu.link.0", (unsigned long long)refs);
        CHECK_SCREEN(c, ui_tree_has(c, lid, nm, sizeof nm) && !strcmp(nm, "Link to https://x.example.com/#general"));
        snprintf(lid, sizeof lid, "message.%llu.link.2", (unsigned long long)refs);
        CHECK(!ui_tree_has(c, lid, NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "composer", "autocomplete_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* mentions_app:
 * - A notice appears when you mention someone not in the channel. (Desktop)
 * - Mentioning people not in the channel shows "Not in this channel" with "Add them"; private channels warn that adding shares full history. (Desktop)
 * - Where nobody can be added: "<names> is not in this conversation." (Desktop)
 * - Mentions by id show as @ plus the person's name; unknown ids show as written. (All clients)
 * - <@U42> shows as "@<name>"; the message keeps the id. (All clients)
 * - Mentions by id show as @name and update when the person is renamed. (Desktop)
 * - @mentions show in accent, semibold. (Desktop)
 * - Messages that mention you are tinted with an accent bar. (Desktop)
 * - @mentions highlight as you type when they match a person or group. (Desktop)
 */
static void test_mentions_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info small, priv, dm;
    CHECK(ch_create(&r.carol, "small-room", 1, &small) == 0 && ch_create(&r.carol, "secret-room", 0, &priv) == 0);
    uint8_t b2[64]; ocw_wbuf w2; ocw_wbuf_init(&w2, b2, sizeof b2);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w2, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, b2, w2.len, OCW_MSG_CHANNEL_INFO, 0, &dm) == 0);
    char byid[80];
    snprintf(byid, sizeof byid, "thanks <@U%llu> and <@U999999>", (unsigned long long)r.dave.id);
    CHECK(chan_post(&r.bob, 1, byid) == 0);
    uint64_t idm = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "@carol a word for you") == 0);
    uint64_t forme = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, forme, 40));
        /* By id: the person's name, the unknown one as written; the message keeps the id. */
        CHECK(msg_name_up(c, idm, nm, sizeof nm)[0] != 0);                      /* drawn as "@dave", the unknown as written: in the pixels */
        CHECK(said(r.f.d, 1, "<@U") == 1);
        {
            uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_set_profile sp; memset(&sp, 0, sizeof sp);
            sp.full_name = ocw_slice_str("David Rename");
            CHECK(ocw_encode_set_profile(&w, r.dave.w.version, &sp) == OCW_OK && quiet(&r.dave, buf, w.len) == 0);
        }
        CHECK(ui_check(c, "composer", "mentions_shown", &UI_DEFAULT) == 0);   /* accent names; the one for her tinted */
        /* Mentioning bob in a room he is not in: the notice, with Add them. */
        CHECK(open_conv(c, small.channel_id) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@bob ") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "mention_typed", &UI_DEFAULT) == 0);   /* highlighted as typed */
        CHECK(ui_text(c, "look here") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Not in this channel", 40) && ui_shows(c, "bob is not in #small-room.") && ui_tree_has(c, "modal.button.add them", NULL, 0));
        CHECK(ui_click_id(c, "modal.button.add them") == 0 && ui_sync(c) == 0 && synced_soon(c, 20));
        CHECK(q_member(r.f.d, small.channel_id, r.bob.id) == 1);
        /* In a private room, adding shares its history: said. */
        CHECK(open_conv(c, priv.channel_id) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@dave secret") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Not in this channel", 40) && ui_shows(c, "history"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* In a DM, nobody can be added: said so. */
        CHECK(open_conv(c, dm.channel_id) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@dave hello") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "dave is not in this conversation.", 40));
    }
    if (c) CHECK(ui_check_end(c, "composer", "mentions_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* broadcast_app:
 * - Before sending, the composer works out what @here, @channel or @everyone will do under the workspace setting. (All clients)
 * - In a large channel the sender confirms "Notify N people?"; below the threshold no confirmation is asked. (All clients)
 * - A broadcast that will notify nobody says "@x won't notify anyone here.", including in encrypted DMs. (All clients)
 * - A declined broadcast returns to the box: "Not sent: your message is back in the box." (Desktop)
 * - The check may add a note and send, wait for the member list, or ask with a "Send" button. (Desktop)
 * - Broadcast notes appear at the composer, the poll question, or as a toast. (Desktop)
 * - The broadcast check runs before sending, not for edits. (Desktop)
 * - The broadcast check applies in New message too. (Desktop)
 */
static void test_broadcast_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_BROADCAST_MENTIONS=everyone", "OPENCHIME_BROADCAST_LARGE=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info small;
    CHECK(ch_create(&r.carol, "pair-room", 1, &small) == 0 && ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, small.channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* #general, four people, large: asked first; declined, back in the box. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@channel all hands") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Notify 4 people?", 40) && ui_tree_has(c, "modal.button.send", NULL, 0));
        CHECK(ui_check(c, "composer", "broadcast_confirm", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "@channel all hands"));                  /* still in the box */
        CHECK(said(r.f.d, 1, "all hands") == 0);
        /* Asked, and sent. */
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0 && shows_soon(c, "Notify 4 people?", 40));
        CHECK(ui_click_id(c, "modal.button.send") == 0 && synced_soon(c, 20) && said(r.f.d, 1, "all hands") == 1);
        /* Two people: no question. */
        CHECK(open_conv(c, small.channel_id) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@here small talk") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, small.channel_id, "small talk") == 1);
        /* An edit is not asked about. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Up", 0, 0) == 0 && ui_key(c, "End", 0, 0) == 0 && ui_text(c, "!") == 0 &&
              ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, small.channel_id, "small talk!") == 1);
        /* In New message too: to bob, dave and alice, a conversation it opens; declined, the
         * words come back to that conversation's box, said so. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "bob") == 0 && pick(c, "dave") == 0 && pick(c, "alice") == 0 && ui_click_id(c, "newmsg.message") == 0);
        CHECK(ui_text(c, "@everyone from new message") == 0 && ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Notify 4 people?", 40));
        CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Not sent: your message is back in the box.", 20));
        CHECK_BOX(c, ui_composer_has(c, "@everyone from new message"));
    }
    room_close(&r);
    /* Where it would notify nobody: said, and sent. */
    static const char *none[] = { "OPENCHIME_BROADCAST_MENTIONS=nobody", "OPENCHIME_BROADCAST_LARGE=0", NULL };
    CHECK(room_open(&r, none) == 0);
    if (!r.f.d) return;
    c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@channel nobody hears") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "@channel won't notify anyone here.", 40));
        CHECK(synced_soon(c, 20) && said(r.f.d, 1, "nobody hears") == 1);
    }
    if (c) CHECK(ui_check_end(c, "composer", "broadcast_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* tables_app:
 * - A new table starts 3 columns by 2 rows; editing a card copies it into the editor. (Desktop)
 * - The editor shows "N columns × M rows". (Desktop)
 * - Typing updates the table live. (Desktop)
 * - Tab moves across cells, adding a row past the end; Enter moves down; Shift+Enter breaks a line; Ctrl+Enter saves; Esc cancels. (Desktop)
 * - Rows and columns can be removed with ×, keeping focus nearby; a stepper sets 1 to 20 columns. (Desktop)
 * - "Header row" turns a bold header on or off. (Desktop)
 * - Trailing empty rows are dropped; an empty table says "The table is empty. Type something into a cell first." (Desktop)
 * - Saving replaces the card in place as one undo step. (Desktop)
 * - A table in the composer is one card: the caret steps over it, Backspace removes it, undo restores it. (Desktop)
 * - A table card shows a shaded header, alignment, the first rows and "+N more rows · M columns", with Edit and Remove. (Desktop)
 * - Clicking a table card selects it; double-click or Edit opens the table editor; Remove deletes it, undoably. (Desktop)
 * - Every editor control is exposed for accessibility. (Desktop)
 * - Each column has alignment buttons, its label and ×. (Desktop)
 * - Closing returns the keyboard to the composer. (Desktop)
 * - A table in a message can be edited as a grid and written back as Markdown. (All clients)
 * - A new table has empty cells and a header row. (All clients)
 * - Each column can be aligned left, center or right. (All clients)
 * - Tables draw as grids with formatted cells, mentions, channels and keywords, and per-column alignment. (Desktop)
 * - Copy table copies tab-separated values, keeping spoilers covered: "Table copied." (Desktop)
 */
static void test_tables_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], bx[600];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* Insert table: three columns by two rows, header on, every control exposed. */
        CHECK(ui_click_id(c, "composer.format.table") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "3 columns \xC3\x97 2 rows") && ui_tree_has(c, "tableed.header", nm, sizeof nm) && !strcmp(nm, "Header row: on") &&
                        ui_tree_has(c, "tableed.cell.0.0", NULL, 0) && ui_tree_has(c, "tableed.col.2.align.right", NULL, 0) &&
                        ui_tree_has(c, "tableed.col.2.remove", NULL, 0) && ui_tree_has(c, "tableed.addrow", NULL, 0));
        /* Empty: refused, and the editor stays. */
        CHECK(ui_key(c, "Return", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "The table is empty. Type something into a cell first.") && ui_tree_has(c, "tableed.addrow", NULL, 0));
        /* Typed across with Tab and down with Enter; a column's right alignment; one column removed. */
        CHECK(ui_click_id(c, "tableed.cell.0.0") == 0 && ui_text(c, "Name") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "Count") == 0 &&
              ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "Gone") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "pears") == 0 &&
              ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "3") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "tableed.col.1.align.right") == 0 && ui_click_id(c, "tableed.col.2.remove") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "2 columns \xC3\x97 1 row"));                 /* the rows with something in them */
        CHECK(ui_check(c, "composer", "table_editor", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 1, 0) == 0 && ui_sync(c) == 0);
        /* A card in the box; written as Markdown with its alignment. */
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "| Name | Count |") && strstr(bx, "---:") && strstr(bx, "| pears | 3 |"));
        CHECK(ui_check(c, "composer", "table_card", &UI_DEFAULT) == 0);
        /* Backspace takes the card; undo brings it back. */
        CHECK(ui_key(c, "Backspace", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strstr(box(c, bx, sizeof bx), "pears"));
        CHECK(ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "pears") != NULL);
        /* Sent: drawn as a grid; Copy table copies tab-separated. */
        CHECK(ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        uint64_t m = newest(r.f.d, 1);
        char cmd[128];
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"message.%llu\",\"button\":\"right\"}", (unsigned long long)m);
        CHECK(lands_soon(c, m, 40) && ui_cmd(c, cmd, NULL, 0) == 0 && ui_click_id(c, "menu.109") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Table copied.", 20) && strstr(copied(c, nm, sizeof nm), "Name\tCount"));
        CHECK(ui_check(c, "composer", "table_sent", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* colors_app:
 * - A hex colour (#3366ff or #f80) shows a swatch of it before the code. (Desktop)
 */
static void test_colors_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    const char *said = "Brand colour is #3366ff, accent #f80, not #12345";
    CHECK(chan_post(&r.bob, 1, said) == 0);
    uint64_t m = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, m, 40));
        CHECK(ui_check(c, "composer", "colors", &UI_DEFAULT) == 0);     /* two swatches, none for #12345 */
        /* The text is as typed: said, and copied. */
        CHECK(strstr(msg_name_up(c, m, nm, sizeof nm), "#3366ff, accent #f80, not #12345") != NULL);
        CHECK(msg_menu(c, m) == 0 && ui_click_id(c, "menu.20") == 0 && ui_sync(c) == 0);
        CHECK(strstr(copied(c, nm, sizeof nm), said) != NULL);
    }
    room_close(&r);
}

/* times_app:
 * - Insert a time picks a date and time and inserts a token each reader sees in their own zone. (Desktop)
 * - For times, the card says "Each reader sees <when> in their own time". (Desktop)
 * - <time:YYYY-MM-DDTHH:MMZ> must be a real UTC date. (All clients)
 * - Times show in the reader's zone and their 12- or 24-hour choice, correct across daylight saving. (All clients)
 * - Times show "15:00" today, "Fri 30 Oct, 15:00" this year, the year otherwise; full form adds the zone. (All clients)
 * - Times follow the 12- or 24-hour preference everywhere. (Desktop)
 * - Times update when the clock preference, zone or day changes. (Desktop)
 * - Times show in accent with a dotted underline; hovering shows the full date, time and zone. (Desktop)
 */
static void test_times_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "today at <time:2026-01-01T15:00Z>") == 0);
    uint64_t today = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "summer at <time:2026-07-01T15:00Z>") == 0);
    uint64_t summer = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "long ago at <time:2024-03-05T09:30Z>") == 0);
    uint64_t past = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "not real <time:2026-02-30T10:00Z>") == 0);
    uint64_t bad = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, bad, 40));
        /* UTC, 24-hour: today's bare, this year's with its day, another year's with it. A false date stays as written. */
        CHECK(strstr(msg_name_up(c, today, nm, sizeof nm), "today at 15:00") != NULL);
        CHECK(strstr(msg_name_up(c, summer, nm, sizeof nm), "Wed 1 Jul, 15:00") != NULL);
        CHECK(strstr(msg_name_up(c, past, nm, sizeof nm), "2024") != NULL);
        CHECK(strstr(msg_name_up(c, bad, nm, sizeof nm), "<time:2026-02-30T10:00Z>") != NULL);
        CHECK(ui_check(c, "composer", "times_shown", &UI_DEFAULT) == 0);
        /* New York, 12-hour: winter five hours behind, summer four. */
        ui_settings ny = UI_DEFAULT;
        ny.tz = "America/New_York";
        CHECK(ui_settings_apply(c, &ny) == 0);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.time.0") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, strstr(msg_name_up(c, today, nm, sizeof nm), "10:00") && (strstr(nm, "AM") || strstr(nm, "am")));
        CHECK_SCREEN(c, strstr(msg_name_up(c, summer, nm, sizeof nm), "11:00"));
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.time.1") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        /* Insert a time: the card says how readers see it; the token goes in. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_click_id(c, "composer.time") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "sched.day.20260102") == 0 && ui_sync(c) == 0);                    /* at the time it offers */
        CHECK_SCREEN(c, ui_shows(c, "Each reader sees") && ui_shows(c, "in their own time"));
        CHECK(ui_check(c, "composer", "insert_time", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "<time:2026-01-02T"));
    }
    if (c) CHECK(ui_check_end(c, "composer", "times_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* rich_paste_app:
 * - The composer shows formatting with markup hidden by default, or plain text with markup visible. (All clients)
 * - Message input: Plain text or Rich text, applied live. (Desktop)
 * - The formatting toolbar is hidden in plain-text mode. (Desktop)
 * - Switching to plain text turns table cards into Markdown, in one undoable step. (Desktop)
 * - Formatting shows as you type. (Desktop)
 * - Pasted CRLF becomes one line break. (Desktop)
 * - Pasting spreadsheet cells asks every time: Table, Image of the cells, or Text. (Desktop)
 * - The paste chooser's keys: Enter or Space choose, Esc pastes nothing, Left, Right and Tab move, anything else dismisses. (Desktop)
 * - Spreadsheet cells paste as a table, first row as header. (All clients)
 * - "Paste as table" is offered only for rectangular data of at least 2 by 2. (All clients)
 * - In plain-text mode a table pastes as Markdown. (Desktop)
 * - Declining "paste as snippet" pastes normally. (Desktop)
 */
static void test_rich_paste_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char bx[600];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* Rich: shown as it will look, the marks kept in what is sent. */
        CHECK(ui_text(c, "*bold* plain") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "*bold* plain"));
        CHECK(ui_check(c, "composer", "rich_typed", &UI_DEFAULT) == 0);
        box_clear(c);
        /* Pasting: CRLF one break. */
        CHECK(ui_platform_set(c, "clipboard_text", "one\r\ntwo") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "one\ntwo"));
        box_clear(c);
        /* Cells: asked each time; Table makes a card, its first row the header; Esc pastes nothing. */
        CHECK(ui_platform_set(c, "clipboard_text", "Fruit\tCount\napples\t3\npears\t5") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "paste.table", NULL, 0) && ui_tree_has(c, "paste.image", NULL, 0) && ui_tree_has(c, "paste.text", NULL, 0));
        CHECK(ui_check(c, "composer", "paste_chooser", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), ""));
        CHECK(ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);   /* Enter: the first, Table */
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "| Fruit | Count |") && strstr(bx, "| pears | 5 |"));
        box_clear(c);
        /* Right, then Enter: Text. A single row is not offered as a table. */
        CHECK(ui_key(c, "v", 1, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "apples\t3") || strstr(bx, "apples 3"));
        box_clear(c);
        CHECK(ui_platform_set(c, "clipboard_text", "only\tone row") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "paste.table", NULL, 0));
        box_clear(c);
        /* Plain text: the marks shown and the toolbar gone; a card turns to Markdown in one undoable step. */
        CHECK(ui_platform_set(c, "clipboard_text", "Fruit\tCount\napples\t3") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.editor.0") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "composer.format.bold", NULL, 0));
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "| Fruit | Count |") != NULL);
        CHECK(ui_check(c, "composer", "plain_mode", &UI_DEFAULT) == 0);
        { char cid0[32]; CHECK(!card_id(c, cid0, sizeof cid0)); }
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        { char cid0[32]; CHECK_SCREEN(c, card_id(c, cid0, sizeof cid0)); }            /* one undo: the card again */
        CHECK(ui_key(c, "y", 1, 0) == 0 && ui_sync(c) == 0);
        /* In plain text, Table pastes the table as its Markdown, no card. */
        box_clear(c);
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0 && ui_click_id(c, "paste.table") == 0 && ui_sync(c) == 0);
        { char cid0[32]; CHECK_SCREEN(c, !card_id(c, cid0, sizeof cid0)); }
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "| Fruit | Count |") != NULL);
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.editor.1") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        /* A long paste offers a snippet; declined, it pastes as it is. */
        box_clear(c);
        static char longp[5000];
        size_t lo = 0;
        for (int k = 0; k < 45; k++) lo += (size_t)snprintf(longp + lo, sizeof longp - lo, "line %d of the log\n", k);
        CHECK(ui_click_id(c, "composer") == 0 && ui_platform_set(c, "clipboard_text", longp) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Make it a snippet?") && ui_tree_has(c, "modal.button.make a snippet", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "line 0 of the log\nline 1 of the log") != NULL);
    }
    if (c) CHECK(ui_check_end(c, "composer", "rich_paste_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* markdown_app:
 * - Formatting: *bold*, **bold**, _italic_, ~strike~, `code`, ``` blocks, > quotes, - bullets, 1. lists, links, [label](https://...), tables, <time:...>, >!spoilers!<. (All clients)
 * - Every client and the server read formatting the same way; the message is never rewritten. (All clients)
 * - Emphasis nests up to 6 deep; quotes and lists up to 3. (All clients)
 * - "2 * 3 * 4" and a_variable_name stay literal; emphasis closes on its line. (All clients)
 * - ~~x~~ and __x__ stay literal. (All clients)
 * - A backslash escapes any formatting character, the pipe included. (All clients)
 * - Code suppresses all markup. (All clients)
 * - A bullet needs its space: "-1 degrees" is not a list. (All clients)
 * - Unclosed markup stays literal. (All clients)
 * - Bold, italic, strikethrough, code, links and quotes are rendered; inline markup is hidden; list and quote markers stay faint. (Desktop)
 * - Links begin only after a space, bracket, line start or >!. (All clients)
 * - >!hidden!< spoilers fit on one line and cannot be split by other markup. (All clients)
 * - A >! spoiler line is not taken as a quote. (Desktop)
 * - Pipe tables with :--- alignment, up to 20 columns; short rows get empty cells. (All clients)
 * - Tables never start inside code, a quote or a list; anything invalid is text. (All clients)
 * - Cells take formatting and <br> line breaks. (All clients)
 */
static void test_markdown_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static const struct { const char *sent, *shown; } M[] = {
        { "*one* **two** _three_ ~four~ `five`",            "one two three four five" },
        { "2 * 3 * 4 and a_variable_name",                  "2 * 3 * 4 and a_variable_name" },
        { "~~old~~ and __under__",                          "~~old~~ and __under__" },
        { "\\*not bold\\* and a \\| pipe",                  "*not bold* and a | pipe" },
        { "`*kept* _as_ ~is~`",                             "*kept* _as_ ~is~" },
        { "-1 degrees outside",                             "-1 degrees outside" },
        { "*never closed and _this too",                    "*never closed and _this too" },
        { "*across\nlines*",                                "*across" },
        { "see:https://x.example.com here",                 "see:https://x.example.com here" },
        { "a >!secret *with* markup!< b",                   "a" },
    };
    uint64_t ids[sizeof M / sizeof M[0]];
    for (size_t k = 0; k < sizeof M / sizeof M[0]; k++) { CHECK(chan_post(&r.bob, 1, M[k].sent) == 0); ids[k] = newest(r.f.d, 1); }
    CHECK(chan_post(&r.bob, 1, "> quoted\n- bullet\n1. numbered") == 0);
    uint64_t blocks = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "*a _b ~c `d` c~ b_ a*") == 0);
    uint64_t nest = newest(r.f.d, 1);
    (void)blocks; (void)nest;                                             /* both in the newer screen */
    CHECK(chan_post(&r.bob, 1, "| Left | Mid | Right |\n|:---|:---:|---:|\n| *x* | y<br>z |\n| 1 | 2 | 3 |") == 0);
    uint64_t tbl = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "> | not | a |\n> |---|---|\n> | table | here |") == 0);
    uint64_t qt = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[600];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, qt, 40));
        /* The names are the words as written (a screen reader's text); how each is
         * drawn, markup hidden or kept literal, is in the pixels, two screens of them. */
        CHECK(ui_check(c, "composer", "markdown_newer", &UI_DEFAULT) == 0);
        CHECK(msg_name_up(c, ids[0], nm, sizeof nm)[0] != 0);
        CHECK(ui_check(c, "composer", "markdown_older", &UI_DEFAULT) == 0);
        /* The spoiler hides its markup with it. */
        CHECK(!strstr(msg_name_up(c, ids[9], nm, sizeof nm), "with"));
        /* Never rewritten: what was sent is what is stored. */
        CHECK(said(r.f.d, 1, "*one* **two** _three_ ~four~ `five`") == 1 && said(r.f.d, 1, "\\*not bold\\*") == 1);
        /* The table: three columns, its short row filled; the quoted one stays text. */
        CHECK(strstr(msg_name_up(c, tbl, nm, sizeof nm), "Table: 2 rows \xC3\x97 3 columns") != NULL);
        char rid[64];
        snprintf(rid, sizeof rid, "message.%llu.table.0.row.1", (unsigned long long)tbl);
        CHECK(ui_tree_has(c, rid, nm, sizeof nm) && strstr(nm, "Right"));
        CHECK(strstr(msg_name_up(c, qt, nm, sizeof nm), "|---|") != NULL);
    }
    room_close(&r);
}

/* How many pixels differ between two shots of `c` inside l,t,r,b: the first is
 * taken, the app's clock moved `ms`, the second taken. */
static long pixels_moved(ui_client *c, uint64_t ms, int l, int t, int r, int b) {
    int w = 0, h = 0, w2 = 0, h2 = 0;
    uint8_t *a = ui_shot(c, &w, &h);
    if (ms) ui_clock_advance(c, ms);
    ui_sync(c);
    uint8_t *z = ui_shot(c, &w2, &h2);
    long n = -1;
    if (a && z && w == w2 && h == h2) {
        n = 0;
        if (l < 0) l = 0;
        if (t < 0) t = 0;
        if (r > w) r = w;
        if (b > h) b = h;
        for (int y = t; y < b; y++)
            for (int x = l; x < r; x++)
                if (memcmp(a + ((size_t)y * w + x) * 4, z + ((size_t)y * w + x) * 4, 3)) n++;
    }
    free(a); free(z);
    return n;
}

/* box_app:
 * - The composer takes the keyboard once there is a conversation, never stealing from another field. (Desktop)
 * - Clicking in the composer places the caret. (Desktop)
 * - The composer grows with its text up to 4 lines, then scrolls. (Desktop)
 * - The composer keeps the caret in view. (Desktop)
 * - Overlong text is capped without crashing. (Desktop)
 * - Dragging selects; double-click selects a word. (Desktop)
 * - The caret blinks, staying lit while typing, and not at all with reduced motion. (Desktop)
 * - Hints appear at the composer, stay until the next edit, and are spoken. (Desktop)
 * - Hints appear in a bubble above the box, red for errors, or an out-of-office note. (Desktop)
 * - Input methods (IME) work in the composer and fields. (Desktop)
 * - Input-method text shows inline at the caret, underlined, with candidates placed at the caret. (Desktop)
 * - Input-method text is underlined at the caret, with the candidates beside it. (Desktop)
 * - Toolbar tooltips appear after 500 ms, naming the shortcut. (Desktop)
 * - Action buttons highlight on hover and show tooltips. (Desktop)
 * - The Send / Send later button lights when there is something to send, each half separately on hover. (Desktop)
 * - Formatting icons are grouped inline then block; those that do not fit a narrow composer hide but keep their shortcuts. (Desktop)
 */
static void test_box_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char bx[600], nm[120];
        int l, t, rr, b, l1, t1, r1, b1;
        /* Typed with no click: the composer has the keyboard. */
        CHECK(open_conv(c, 1) == 0 && ui_text(c, "straight in") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "straight in"));
        /* Another field keeps what is typed into it: Create a channel's name. */
        box_clear(c);
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && ui_sync(c) == 0 && ui_text(c, "zz") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), ""));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, 1) == 0);
        /* A click at the box's start puts the caret there. */
        CHECK(ui_text(c, "abcdef") == 0 && ui_sync(c) == 0 && item_rect(c, "composer", &l, &t, &rr, &b));
        CHECK(rr > l && ui_click_at(c, "composer", 2.0 / (rr - l), 0.5) == 0 && ui_text(c, "X") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "Xabcdef"));
        /* Double-click takes a word; a drag across takes it all. */
        box_clear(c);
        CHECK(ui_text(c, "alpha beta gamma") == 0 && ui_sync(c) == 0 && item_rect(c, "composer", &l, &t, &rr, &b));
        {
            char cmd[128];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"x\":%d,\"y\":%d,\"clicks\":2}", l + 6, (t + b) / 2);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_text(c, "Z") == 0 && ui_sync(c) == 0);
        }
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "Z beta gamma"));
        CHECK(ui_drag(c, l + 1, (t + b) / 2, rr - 2, (t + b) / 2) == 0 && ui_text(c, "Y") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "Y"));
        /* Grows to four lines, then holds and scrolls, the caret in view. */
        box_clear(c);
        CHECK(item_rect(c, "composer", &l, &t, &rr, &b));
        int hgt[7] = {0};
        hgt[1] = b - t;
        CHECK(ui_text(c, "line 1") == 0);
        for (int k = 2; k <= 6; k++) {
            char ln[16]; snprintf(ln, sizeof ln, "line %d", k);
            CHECK(ui_key(c, "Return", 0, 1) == 0 && ui_text(c, ln) == 0 && ui_sync(c) == 0 && item_rect(c, "composer", &l1, &t1, &r1, &b1));
            hgt[k] = b1 - t1;
        }
        CHECK(hgt[2] > hgt[1] && hgt[4] > hgt[3] && hgt[5] == hgt[4] && hgt[6] == hgt[4]);
        CHECK(ui_check(c, "composer", "six_lines", &UI_DEFAULT) == 0);   /* the last line, caret on it, in view */
        /* Too much: offered as a snippet; declined, pasted, capped at what a box holds, and sent. */
        box_clear(c);
        {
            static char big[60001];
            memset(big, 'q', 60000); big[60000] = 0;
            CHECK(ui_platform_set(c, "clipboard_text", big) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Make it a snippet?"));
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
            CHECK(ui_tree_has(c, "composer.send", nm, sizeof nm) && !strcmp(nm, "Send"));
            CHECK(ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
            CHECK(ui_db_int(r.f.d, "SELECT length(body) FROM messages WHERE channel_id=1 ORDER BY id DESC LIMIT 1") == 4000);
        }
        CHECK(ui_platform_set(c, "clipboard_text", "") == 0);
        /* The caret: it blinks while idle; typing keeps it lit; with reduced motion it holds still. */
        CHECK(item_rect(c, "composer", &l, &t, &rr, &b));
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && ui_sync(c) == 0);
        long blink = pixels_moved(c, 530, l, t, rr, b);
        CHECK(blink > 0);
        ui_settings still = UI_DEFAULT;
        still.motion = "reduced";
        CHECK(ui_settings_apply(c, &still) == 0 && ui_sync(c) == 0);
        CHECK(pixels_moved(c, 530, l, t, rr, b) == 0);
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0 && ui_sync(c) == 0);
        /* A hint: at the box, kept while nothing is typed, spoken; gone at the next edit. */
        free(ui_platform_clear(c));
        CHECK(ui_text(c, "the end is >!near") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "This spoiler is never closed"));
        CHECK(ui_check(c, "composer", "hint_error", &UI_DEFAULT) == 0);
        {
            char *pl = ui_platform(c);
            CHECK(pl && strstr(pl, "\"announce\"") && strstr(pl, "This spoiler is never closed"));
            free(pl);
        }
        CHECK(ui_clock_advance(c, 30000) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "This spoiler is never closed"));
        CHECK(ui_text(c, "!<") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "This spoiler is never closed"));
        box_clear(c);
        /* An input method: its text inline and underlined while chosen, in the box only once committed. */
        CHECK(ui_text(c, "say ") == 0 && ui_compose(c, "nihao", 5) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "say "));
        CHECK(ui_check(c, "composer", "ime_composing", &UI_DEFAULT) == 0);
        CHECK(ui_compose(c, "", 0) == 0 && ui_text(c, "\xE4\xBD\xA0\xE5\xA5\xBD") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "say \xE4\xBD\xA0\xE5\xA5\xBD"));
        /* ...and in a field. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && ui_sync(c) == 0 && ui_compose(c, "ka", 2) == 0 && ui_sync(c) == 0);
        CHECK(ui_compose(c, "", 0) == 0 && ui_text(c, "\xE3\x81\x8B") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "ime_field", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, 1) == 0);
        box_clear(c);
        /* Tooltips: not at 400 ms, there by 600; the button lit under the pointer. */
        CHECK(item_rect(c, "composer.format.bold", &l1, &t1, &r1, &b1));
        CHECK(ui_move(c, (l1 + r1) / 2, (t1 + b1) / 2) == 0 && ui_sync(c) == 0);
        CHECK(ui_clock_advance(c, 400) == 0 && ui_sync(c) == 0);
        long early = pixels_moved(c, 200, 0, t1 - 60, 1120, t1);
        CHECK(early > 0);                                                   /* it came between 400 and 600 ms */
        CHECK(ui_check(c, "composer", "tooltip_bold", &UI_DEFAULT) == 0);
        CHECK(item_rect(c, "composer.emoji", &l1, &t1, &r1, &b1) && ui_move(c, (l1 + r1) / 2, (t1 + b1) / 2) == 0 && ui_clock_advance(c, 600) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "hover_emoji", &UI_DEFAULT) == 0);
        CHECK(ui_text(c, "ready") == 0 && item_rect(c, "composer.schedule", &l1, &t1, &r1, &b1) && ui_move(c, (l1 + r1) / 2, (t1 + b1) / 2) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "hover_send_later", &UI_DEFAULT) == 0);
        box_clear(c);
        /* The action buttons, by name. */
        static const struct { const char *id, *name; } A[] = {
            { "composer.attach", "Attach a file" }, { "composer.emoji", "Emoji" }, { "composer.mention", "Mention someone" },
            { "composer.time", "Insert a time" },
            { "composer.send", "Send, nothing to send" }, { "composer.schedule", "Send later, nothing to schedule" },
        };
        for (size_t k = 0; k < sizeof A / sizeof A[0]; k++)
            CHECK(ui_tree_has(c, A[k].id, nm, sizeof nm) && !strcmp(nm, A[k].name));
        CHECK(!ui_tree_has(c, "composer.video", NULL, 0));                  /* no camera here */
        /* Narrow: block icons hide first, Send stays, the shortcut still works. */
        ui_settings narrow = UI_DEFAULT;
        narrow.w = 640; narrow.dpi = 144;                                   /* as narrow as the window goes, at 150% */
        CHECK(ui_settings_apply(c, &narrow) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.send", NULL, 0) && ui_tree_has(c, "composer.format.bold", NULL, 0) && !ui_tree_has(c, "composer.format.table", NULL, 0));
        CHECK(ui_check(c, "composer", "narrow", &narrow) == 0);
        CHECK(ui_text(c, "word") == 0 && ui_key(c, "b", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "*word*"));
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check_end(c, "composer", "box_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* A tab-separated grid of `rows` by `cols`, each cell `cell` with its place, into `out`. */
static void tsv(char *out, size_t cap, int rows, int cols, const char *cell) {
    size_t o = 0;
    for (int y = 0; y < rows && o + 64 < cap; y++)
        for (int x = 0; x < cols && o + 64 < cap; x++)
            o += (size_t)snprintf(out + o, cap - o, "%s%d.%d%s", cell, y, x, x + 1 < cols ? "\t" : "\n");
}

/* tables_limits_app:
 * - Limits: "A table can have at most 200 rows." and "A table can have at most 20 columns." (Desktop)
 * - "Add row" and "Add column" hide at the limit; a hint reads "Tab: next cell · Enter: next row · Shift+Enter: new line". (Desktop)
 * - Tables hold up to the dialect's column limit and 200 body rows. (All clients)
 * - Rows and columns can be inserted and removed, keeping the header and at least one row and column. (All clients)
 * - A pasted table over the limits is refused. (All clients)
 * - Tables are refused when too large: "That table is larger than a message can carry.", "The message is too long for another table.", "A message can hold no more tables." (Desktop)
 * - A too-large table says "This table is larger than a message can carry." (Desktop)
 * - Table dialogs keep open on a refusal. (Desktop)
 * - Opening the editor closes other popups. (Desktop)
 * - The cell being edited is outlined and kept in view. (Desktop)
 * - Cells show 4 lines, or 6 while editing; columns are at least 120 wide; the grid scrolls. (Desktop)
 * - A table card sits on its own line. (Desktop)
 * - The composer grows to hold a whole table card. (Desktop)
 * - Copying from the composer puts tables on the clipboard as Markdown. (Desktop)
 * - Tables in a loaded draft or edited message become cards. (Desktop)
 * - A table without a header is written with an empty header row. (All clients)
 * - Pipes, line breaks and tabs in cells are escaped and read back. (All clients)
 */
static void test_tables_limits_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], bx[4000];
        static char big[200000];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* Opening the editor closes the emoji picker. */
        CHECK(ui_click_id(c, "composer.emoji") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "emoji.pick.0", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_click_id(c, "composer.emoji") == 0 && ui_click_id(c, "composer.format.table") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "emoji.pick.0", NULL, 0) && ui_tree_has(c, "tableed.addrow", NULL, 0));
        CHECK_SCREEN(c, ui_shows(c, "Tab: next cell \xC2\xB7 Enter: next row \xC2\xB7 Shift+Enter: new line"));
        /* Twenty columns, and no more: Add column gone; down to one with the stepper. */
        for (int k = 0; k < 17; k++) ui_click_id(c, "tableed.cols.plus");
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "20 columns \xC3\x97 2 rows") && !ui_tree_has(c, "tableed.addcol", NULL, 0));
        for (int k = 0; k < 19; k++) ui_click_id(c, "tableed.cols.minus");
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "1 column \xC3\x97 2 rows") || ui_shows(c, "1 columns \xC3\x97 2 rows"));
        /* Two hundred rows, then Tab past the end says so and the editor stays. */
        for (int k = 0; k < 198; k++) ui_click_id(c, "tableed.addrow");
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "1 column \xC3\x97 200 rows") || ui_shows(c, "1 columns \xC3\x97 200 rows"));
        CHECK(!ui_tree_has(c, "tableed.addrow", NULL, 0));
        CHECK(ui_click_id(c, "tableed.cell.200.0") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "A table can have at most 200 rows.") && ui_tree_has(c, "tableed.header", NULL, 0));
        CHECK(ui_check(c, "composer", "table_editor_last_row", &UI_DEFAULT) == 0);   /* the cell outlined, in view */
        /* A row removed keeps its header; the header off writes an empty header row. */
        CHECK(ui_click_id(c, "tableed.row.200.remove") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "tableed.header", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "composer.format.table") == 0 && ui_click_id(c, "tableed.cell.1.0") == 0 && ui_text(c, "a|b") == 0 &&
              ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "c") == 0 && ui_click_id(c, "tableed.header") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "tableed.header", nm, sizeof nm) && !strcmp(nm, "Header row: off"));
        CHECK(ui_key(c, "Return", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "|  |") && strstr(bx, "a\\|b<br>c"));
        /* Copied from the box: Markdown. */
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_key(c, "c", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK(strstr(copied(c, bx, sizeof bx), "a\\|b<br>c") != NULL);
        /* A card on a line of its own; the box tall enough for it. */
        box_clear(c);
        CHECK(ui_text(c, "before") == 0 && ui_platform_set(c, "clipboard_text", "H1\tH2\nv1\tv2\nw1\tw2\nx1\tx2\ny1\ty2\nz1\tz2") == 0 &&
              ui_key(c, "v", 1, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strncmp(box(c, bx, sizeof bx), "before\n", 7) && strstr(bx, "\n| H1 | H2 |"));
        int l, t, rr, b, l2, t2, r2, b2;
        char cid1[32];
        int have = card_id(c, cid1, sizeof cid1) && item_rect(c, "composer", &l, &t, &rr, &b) && item_rect(c, cid1, &l2, &t2, &r2, &b2);
        if (!(have && t2 >= t && b2 <= b)) fprintf(stderr, "  card %d,%d,%d,%d in box %d,%d,%d,%d\n", l2, t2, r2, b2, l, t, rr, b);
        CHECK(have && t2 >= t && b2 <= b);
        CHECK(card_id(c, cid1, sizeof cid1) && ui_tree_has(c, cid1, nm, sizeof nm) && !strcmp(nm, "Table: 5 rows \xC3\x97 2 columns"));
        CHECK(ui_check(c, "composer", "card_own_line", &UI_DEFAULT) == 0);
        /* Pasted over the limits: 201 rows, 21 columns, more than a message: each refused. */
        box_clear(c);
        tsv(big, sizeof big, 202, 2, "r");
        CHECK(ui_platform_set(c, "clipboard_text", big) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "paste.table", NULL, 0) && ui_shows(c, "Make it a snippet?"));   /* long text, not a table */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        box_clear(c);
        tsv(big, sizeof big, 3, 21, "c");
        CHECK(ui_platform_set(c, "clipboard_text", big) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "paste.table", NULL, 0));
        box_clear(c);
        tsv(big, sizeof big, 150, 20, "||||||||");                                /* each pipe written \\| */
        CHECK(ui_platform_set(c, "clipboard_text", big) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "paste.table", NULL, 0)) CHECK(ui_click_id(c, "paste.table") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "That table is larger than a message can carry."));
        box_clear(c);
        /* An edited message's table comes back as a card. */
        CHECK(ui_platform_set(c, "clipboard_text", "K\tV\nk1\tv1") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        CHECK(ui_key(c, "Up", 0, 0) == 0 && ui_sync(c) == 0);
        { char cid0[32]; CHECK_SCREEN(c, card_id(c, cid0, sizeof cid0)); }
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "composer", "tables_limits_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* `p`'s profile: `full` and `title`. */
static int profile_of(person *p, const char *full, const char *title) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_profile sp; memset(&sp, 0, sizeof sp);
    sp.full_name = ocw_slice_str(full); sp.title = ocw_slice_str(title);
    return ocw_encode_set_profile(&w, p->w.version, &sp) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* Where `name` comes in the comma-joined `list`, or -1. */
static int place_of(const char *list, const char *name) {
    int k = 0;
    for (const char *p = list; *p; k++) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (strstr(p, name) && (size_t)(strstr(p, name) - p) < n) return k;
        if (!e) break;
        p = e + 1;
    }
    return -1;
}

/* to_field_app:
 * - The To: field ranks people and channels together; @ limits to people and # to channels. (All clients)
 * - Prefix matches come before substring matches, people before channels. (All clients)
 * - People match by username, full name or title; rows show the title. (All clients)
 * - You, removed people, archived, unjoined and unnamed channels and DMs are never offered. (All clients)
 * - A choice is kept by id, not by a possibly shared name. (All clients)
 */
static void test_to_field_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info cats, jumbo, arch, unj;
    CHECK(ch_create(&r.carol, "bobcats", 1, &cats) == 0 && ch_create(&r.carol, "jumbo", 1, &jumbo) == 0 &&
          ch_create(&r.carol, "bo-archive", 1, &arch) == 0 && ch_update(&r.carol, arch.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0 &&
          ch_create(&r.bob, "bo-unjoined", 1, &unj) == 0);
    CHECK(profile_of(&r.alice, "Alice Bobrow", "Bosun") == 0 && profile_of(&r.dave, "Dave", "Bodyguard") == 0 && profile_of(&r.carol, "Carol Bo", "") == 0);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_user ru = { r.dave.id };
        CHECK(ocw_encode_remove_user(&w, r.alice.w.version, &ru) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char ms[600], nm[120];
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "newmsg.to") == 0 && ui_text(c, "bo") == 0 && ui_sync(c) == 0);
        matches(c, ms, sizeof ms);
        int pb = place_of(ms, "bob"), pa = place_of(ms, "alice"), pc = place_of(ms, "bobcats"), pj = place_of(ms, "jumbo");
        if (!(pb >= 0 && pc > pb && pj > pc && pa >= 0)) fprintf(stderr, "  matches: %s\n", ms);
        CHECK(pb >= 0 && pc > pb && pj > pc && pa >= 0);                         /* prefix before substring, people before channels */
        CHECK(place_of(ms, "carol") < 0 && place_of(ms, "dave") < 0 && place_of(ms, "bo-archive") < 0 && place_of(ms, "bo-unjoined") < 0);
        CHECK(ui_check(c, "composer", "to_ranked", &UI_DEFAULT) == 0);           /* alice's row shows her title, Bosun */
        /* @ people only; # channels only. */
        for (int k = 0; k < 2; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "@bo") == 0 && ui_sync(c) == 0);
        CHECK(place_of(matches(c, ms, sizeof ms), "bobcats") < 0 && place_of(ms, "bob") >= 0);
        for (int k = 0; k < 3; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "#bo") == 0 && ui_sync(c) == 0);
        CHECK(place_of(matches(c, ms, sizeof ms), "bobcats") >= 0 && place_of(ms, "alice") < 0);
        for (int k = 0; k < 3; k++) ui_key(c, "Backspace", 0, 0);
        /* By full name, picked by who it is: Alice Bobrow is alice, whatever bob is called. */
        CHECK(profile_of(&r.bob, "Alice Bobrow", "") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "Alice Bob") == 0 && ui_sync(c) == 0);
        matches(c, ms, sizeof ms);
        int ka = -1;
        for (int k = 0; k < 16 && ka < 0; k++) {
            char id[32]; snprintf(id, sizeof id, "newmsg.match.%d", k);
            if (ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "alice")) ka = k;
        }
        CHECK(ka >= 0);
        if (ka >= 0) {
            char id[32]; snprintf(id, sizeof id, "newmsg.match.%d", ka);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "newmsg.recipient.0", nm, sizeof nm) && !strcmp(nm, "Remove alice"));
        }
    }
    if (c) CHECK(ui_check_end(c, "composer", "to_field_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* formulas_app:
 * - $$…$$ in a line is a formula, typeset at the text's size on the line; lines between two lines of $$ are one shown centred on its own line. Fractions, sub- and superscripts, roots, Greek letters, common operators and relations, sums, products, integrals, {} and \left( … \right). (Desktop)
 * - A formula outside the supported subset shows its source in the code font, as does a formula being written. (Desktop)
 */
static void test_formulas_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "A circle's area is $$\\pi r^2$$, and the mean of two is $$\\frac{a+b}{2}$$ exactly.") == 0);
    uint64_t inl = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "Euler's identity:\n$$\n\\left( e^{i\\pi} \\right) + 1 = 0\n$$\nand a bound: $$\\sqrt[3]{x_1} \\leq \\sum_{k=0}^{n} \\alpha_k$$") == 0);
    CHECK(chan_post(&r.bob, 1, "Not supported: $$\\begin{matrix} a \\end{matrix}$$, so its source shows.") == 0);
    uint64_t last = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char bx[100];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, last, 40));
        CHECK(lands_soon(c, inl, 10));
        CHECK(ui_check(c, "composer", "formulas", &UI_DEFAULT) == 0);
        /* Written, it is its source. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "$$x^2$$") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "$$x^2$$"));
        CHECK(ui_check(c, "composer", "formulas_writing", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* spelling_app:
 * - The message box underlines each word it does not know, in English, with a dotted red line once the caret has left it. Never words with digits, mentions, channels, emoji, code or links. (Desktop)
 * - Right-clicking an underlined word offers up to five suggestions, "Add to dictionary" and "Ignore"; a suggestion replaces the word, and Ctrl+Z puts it back. (Desktop)
 * - "Add to dictionary" keeps the word in your own dictionary, synced to your other desktop clients; "Ignore" stops flagging it until the app closes. (Desktop)
 * - Preferences > Messages > Check spelling turns it off and on; it is on at first. (Desktop)
 */
static void test_spelling_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char bx[200], nm[120];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* The word, underlined once the caret has moved on. */
        CHECK(ui_text(c, "teh") == 0 && ui_sync(c) == 0 && !ui_tree_has(c, "composer.spell.0", NULL, 0));
        CHECK(ui_text(c, " quick brown fox") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.spell.0", nm, sizeof nm) && !strcmp(nm, "teh") &&
                        !ui_tree_has(c, "composer.spell.1", NULL, 0));
        CHECK(ui_check(c, "composer", "spelling", &UI_DEFAULT) == 0);
        /* Its menu: "the" first; chosen, it replaces the word; undone, it is back. */
        CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"composer.spell.0\",\"button\":\"right\"}", NULL, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.0", nm, sizeof nm) && !strcmp(nm, "the") && ui_tree_has(c, "menu.10", NULL, 0) &&
                        ui_tree_has(c, "menu.11", NULL, 0));
        CHECK(ui_click_id(c, "menu.0") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "the quick brown fox"));
        CHECK(!ui_tree_has(c, "composer.spell.0", NULL, 0));
        CHECK(ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "teh quick brown fox"));
        box_clear(c);
        /* Never checked: digits, mentions, channels, emoji, code, links. */
        CHECK(ui_text(c, "abc123 @zorbl #frobz :blorp: `qwzx` https://example.com/qwzxv ok") == 0 && ui_sync(c) == 0);
        CHECK(!ui_tree_has(c, "composer.spell.0", NULL, 0));
        box_clear(c);
        /* Add to dictionary: known from then on, and kept as a setting. */
        CHECK(ui_text(c, "zorblax and more") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer.spell.0", NULL, 0));
        CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"composer.spell.0\",\"button\":\"right\"}", NULL, 0) == 0 && ui_sync(c) == 0 &&
              ui_click_id(c, "menu.10") == 0 && ui_sync(c) == 0);
        CHECK(!ui_tree_has(c, "composer.spell.0", NULL, 0));
        char v[200] = "";
        for (int i = 0; i < 40 && !strstr(v, "zorblax"); i++) {
            ui_clock_advance(c, 50); ui_sync(c);
            ui_db(r.f.d, "SELECT value FROM client_settings WHERE key='spell.words.0'", v, sizeof v);
        }
        CHECK(strstr(v, "zorblax") != NULL);
        box_clear(c);
        /* Ignore: not flagged again while the app is open. */
        CHECK(ui_text(c, "qwfpgj and more") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer.spell.0", NULL, 0));
        CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"composer.spell.0\",\"button\":\"right\"}", NULL, 0) == 0 && ui_sync(c) == 0 &&
              ui_click_id(c, "menu.11") == 0 && ui_sync(c) == 0);
        CHECK(!ui_tree_has(c, "composer.spell.0", NULL, 0));
        box_clear(c);
        /* Turned off, nothing is underlined. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 &&
              ui_click_id(c, "prefs.spell.0") == 0 && ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "teh quick fox") == 0 && ui_sync(c) == 0);
        CHECK(!ui_tree_has(c, "composer.spell.0", NULL, 0));
    }
    room_close(&r);
}

/* spoilers_more_app:
 * - Copying across a hidden spoiler copies "[spoiler]" or "[spoiler: Label]". (Desktop)
 * - Under a covered spoiler, tables, links, channels, custom emoji and times stay hidden and inert. (Desktop)
 * - Spoilers in table cells cover the cell without shifting it; covers read "Spoiler". (Desktop)
 * - Enter inside an inline spoiler turns it into a block spoiler, so it keeps hiding everything. (Desktop)
 * - Deleting a spoiler's visible text in rich mode is refused. (Desktop)
 * - A >! spoiler line is not taken as a quote. (Desktop)
 * - >!hidden!< spoilers fit on one line and cannot be split by other markup. (All clients)
 */
static void test_spoilers_more_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "see >!https://x.example.com/a and #general!< then") == 0);
    uint64_t inl = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "```spoiler Ending\nthe butler\n```") == 0);
    uint64_t blk = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "| A | B |\n|---|---|\n| >!hid!< | open |") == 0);
    uint64_t cell = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, ">!a line that is not a quote!<") == 0);
    uint64_t line = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300], bx[300], id[80];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, line, 40));
        /* Covered: the link and the channel inside are not controls. */
        snprintf(id, sizeof id, "message.%llu.link.0", (unsigned long long)inl);
        CHECK(!ui_tree_has(c, id, NULL, 0));
        /* Copy text across them: the covers, not the words. */
        CHECK(msg_menu(c, inl) == 0 && ui_click_id(c, "menu.20") == 0 && ui_sync(c) == 0);
        CHECK(!strcmp(copied(c, nm, sizeof nm), "see [spoiler] then"));
        CHECK(msg_menu(c, blk) == 0 && ui_click_id(c, "menu.20") == 0 && ui_sync(c) == 0);
        CHECK(strstr(copied(c, nm, sizeof nm), "[spoiler: Ending]") != NULL);
        /* Revealed, the link is one. */
        snprintf(id, sizeof id, "message.%llu.spoiler.0", (unsigned long long)inl);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "message.%llu.link.0", (unsigned long long)inl);
        CHECK(ui_tree_has(c, id, NULL, 0));
        /* In a cell: a cover named Spoiler, the grid as it was. */
        snprintf(id, sizeof id, "message.%llu.spoiler.0", (unsigned long long)cell);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Show spoiler"));
        CHECK(ui_check(c, "composer", "spoiler_cell", &UI_DEFAULT) == 0);
        /* A >! line: a spoiler, not a quote. */
        CHECK(!strstr(msg_name_up(c, line, nm, sizeof nm), "a line that is not a quote"));
        /* Writing: Enter inside an inline spoiler makes it a block; its visible text cannot be deleted away. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, ">!one two!<") == 0 && ui_key(c, "Left", 0, 0) == 0 && ui_key(c, "Left", 0, 0) == 0 &&
              ui_key(c, "Left", 0, 0) == 0 && ui_key(c, "Left", 0, 0) == 0 && ui_key(c, "Left", 0, 0) == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "```spoiler") != NULL);
        box_clear(c);
        /* A deletion into its marks, which would leave its words in the open, is refused:
         * Delete against the closer, Backspace against the opener. */
        CHECK(ui_text(c, ">!ab!<") == 0 && ui_key(c, "Left", 0, 0) == 0 && ui_key(c, "Delete", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), ">!ab!<"));
        box_clear(c);
        CHECK(ui_text(c, ">!ab!<") == 0 && ui_key(c, "Home", 0, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 && ui_key(c, "Left", 0, 0) == 0 &&
              ui_key(c, "Backspace", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), ">!ab!<"));
    }
    if (c) CHECK(ui_check_end(c, "composer", "spoilers_more_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* rich_more_app:
 * - Editing that breaks formatting is tidied, leaving no stray markup. (Desktop)
 * - Deleting a formatted run's last letter removes its markup; deleting between two runs merges them. (Desktop)
 * - Arrow keys skip hidden markup in one press. (Desktop)
 * - Unformatting part of a run splits it; formatting a partly formatted range covers all of it. (Desktop)
 * - Bold, italic, strikethrough, code, links and quotes are rendered; inline markup is hidden; list and quote markers stay faint. (Desktop)
 */
static void test_rich_more_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char bx[300];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* One Right over a hidden mark: past "*" and onto "b". */
        CHECK(ui_text(c, "a *bold* z") == 0 && ui_key(c, "Home", 0, 0) == 0);
        for (int k = 0; k < 3; k++) ui_key(c, "Right", 0, 0);
        CHECK(ui_text(c, "X") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "a *bXold* z"));
        /* Bold off the middle: split in two. */
        box_clear(c);
        /* A run's only letter deleted (the caret come to it): its marks go too; the space between two runs deleted: one run. */
        CHECK(ui_text(c, "x *b* y") == 0 && ui_key(c, "Left", 0, 0) == 0 && ui_key(c, "Left", 0, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "x  y"));
        box_clear(c);
        CHECK(ui_text(c, "*a* *b* z") == 0 && ui_key(c, "Home", 0, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 && ui_key(c, "Delete", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "*ab* z"));
        box_clear(c);
        CHECK(ui_text(c, "*one two three*") == 0 && ui_key(c, "End", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "*one two three*"));
        for (int k = 0; k < 6; k++) ui_key(c, "Left", 0, 0);
        for (int k = 0; k < 3; k++) ui_key(c, "Left", 0, 1);
        CHECK(ui_key(c, "b", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "*one* two *three*"));
        /* Bold over a partly bold range: all of it. */
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_key(c, "b", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "*one two three*"));
        /* A run broken by deleting across its end: no stray mark left. */
        box_clear(c);
        CHECK(ui_text(c, "x *ab* y") == 0 && ui_key(c, "End", 0, 0) == 0);
        for (int k = 0; k < 4; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "x *a*") || !strcmp(bx, "x a"));
        CHECK(ui_text(c, " _it_ ~st~ `co` [l](https://example.com)") == 0 && ui_key(c, "Return", 0, 1) == 0 &&
              ui_text(c, "> q") == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "- li") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "rich_rendered", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* links_more_app:
 * - openchime:// links open inside the app; only http and https go to the browser. (All clients)
 * - Links open on release over the same link, not after a drag; labelled links ask first. (Desktop)
 * - A labelled link shows its real address while hovered. (Desktop)
 * - A labelled link's address tooltip is cut at 80 characters. (Desktop)
 * - A labelled link's address shows while writing and hides once sent. (Desktop)
 * - #channel references are clickable, also in tables. (Desktop)
 */
static void test_links_more_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dest;
    CHECK(ch_create(&r.bob, "dest-room", 1, &dest) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, dest.channel_id, NULL) == 0);
    CHECK(chan_post(&r.bob, 1, "bare https://plain.example.com/x") == 0);
    uint64_t bare = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "[short](https://long.example.com/a/very/long/path/that/goes/on/and/on/past/eighty/characters/for/sure/yes)") == 0);
    uint64_t lab = newest(r.f.d, 1);
    char inapp[160];
    snprintf(inapp, sizeof inapp, "go openchime:///c/%llu now", (unsigned long long)dest.channel_id);
    CHECK(chan_post(&r.bob, 1, inapp) == 0);
    uint64_t oc = newest(r.f.d, 1);
    CHECK(chan_post(&r.bob, 1, "| where |\n|---|\n| #dest-room |") == 0);
    uint64_t tb = newest(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[200];
        int l, t, rr, b;
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, tb, 40));
        /* A click opens it in the browser; a drag off it opens nothing. */
        free(ui_platform_clear(c));
        snprintf(id, sizeof id, "message.%llu.link.0", (unsigned long long)bare);
        CHECK(item_rect(c, id, &l, &t, &rr, &b) && ui_click_at(c, id, 0.5, 0.5) == 0 && ui_sync(c) == 0);
        char *pl = ui_platform_clear(c);
        CHECK(pl && strstr(pl, "https://plain.example.com/x"));
        free(pl);
        CHECK(flow_advance(&r.f, 2000, 1000) == 0);
        CHECK(ui_drag(c, (l + rr) / 2, (t + b) / 2, (l + rr) / 2 + 200, (t + b) / 2 + 40) == 0 && ui_sync(c) == 0);
        pl = ui_platform(c);
        CHECK(pl && !strstr(pl, "plain.example.com"));
        free(pl);
        CHECK(ui_click_at(c, "tab.messages", 0.5, 0.5) == 0 && ui_sync(c) == 0);   /* a click elsewhere, ending the drag's selection */
        /* Hovered, the labelled one shows where it goes, cut short. */
        snprintf(id, sizeof id, "message.%llu.link.0", (unsigned long long)lab);
        CHECK(item_rect(c, id, &l, &t, &rr, &b) && ui_move(c, (l + rr) / 2, (t + b) / 2) == 0 && ui_clock_advance(c, 700) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "link_hover", &UI_DEFAULT) == 0);
        /* openchime:// opens here, not in the browser. */
        free(ui_platform_clear(c));
        snprintf(id, sizeof id, "message.%llu.link.0", (unsigned long long)oc);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #dest-room"));
        pl = ui_platform(c);
        CHECK(pl && !strstr(pl, "\"browser\""));
        free(pl);
        /* A #channel in a table cell opens it on a click: down the cell's column until it does. */
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, tb, 40));
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)tb);
        int opened = 0;
        if (item_rect(c, id, &l, &t, &rr, &b))
            for (int y = t + 4; y < b && !opened; y += 4)
                for (int x = l + 20; x < l + 140 && !opened; x += 20) {
                    if (ui_click_at(c, id, (double)(x - l) / (rr - l), (double)(y - t) / (b - t)) != 0 || ui_sync(c) != 0) break;
                    opened = ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #dest-room");
                }
        CHECK(opened);
        /* Writing a labelled link: its address shown in the box; sent, only the label. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "[docs](https://docs.example.com/p)") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "link_writing", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        uint64_t mine = newest(r.f.d, dest.channel_id);
        CHECK(lands_soon(c, mine, 40) && ui_check(c, "composer", "link_sent", &UI_DEFAULT) == 0);   /* the label alone, drawn */
    }
    room_close(&r);
}

/* A small picture and a two-frame animation, as the clipboard would hold them. */
static const unsigned char PNG8[] = "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x08\x00\x00\x00\x08\x08\x02\x00\x00\x00\x4b\x6d\x29\xdc\x00\x00\x00\x11\x49\x44\x41\x54\x78\x9c\x63\x38\xa1\xa1\x81\x15\x31\x0c\x2d\x09\x00\x82\x5d\x46\x01\x6a\x8d\x16\x6b\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";
static const unsigned char GIF2[] = "\x47\x49\x46\x38\x39\x61\x02\x00\x02\x00\x80\x00\x00\xff\x00\x00\x00\x00\xff\x21\xff\x0b\x4e\x45\x54\x53\x43\x41\x50\x45\x32\x2e\x30\x03\x01\x00\x00\x00\x21\xf9\x04\x00\x0a\x00\x00\x00\x2c\x00\x00\x00\x00\x02\x00\x02\x00\x00\x02\x03\x04\x00\x05\x00\x21\xf9\x04\x00\x0a\x00\x00\x00\x2c\x00\x00\x00\x00\x02\x00\x02\x00\x00\x02\x03\x4c\x12\x05\x00\x3b";

/* `n` bytes of `b` written to `name` in the temporary folder; its path in `out`. */
static int write_tmp(const char *name, const unsigned char *b, size_t n, char *out, size_t cap) {
    const char *td = getenv("TMPDIR");
    snprintf(out, cap, "%s/oc-composer-%d-%s", td && *td ? td : "/tmp", (int)getpid(), name);
    FILE *f = fopen(out, "wb");
    if (!f) return -1;
    int ok = fwrite(b, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}

/* paste_media_app:
 * - Image pastes the clipboard's own picture, or renders the cells to "pasted-table-<date>-<time>.png"; failure says to paste as a table. (Desktop)
 * - "Paste as image" takes the picture even when text came too. (Desktop)
 * - Pasting copied files attaches them. (Desktop)
 * - Pasting an image keeps a GIF animated; text on the clipboard wins. (Desktop)
 * - Table paste uses the clipboard's HTML when it matches, keeping links and bold. (Desktop)
 * - Pasted cells keep the links and bold of the clipboard's HTML. (Desktop)
 * - An HTML table paste keeps links, bold, italic and line breaks; spans keep their place; other tags drop. (All clients)
 */
static void test_paste_media_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], bx[600], png[512], gif[512], doc[512];
        CHECK(write_tmp("p.png", PNG8, sizeof PNG8 - 1, png, sizeof png) == 0 && write_tmp("a.gif", GIF2, sizeof GIF2 - 1, gif, sizeof gif) == 0 &&
              write_tmp("notes.txt", (const unsigned char *)"some notes\n", 11, doc, sizeof doc) == 0);
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0);
        /* A picture alone: attached as pasted-image-…png. */
        CHECK(ui_platform_set(c, "clipboard_image", png) == 0 && ui_platform_set(c, "clipboard_text", "") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.0", nm, sizeof nm) && strstr(nm, "pasted-image-20260101-"));
        CHECK(ui_click_id(c, "composer.file.0") == 0 && ui_sync(c) == 0);
        /* Text with it: the text wins. */
        CHECK(ui_platform_set(c, "clipboard_text", "words instead") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, !strcmp(box(c, bx, sizeof bx), "words instead") && !ui_tree_has(c, "composer.file.0", NULL, 0));
        box_clear(c);
        /* Cells, with a picture of them too: Image takes the picture. */
        CHECK(ui_platform_set(c, "clipboard_text", "A\tB\n1\t2") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0 && ui_click_id(c, "paste.image") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.0", nm, sizeof nm) && strstr(nm, "pasted-table-") && ui_tree_has(c, "tray.0.alt", NULL, 0));   /* a picture: it takes a description */
        CHECK(ui_click_id(c, "composer.file.0") == 0 && ui_sync(c) == 0);
        /* Cells with no picture: rendered to pasted-table-…png. */
        CHECK(ui_platform_set(c, "clipboard_image", "") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0 && ui_click_id(c, "paste.image") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.0", nm, sizeof nm) && strstr(nm, "pasted-table-20260101-") && !ui_shows(c, "74 B"));
        CHECK(ui_click_id(c, "composer.file.0") == 0 && ui_sync(c) == 0);
        /* A GIF stays a GIF, sent and drawn moving. */
        CHECK(ui_platform_set(c, "clipboard_text", "") == 0 && ui_platform_set(c, "clipboard_image", gif) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.0", nm, sizeof nm) && strstr(nm, ".gif"));
        CHECK(ui_click_id(c, "composer.file.0") == 0 && ui_sync(c) == 0);
        CHECK(ui_platform_set(c, "clipboard_image", "") == 0);
        /* Copied files: attached. */
        CHECK(ui_platform_set(c, "clipboard_files", doc) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.file.0", nm, sizeof nm) && strstr(nm, "notes.txt"));
        CHECK(ui_click_id(c, "composer.file.0") == 0 && ui_platform_set(c, "clipboard_files", "") == 0 && ui_sync(c) == 0);
        /* A table with its HTML: the HTML's bold, italic, link and break kept; other tags dropped. */
        CHECK(ui_platform_set(c, "clipboard_html",
                  "<table><tr><th>Name</th><th>Link</th></tr><tr><td><b>Bo</b> <i>it</i><br>two<span>!</span><font>f</font></td>"
                  "<td><a href=\"https://example.com/l\">site</a></td></tr></table>") == 0 &&
              ui_platform_set(c, "clipboard_text", "Name\tLink\nBo it two!f\tsite") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "paste.table") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, strstr(box(c, bx, sizeof bx), "*Bo* _it_<br>two!f") && strstr(bx, "[site](https://example.com/l)") && !strstr(bx, "<span"));
        CHECK(ui_platform_set(c, "clipboard_html", "") == 0);
        box_clear(c);
        unlink(png); unlink(gif); unlink(doc);
    }
    if (c) CHECK(ui_check_end(c, "composer", "paste_media_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* wide_held_app:
 * - Wide tables scroll sideways with a horizontal wheel or Shift+wheel. (Desktop)
 * - Wide tables scroll sideways in their own frame, remembered, with "+N more rows". (Desktop)
 * - Columns size between 40 and 320; larger tables show 200 rows and summarise the rest. (Desktop)
 * - If the member count is not known yet, the composer says "Checking how many people @x reaches...". (All clients)
 * - A held broadcast resumes only if the box still holds the same text. (Desktop)
 * - Leaving a conversation drops sends held there. (Desktop)
 */
static void test_wide_held_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_BROADCAST_MENTIONS=everyone", "OPENCHIME_BROADCAST_LARGE=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    /* Twenty columns by 150 rows: wider than the pane, and more cells than are drawn. */
    static char md[60000];
    size_t o = 0;
    for (int y = -2; y < 150; y++) {
        for (int x = 0; x < 20; x++) {
            if (y == -2) o += (size_t)snprintf(md + o, sizeof md - o, "| Column number %d ", x);
            else if (y == -1) o += (size_t)snprintf(md + o, sizeof md - o, "|---");
            else o += (size_t)snprintf(md + o, sizeof md - o, "| r%dc%d ", y, x);
        }
        o += (size_t)snprintf(md + o, sizeof md - o, "|\n");
    }
    CHECK(chan_post(&r.bob, 1, md) == 0);
    uint64_t wide = newest(r.f.d, 1);
    ocw_channel_info other;
    CHECK(ch_create(&r.carol, "elsewhere", 1, &other) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[48];
        int l, t, rr, b;
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, wide, 40));
        /* Long, so cut: opened with Show more, then drawn as a grid. */
        snprintf(id, sizeof id, "message.%llu.expand", (unsigned long long)wide);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "wide_table", &UI_DEFAULT) == 0);           /* "+31 more rows", columns at their caps */
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)wide);
        CHECK(item_rect(c, id, &l, &t, &rr, &b));
        int mx = (l + rr) / 2, my = (t + b) / 2, top0 = t;
        /* Sideways, by a sideways wheel, then by Shift+wheel: the grid moves, the pane does not.
         * Down the message until the pointer is over the grid. */
        int w0 = 0, h0 = 0, w1 = 0, h1 = 0;
        uint8_t *before = ui_shot(c, &w0, &h0), *after = NULL;
        int moved = 0;
        for (my = t + 8; my < b && !moved; my += 16) {
            CHECK(ui_wheel_ex(c, mx, my, 3, 0, 0) == 0 && ui_sync(c) == 0);
            free(after);
            after = ui_shot(c, &w1, &h1);
            moved = before && after && w0 == w1 && memcmp(before, after, (size_t)w0 * h0 * 4) != 0;
        }
        my -= 16;
        CHECK(moved);
        free(before);
        CHECK(item_rect(c, id, &l, &t, &rr, &b) && t == top0);                   /* the message did not move */
        CHECK(ui_wheel_ex(c, mx, my, 0, -3, 1) == 0 && ui_sync(c) == 0);
        uint8_t *after2 = ui_shot(c, &w1, &h1);
        CHECK(after2 && after && memcmp(after, after2, (size_t)w0 * h0 * 4) != 0);
        free(after);
        /* Away and back: where it was scrolled to. */
        CHECK(open_conv(c, other.channel_id) == 0 && open_conv(c, 1) == 0 && lands_soon(c, wide, 40));
        uint8_t *back = ui_shot(c, &w1, &h1);
        int same = back && after2 && item_rect(c, id, &l, &t, &rr, &b);
        for (int y = t; same && y < b; y++)                                       /* the message's own pixels, not the caret's */
            if (memcmp(after2 + ((size_t)y * w0 + l) * 4, back + ((size_t)y * w0 + l) * 4, (size_t)(rr - l) * 4)) same = 0;
        CHECK(same);
        free(after2); free(back);
        /* A broadcast while #general's members are not in (the daemon held, the list asked
         * for on the way back from elsewhere): checking, held. Changed meanwhile: not resumed. */
        CHECK(open_conv(c, other.channel_id) == 0 && ui_sync(c) == 0 && kill(r.f.d->pid, SIGSTOP) == 0);
        CHECK(ui_click_id(c, "conv.1") == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@channel held one") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK(ui_clock_advance(c, 100) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Checking how many people @channel reaches"));
        CHECK(ui_text(c, "!") == 0);
        CHECK(kill(r.f.d->pid, SIGCONT) == 0 && ui_sync(c) == 0 && ui_clock_advance(c, 2000) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Notify 4 people?") && said(r.f.d, 1, "held one") == 0);
        box_clear(c);
        /* Held, then left for another conversation: dropped. */
        char oid[32];
        snprintf(oid, sizeof oid, "conv.%llu", (unsigned long long)other.channel_id);
        CHECK(open_conv(c, other.channel_id) == 0 && ui_sync(c) == 0 && kill(r.f.d->pid, SIGSTOP) == 0);
        CHECK(ui_click_id(c, "conv.1") == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "@channel left behind") == 0 && ui_key(c, "Return", 0, 0) == 0);
        CHECK(ui_click_id(c, oid) == 0);
        CHECK(kill(r.f.d->pid, SIGCONT) == 0 && ui_sync(c) == 0 && ui_clock_advance(c, 2000) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Notify 4 people?") && said(r.f.d, 1, "left behind") == 0);
    }
    if (c) CHECK(ui_check_end(c, "composer", "wide_held_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* smart_punct_app:
 * - Smart punctuation, off by default, turns quotes, --, ..., ->, <- and => into their typographic forms as you type; Ctrl+Z takes one back. Never inside code. (Desktop)
 * - Show long links shortened, off by default, draws a bare link over 40 characters cut with "…"; it opens and copies whole. (Desktop)
 */
static void test_smart_punct_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        static const char typed[] = "\"a\" -- b... ->";
        CHECK(open_conv(c, 1) == 0);
        /* Off, as everyone starts: typed as typed. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, typed) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_composer_has(c, "-- b... ->"));          /* the tree escapes the quotes */
        CHECK(field_type(c, "") == 0);
        /* Both on. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 30 && !ui_tree_has(c, "prefs.shortlinks.1", NULL, 0); k++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }
        CHECK(ui_click_id(c, "prefs.smartpunct.1") == 0 && ui_click_id(c, "prefs.shortlinks.1") == 0 &&
              ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        /* Typed again: “a” — b… →; Ctrl+Z puts the arrow back as typed. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, typed) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_composer_has(c, "\xE2\x80\x9C" "a" "\xE2\x80\x9D \xE2\x80\x94 b\xE2\x80\xA6 \xE2\x86\x92"));
        CHECK(ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_composer_has(c, "b\xE2\x80\xA6 ->"));
        /* Not in code. */
        CHECK(field_type(c, "`a -- b`") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_composer_has(c, "`a -- b`"));
        /* A long link, sent: drawn cut, its address whole in the message and in a copy. */
        /* Typed in two: one text event carries at most 63 bytes. */
        CHECK(field_type(c, "see https://example.com/a/very/long/path/that/goe") == 0 && ui_text(c, "s/on/and/on/for/a/while/until/it/is/far/too/long/x") == 0 && ui_key(c, "Return", 0, 0) == 0 && synced_soon(c, 20));
        uint64_t mid = newest_in(r.f.d, 1);
        CHECK(said(r.f.d, 1, "https://example.com/a/very/long/path/that/goes/on/and/on/for/a/while/until/it/is/far/too/long/x") == 1);
        CHECK(ui_check(c, "composer", "short_link", &UI_DEFAULT) == 0);
        {
            char nm[600] = "";
            CHECK(msg_menu(c, mid) == 0 && ui_click_id(c, "menu.20") == 0 && ui_sync(c) == 0);
            CHECK(!strcmp(copied(c, nm, sizeof nm), "see https://example.com/a/very/long/path/that/goes/on/and/on/for/a/while/until/it/is/far/too/long/x"));
        }
    }
    if (c) CHECK(ui_check_end(c, "composer", "smart_punct_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* toolbar_app:
 * - Action buttons: Attach a file, Record a video message, Emoji, Mention someone, Hold to talk (Ctrl+Shift+Space), Free talk (Ctrl+Shift+T), Send, Send later, Insert a time. (Desktop)
 * - Video message appears only with a camera; icons drop off on narrow windows so Send stays. (Desktop)
 */
static void test_toolbar_app(void) {
    char data[256], e1[300];
    CHECK(speech_data(data, sizeof data) == 0);
    snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    const char *env[] = { "OPENCHIME_DEV_HARNESS_SPEECH=on", e1, NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    static const char *const dev[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", "OPENCHIME_DEV_CAPTURE=synthetic", NULL };
    ui_client_env_next = dev;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        CHECK(open_conv(c, 1) == 0);
        /* With a camera and a microphone: every button, by name. */
        static const struct { const char *id, *name; } A[] = {
            { "composer.attach", "Attach a file" }, { "composer.video", "Record a video message" }, { "composer.emoji", "Emoji" },
            { "composer.mention", "Mention someone" }, { "composer.mic", "Talk" }, { "composer.freetalk", "Free talk, off" },
            { "composer.send", "Send, nothing to send" }, { "composer.schedule", "Send later, nothing to schedule" },
            { "composer.time", "Insert a time" },
        };
        for (size_t k = 0; k < sizeof A / sizeof A[0]; k++) {
            int ok = ui_tree_has(c, A[k].id, nm, sizeof nm) && !strcmp(nm, A[k].name);
            if (!ok) printf("    %s: \"%s\"\n", A[k].id, nm);
            CHECK_SCREEN(c, ok);
        }
        /* Their tooltips carry the shortcuts: talking's, on the frame. */
        int l, t, rr, b;
        CHECK(item_rect(c, "composer.mic", &l, &t, &rr, &b) && ui_move(c, (l + rr) / 2, (t + b) / 2) == 0 &&
              ui_clock_advance(c, 600) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "tooltip_talk", &UI_DEFAULT) == 0);
        CHECK(item_rect(c, "composer.freetalk", &l, &t, &rr, &b) && ui_move(c, (l + rr) / 2, (t + b) / 2) == 0 &&
              ui_clock_advance(c, 600) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "composer", "tooltip_free_talk", &UI_DEFAULT) == 0);
        /* Narrow: the icons drop off, Send stays. */
        ui_settings narrow = UI_DEFAULT;
        narrow.w = 640; narrow.dpi = 144;           /* as narrow as the window goes, at 150% */
        CHECK(ui_settings_apply(c, &narrow) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.send", NULL, 0) && ui_tree_has(c, "composer.send", nm, sizeof nm));
        {
            int gone = 0;
            for (size_t k = 0; k < sizeof A / sizeof A[0]; k++) {
                int l2, t2, r2, b2;
                if (!strcmp(A[k].id, "composer.send")) continue;
                if (!ui_tree_has(c, A[k].id, NULL, 0) || (item_rect(c, A[k].id, &l2, &t2, &r2, &b2) && r2 <= l2)) gone++;
            }
            CHECK_SCREEN(c, gone > 0);
        }
        CHECK(ui_check(c, "composer", "toolbar_narrow", &narrow) == 0);
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0 && ui_sync(c) == 0);
        CHECK(ui_check_end(c, "composer", "toolbar_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

int run_composer_tests(void) {
    printf("composer: mentions, times, broadcasts, emoticons, autocomplete, To:, tables, spoilers, links, rich text, sending, toolbar, pasting, formatting, keys, preview, channel links, input methods\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(mentions);
    FLOW(mentions_outside);
    FLOW(broadcast_wire);
    FLOW(sending_app);
    FLOW(formatting_app);
    FLOW(preview_spoilers_links_app);
    FLOW(autocomplete_app);
    FLOW(mentions_app);
    FLOW(broadcast_app);
    FLOW(tables_app);
    FLOW(times_app);
    FLOW(colors_app);
    FLOW(rich_paste_app);
    FLOW(markdown_app);
    FLOW(box_app);
    FLOW(tables_limits_app);
    FLOW(to_field_app);
    FLOW(spoilers_more_app);
    FLOW(rich_more_app);
    FLOW(links_more_app);
    FLOW(paste_media_app);
    FLOW(wide_held_app);
    FLOW(toolbar_app);
    FLOW(smart_punct_app);
    FLOW(spelling_app);
    FLOW(formulas_app);
    return failures;
}
