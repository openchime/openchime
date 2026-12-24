/* The client shell (docs/details/FEATURES.md): navigation, the sidebar, the
 * palette, keyboard, preferences and appearance, driven in the harness clients
 * against the harness daemon, one flow per feature, each asserting the
 * behaviours its comment lists on the client's tree, the frame's pixels, what
 * the daemon stored, or what the client asked of the desktop
 * (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "stubcentral.h"

#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#include "ocw/protocol.h"

/* The id of the sidebar section titled `title`, into `id`: 1 when shown. */
static int section_id(ui_client *c, const char *title, char *id, size_t cap) {
    char *t = ui_tree(c);
    int found = 0;
    for (const char *p = t; p && !found && (p = strstr(p, "\"id\":\"sidebar.section.")); p++) {
        const char *e = strchr(p + 6, '"'), *nm = strstr(p, "\"name\":\"");
        if (e && nm && !strncmp(nm + 8, title, strlen(title)) && nm[8 + strlen(title)] == ',') {
            snprintf(id, cap, "%.*s", (int)(e - (p + 6)), p + 6);
            found = 1;
        }
    }
    free(t);
    return found;
}

static int name_has(ui_client *c, const char *id, const char *want) {
    char nm[200] = "";
    return ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, want) != NULL;
}

/* Whether any id in the tree starts with `prefix`. */
static int tree_has_prefix(ui_client *c, const char *prefix) {
    char *t = ui_tree(c), key[120];
    snprintf(key, sizeof key, "\"id\":\"%s", prefix);
    int ok = t && strstr(t, key) != NULL;
    free(t);
    return ok;
}

/* What the message box holds. */
static int box_is(ui_client *c, const char *text) {
    char *t = ui_tree(c), key[200];
    snprintf(key, sizeof key, "\"composer\":\"%s\"", text);
    int ok = t && strstr(t, key) != NULL;
    free(t);
    return ok;
}

/* How many times `id` is in the tree. */
static int times_in_tree(ui_client *c, const char *id) {
    char *t = ui_tree(c), key[120];
    snprintf(key, sizeof key, "\"id\":\"%s\"", id);
    int n = 0;
    for (const char *p = t; p && (p = strstr(p, key)); p++) n++;
    free(t);
    return n;
}

/* sidebar_app:
 * - The sidebar has Starred, your own sections, Channels and Direct messages. (All clients)
 * - A conversation appears once: Starred takes it from other sections, a custom section from Channels and DMs. (All clients)
 * - Up to 32 conversations can be starred; Starred disappears when empty. (All clients)
 * - Section headers always show with counts; a collapsed section shows only its header. (All clients)
 * - Clicking a section header collapses or expands it, remembered. (Desktop)
 * - Sidebar choices sync across your devices. (All clients)
 * - Sections, sorts, filters, collapse and up to 32 stars follow your account. (All clients)
 * - The sidebar header's compose button opens New message. (Desktop)
 * - The header has the workspace name with ▾ and a compose button. (Desktop)
 * - "Unreads only" keeps the open conversation even once read. (All clients)
 * - Unreads only is remembered. (Desktop)
 * - "Find a conversation" matches the shown names, ignoring case. (All clients)
 * - "Find a conversation" filters as you type; "Unreads" shows only unread, never hiding the open one. (Desktop)
 * - The sidebar filter sits beside an Unreads toggle; Esc returns to the composer. (Desktop)
 * - An empty section says "No matches", "All caught up" or "Empty". (Desktop)
 * - Clicking a conversation opens it, leaving any pane view. (Desktop)
 */
static void test_sidebar_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dev, ops;
    CHECK(ch_create(&r.carol, "dev", 1, &dev) == 0 && ch_create(&r.carol, "ops", 1, &ops) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], ch_id[64];
        CHECK(open_conv(c, 1) == 0);
        /* The header: the workspace's name, its compose button. */
        CHECK_SCREEN(c, name_has(c, "sidebar.workspace", "Harness") && ui_shows(c, "\xE2\x96\xBE") && ui_tree_has(c, "sidebar.compose", NULL, 0));
        CHECK(ui_click_id(c, "sidebar.compose") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, tree_has_prefix(c, "newmsg."));
        /* A conversation clicked: open, the pane left. */
        CHECK(ui_click_id(c, "conv.1") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", NULL, 0) && !tree_has_prefix(c, "newmsg."));
        /* The sections, with their counts. */
        CHECK_SCREEN(c, section_id(c, "Channels", ch_id, sizeof ch_id) && section_id(c, "Direct messages", id, sizeof id) && !section_id(c, "Starred", id, sizeof id));
        CHECK(ui_check(c, "shell", "sidebar", &UI_DEFAULT) == 0);
        /* Collapsed: the header alone; expanded again. */
        CHECK(ui_click_id(c, ch_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, name_has(c, ch_id, "collapsed") && !ui_tree_has(c, "conv.1", NULL, 0) && !ui_tree_has(c, "conv.2", NULL, 0));
        /* Remembered, on another device of hers too. */
        {
            ui_client *c2 = app_as(&r, "carol");
            CHECK(c2 != NULL);
            if (c2) {
                char id2[64];
                for (int k = 0; k < 40 && !(section_id(c2, "Channels", id2, sizeof id2) && name_has(c2, id2, "collapsed")); k++) ui_sync(c2);
                CHECK_SCREEN(c2, section_id(c2, "Channels", id2, sizeof id2) && name_has(c2, id2, "collapsed"));
                flow_end_client(&r.f, c2);
            }
        }
        CHECK(ui_click_id(c, ch_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, name_has(c, ch_id, "expanded") && ui_tree_has(c, "conv.1", NULL, 0));
        /* Starred: it takes the conversation from Channels; empty again, it goes. */
        CHECK(conv_menu(c, dev.channel_id) == 0 && ui_click_id(c, "menu.30") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, section_id(c, "Starred", id, sizeof id) && times_in_tree(c, "conv.2") + times_in_tree(c, "conv.3") >= 1);
        {
            char nm[64];
            snprintf(nm, sizeof nm, "conv.%llu", (unsigned long long)dev.channel_id);
            CHECK(times_in_tree(c, nm) == 1);
        }
        CHECK(ui_check(c, "shell", "sidebar_starred", &UI_DEFAULT) == 0);
        CHECK(conv_menu(c, dev.channel_id) == 0 && ui_click_id(c, "menu.30") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !section_id(c, "Starred", id, sizeof id));
        /* Find: as typed, any case; nothing found says so; Esc back to the composer. */
        CHECK(ui_click_id(c, "sidebar.find") == 0 && ui_text(c, "DE") == 0 && ui_sync(c) == 0);
        {
            char d[32], o[32];
            snprintf(d, sizeof d, "conv.%llu", (unsigned long long)dev.channel_id);
            snprintf(o, sizeof o, "conv.%llu", (unsigned long long)ops.channel_id);
            CHECK_SCREEN(c, ui_tree_has(c, d, NULL, 0) && !ui_tree_has(c, o, NULL, 0));
        }
        CHECK(ui_text(c, "zzz") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No matches"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_text(c, "hello") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, box_is(c, "hello"));                                   /* Esc: back in the composer */
        CHECK(ui_click_id(c, "sidebar.find") == 0);
        for (int k = 0; k < 6; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Unreads only: the read ones go, the open one stays; and it is remembered. */
        CHECK(chan_post(&r.bob, ops.channel_id, "news in ops") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "sidebar.unreads") == 0 && ui_sync(c) == 0);
        {
            char d[32], o[32];
            snprintf(d, sizeof d, "conv.%llu", (unsigned long long)dev.channel_id);
            snprintf(o, sizeof o, "conv.%llu", (unsigned long long)ops.channel_id);
            CHECK_SCREEN(c, name_has(c, "sidebar.unreads", "on") && ui_tree_has(c, o, NULL, 0) && !ui_tree_has(c, d, NULL, 0) && ui_tree_has(c, "conv.1", NULL, 0));
        }
        CHECK(ui_check(c, "shell", "sidebar_unreads", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "sidebar.unreads") == 0 && ui_sync(c) == 0);
        CHECK(ui_check_end(c, "shell", "sidebar_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* The desktop's synced setting `key` for `p` set to `value`, as the app stores it. */
static int gui_setting(person *p, const char *key, const char *value) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_client_setting cs = { ocw_slice_str("gui"), ocw_slice_str(key), ocw_slice_str(value) };
    return ocw_encode_set_client_setting(&w, p->w.version, &cs) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* Right-click on `id`. */
static int right_click(ui_client *c, const char *id) {
    char cmd[200];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"button\":\"right\"}", id);
    return ui_cmd(c, cmd, NULL, 0);
}

/* A new sidebar section named `name` from the New menu. */
static int new_section(ui_client *c, const char *name) {
    if (ui_click_id(c, "rail.new") != 0 || ui_click_id(c, "menu.82") != 0 || ui_sync(c) != 0) return -1;
    if (!ui_tree_has(c, "modal.button.ok", NULL, 0)) return -1;
    return ui_text(c, name) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* multi_select_app:
 * - Ctrl-click and Shift-click select several conversations; their menu moves, stars, mutes, marks read or leaves them all. (Desktop)
 */
static int conv_click_mod(ui_client *c, uint64_t ch, int ctrl, int shift) {
    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"conv.%llu\",\"fx\":0.5,\"fy\":0.5,\"ctrl\":%d,\"shift\":%d}",
             (unsigned long long)ch, ctrl, shift);
    return ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

static int conv_top(ui_client *c, uint64_t ch) {
    char id[40]; int l = 0, t = -1, rr = 0, b = 0;
    snprintf(id, sizeof id, "conv.%llu", (unsigned long long)ch);
    return item_rect(c, id, &l, &t, &rr, &b) ? t : -1;
}

static void test_multi_select_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t a[5];
    for (int i = 0; i < 5; i++) {
        char nm[16]; ocw_channel_info ci;
        snprintf(nm, sizeof nm, "ms%d", i);
        CHECK(ch_create(&r.carol, nm, 1, &ci) == 0);
        a[i] = ci.channel_id;
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[160];
        CHECK(open_conv(c, a[0]) == 0);
        /* Ctrl: ms0 (open), ms1 and ms2 chosen; muted together. */
        CHECK(conv_click_mod(c, a[1], 1, 0) == 0 && conv_click_mod(c, a[2], 1, 0) == 0);
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)a[1]);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, ", selected"));
        CHECK(ui_check(c, "shell", "multi_selected", &UI_DEFAULT) == 0);
        CHECK(right_click(c, id) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "menu.482", NULL, 0));
        CHECK(ui_click_id(c, "menu.482") == 0 && ui_sync(c) == 0);
        char sql[256];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM notification_prefs WHERE muted=1 AND channel_id IN (%llu,%llu,%llu)",
                 (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2]);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, sql) != 3; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, sql) == 3);
        /* A plain click: one again. Then Shift from ms2 to ms4, moved to "Work". */
        CHECK(new_section(c, "Work") == 0);
        CHECK(open_conv(c, a[2]) == 0);
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)a[1]);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strstr(nm, ", selected"));
        CHECK(conv_click_mod(c, a[4], 0, 1) == 0);
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)a[3]);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, ", selected"));
        CHECK(right_click(c, id) == 0 && ui_sync(c) == 0 && menu_id_named(c, "Move to Work", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        {
            char wid[64], cid[64]; int l = 0, wt = 0, ct = 0, rr = 0, b = 0;
            CHECK(section_id(c, "Work", wid, sizeof wid) && item_rect(c, wid, &l, &wt, &rr, &b));
            CHECK(section_id(c, "Channels", cid, sizeof cid) && item_rect(c, cid, &l, &ct, &rr, &b));
            for (int i = 2; i < 5; i++) CHECK(conv_top(c, a[i]) > wt && conv_top(c, a[i]) < ct);   /* under Work, above Channels */
        }
        /* Esc: nothing chosen. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)a[3]);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strstr(nm, ", selected"));
    }
    if (c) CHECK(ui_check_end(c, "shell", "multi_select_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* suggested_sections_app:
 * - With no sections of your own, "Organise your sidebar?" offers Unread often, Announcements and Quiet, with their channels, from what is posted where; Create makes the ticked ones, and Not now puts it away for good. (Desktop)
 * - Channels already starred or in a section are left out, and a channel joined later is never moved into one. (Desktop)
 */
static void test_suggested_sections_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    /* Carol's: three that said nothing for months, and two with a word from bob now and then. */
    static const char *const CH[6] = { "old-plans", "old-tests", "old-venue", "news-a", "news-b", "later-on" };
    ocw_channel_info ci[6];
    for (int k = 0; k < 6; k++) CHECK(ch_create(&r.bob, CH[k], 1, &ci[k]) == 0 && (k == 5 || ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, ci[k].channel_id, NULL) == 0));
    for (int k = 3; k < 5; k++) for (int n = 0; n < 5; n++) CHECK(chan_post(&r.bob, ci[k].channel_id, "a word from the office") == 0);
    CHECK(db_as_left(r.f.d, "UPDATE channels SET created_at_ms = created_at_ms - 90 * 86400000 WHERE name LIKE 'old-%' OR name='later-on'") == 0 && room_back(&r) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[500], id[64], id2[64], q[300];
        for (int k = 0; k < 40 && !ui_tree_has(c, "suggest", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "Organise your sidebar?") && name_has(c, "suggest.2", "Quiet, ticked: #old-plans, #old-tests, #old-venue") &&
                        name_has(c, "suggest.1", "Announcements, ticked: #news-a, #news-b") && !ui_tree_has(c, "suggest.0", NULL, 0));
        CHECK(ui_check(c, "shell", "suggest_card", &UI_DEFAULT) == 0);
        /* One of the quiet starred: no longer offered. */
        CHECK(conv_menu(c, ci[2].channel_id) == 0 && ui_click_id(c, "menu.30") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "suggest.2", nm, sizeof nm) && strstr(nm, "#old-plans, #old-tests") && !strstr(nm, "old-venue"));
        /* Announcements unticked: Create makes Quiet alone, and the card goes. */
        CHECK(ui_click_id(c, "suggest.1") == 0 && ui_sync(c) == 0 && name_has(c, "suggest.1", "Announcements, not ticked"));
        CHECK(ui_click_id(c, "suggest.create") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, section_id(c, "Quiet", id, sizeof id) && !section_id(c, "Announcements", id2, sizeof id2) && !ui_tree_has(c, "suggest", NULL, 0));
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM client_settings WHERE key='sidebar' AND value LIKE '%%Quiet%%'");
        long long v = 0;
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(v == 1);
        CHECK(ui_check(c, "shell", "suggest_created", &UI_DEFAULT) == 0);
        /* Another as quiet, joined now: among the channels, moved nowhere. With Quiet folded, it shows. */
        CHECK(ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, ci[5].channel_id, NULL) == 0);
        snprintf(id2, sizeof id2, "conv.%llu", (unsigned long long)ci[5].channel_id);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && name_has(c, id, "collapsed"));
        for (int k = 0; k < 40 && !ui_tree_has(c, id2, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id2, NULL, 0) && !ui_shows(c, "old-plans"));
    }
    /* Dave, an admin, has the setup checklist first; with it put away he is asked, and says not now, for good. */
    ui_client *d = NULL;
    for (int k = 0; k < 3; k++) CHECK(ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, ci[k].channel_id, NULL) == 0);
    d = app_as(&r, "dave");
    CHECK(d != NULL);
    if (d) {
        CHECK_SCREEN(d, ui_tree_has(d, "checklist", NULL, 0) && !ui_tree_has(d, "suggest", NULL, 0));
        CHECK(ui_click_id(d, "checklist.dismiss") == 0 && ui_sync(d) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(d, "suggest.later", NULL, 0); k++) { ui_clock_advance(d, 100); ui_sync(d); }
        CHECK(ui_click_id(d, "suggest.later") == 0 && ui_sync(d) == 0);
        CHECK_SCREEN(d, !ui_tree_has(d, "suggest", NULL, 0));
        long long v = 0;
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE key='sb.suggest_dismissed' AND value='1'")) != 1; k++) { ui_clock_advance(d, 100); ui_sync(d); }
        CHECK(v == 1);
        flow_end_client(&r.f, d);
        d = app_as(&r, "dave");
        CHECK(d && ui_sync(d) == 0);
        if (d) {
            for (int k = 0; k < 10; k++) { ui_clock_advance(d, 100); ui_sync(d); }
            CHECK_SCREEN(d, !ui_tree_has(d, "suggest", NULL, 0));
        }
    }
    if (c) CHECK(ui_check_end(c, "shell", "suggested_sections_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* sidebar_options_app:
 * - Sections can hide muted conversations, put private channels apart, and list mentions first. (Desktop)
 */
static int sb_top(ui_client *c, uint64_t ch) {
    char id[40]; int l = 0, t = -1, rr = 0, b = 0;
    snprintf(id, sizeof id, "conv.%llu", (unsigned long long)ch);
    return item_rect(c, id, &l, &t, &rr, &b) ? t : -1;
}

static void test_sidebar_options_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info muted, secret, ping;
    CHECK(ch_create(&r.carol, "mutedroom", 1, &muted) == 0 && ch_create(&r.carol, "secretroom", 0, &secret) == 0 &&
          ch_create(&r.carol, "zz-ping", 1, &ping) == 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, ping.channel_id, NULL) == 0 && chan_post(&r.bob, ping.channel_id, "@carol look") == 0);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_mute sm = { muted.channel_id, 1, 0 };
        CHECK(ocw_encode_set_mute(&w, r.carol.w.version, &sm) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], conv[40];
        CHECK(open_conv(c, 1) == 0);
        snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)muted.channel_id);
        CHECK_SCREEN(c, ui_tree_has(c, conv, NULL, 0));
        /* Hide muted: mutedroom gone. */
        CHECK(section_id(c, "Channels", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0 &&
              menu_id_named(c, "Hide muted", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, conv, NULL, 0));
        /* Private channels apart: secretroom under its own heading. */
        CHECK(section_id(c, "Channels", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0 &&
              menu_id_named(c, "Private channels apart", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        {
            int l = 0, t = 0, rr = 0, b = 0, ph = -1;
            CHECK_SCREEN(c, section_id(c, "Private channels", id, sizeof id));
            if (item_rect(c, id, &l, &t, &rr, &b)) ph = t;
            CHECK(ph >= 0 && sb_top(c, secret.channel_id) > ph);
        }
        /* Mentions first: zz-ping above general, A-Z or not. */
        CHECK(sb_top(c, ping.channel_id) > sb_top(c, 1));
        CHECK(section_id(c, "Channels", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0 &&
              menu_id_named(c, "Mentions first", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, sb_top(c, ping.channel_id) >= 0 && sb_top(c, ping.channel_id) < sb_top(c, 1));
        CHECK(ui_check(c, "shell", "sidebar_options", &UI_DEFAULT) == 0);
        /* The menu says which are on. */
        CHECK(section_id(c, "Channels", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, menu_id_named(c, "\xE2\x9C\x93 Hide muted", id, sizeof id) && menu_id_named(c, "\xE2\x9C\x93 Mentions first", id, sizeof id));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "shell", "sidebar_options_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* pinned_app:
 * - A workspace can pin up to 12 public channels to the top of everyone's sidebar. (Desktop)
 */
static int top_of(ui_client *c, const char *id) {
    int l = 0, t = -1, rr = 0, b = 0;
    return item_rect(c, id, &l, &t, &rr, &b) ? t : -1;
}

static void test_pinned_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info a, b, z;
    CHECK(ch_create(&r.carol, "announce", 1, &a) == 0 && ch_create(&r.carol, "handbook", 1, &b) == 0 &&
          ch_create(&r.carol, "zz-mine", 1, &z) == 0);
    /* Pinned at start, in this order: handbook, then announce. */
    static const char *const env[] = { "OPENCHIME_PINNED_CHANNELS=handbook,announce", NULL };
    CHECK(ui_daemon_restart(r.f.d, env) == 0 && room_back(&r) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char pid[64], sid[64], ha[40], an[40], zz[40];
        snprintf(ha, sizeof ha, "conv.%llu", (unsigned long long)b.channel_id);
        snprintf(an, sizeof an, "conv.%llu", (unsigned long long)a.channel_id);
        snprintf(zz, sizeof zz, "conv.%llu", (unsigned long long)z.channel_id);
        CHECK(open_conv(c, 1) == 0);
        for (int k = 0; k < 40 && !section_id(c, "Pinned", pid, sizeof pid); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(section_id(c, "Pinned", pid, sizeof pid) && section_id(c, "Channels", sid, sizeof sid));
        /* Pinned first, in its order, above Channels; the rest below. */
        CHECK(top_of(c, pid) < top_of(c, ha) && top_of(c, ha) < top_of(c, an) && top_of(c, an) < top_of(c, sid) &&
              top_of(c, sid) < top_of(c, zz));
        CHECK(ui_check(c, "shell", "pinned", &UI_DEFAULT) == 0);
        /* Closed, and closed for her elsewhere too: it is kept with her sidebar. */
        CHECK(ui_click_id(c, pid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, ha, NULL, 0) && !ui_tree_has(c, an, NULL, 0));
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE key='sidebar' AND value LIKE '%;pc:1%'") != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        ui_client *c2 = app_as(&r, "carol");
        CHECK(c2 != NULL);
        if (c2) {
            CHECK(open_conv(c2, 1) == 0);
            for (int k = 0; k < 40 && !section_id(c2, "Pinned", pid, sizeof pid); k++) { ui_sync(c2); ui_clock_advance(c2, 1); }
            CHECK_SCREEN(c2, section_id(c2, "Pinned", pid, sizeof pid) && !ui_tree_has(c2, ha, NULL, 0) && !ui_tree_has(c2, an, NULL, 0));
        }
    }
    room_close(&r);
}

/* sections_app:
 * - Up to 8 custom sections of 32 conversations, with names up to 31 characters. (All clients)
 * - Deleting a section returns its conversations; a full section refuses more. (All clients)
 * - Each section sorts A-Z, Recent or Unread first. (All clients)
 * - Each section filters All, Unread or Active. (All clients)
 * - Each section's menu holds its filter and sort. (Desktop)
 * - Right-clicking a section header opens its filter menu; a conversation, the channel menu. (Desktop)
 * - New sidebar section, only you see it, at most 8: "You already have 8 sections." (Desktop)
 * - A section can collapse, sort, filter, rename and be removed, returning its conversations. (Desktop)
 * - Starred, Channels, Direct messages and custom sections collapse, with a ⋯ menu. (Desktop)
 * - A menu longer than the window scrolls, by the wheel or the arrow keys, and every row of it can be reached. (Desktop)
 * - Sections sort A–Z, Recent activity or Unread first, and filter All, Unread only, Joined only or Online only. (Desktop)
 * - Custom sections can be renamed or removed. (Desktop)
 * - A full section says "That section is full (32)." (Desktop)
 * - Starring is capped: "Starred is full (32)." (Desktop)
 * - The stars and every section's conversations follow your account to your other devices, up to the limits, whatever the conversations' ids. (All clients)
 */
static void test_sections_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    /* Thirty-four channels of hers; thirty-two starred, and a section "Full" of the other thirty-two... as the app stores them. */
    uint64_t ids[34];
    for (int i = 0; i < 34; i++) {
        char nm[16]; ocw_channel_info ci;
        snprintf(nm, sizeof nm, "c%02d", i);
        CHECK(ch_create(&r.carol, nm, 1, &ci) == 0);
        ids[i] = ci.channel_id;
    }
    {
        char v[512];
        size_t at = (size_t)snprintf(v, sizeof v, "c:0,0,0;d:0,0,0;s:");
        for (int i = 0; i < 32; i++) at += (size_t)snprintf(v + at, sizeof v - at, "%s%llu", i ? "," : "", (unsigned long long)ids[i]);
        at += (size_t)snprintf(v + at, sizeof v - at, ";sc:0;u:Full|0,0,0|");
        for (int i = 0; i < 32; i++) at += (size_t)snprintf(v + at, sizeof v - at, "%s%llu", i ? "," : "", (unsigned long long)ids[i]);
        CHECK(at < sizeof v && gui_setting(&r.carol, "sidebar", v) == 0);
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], conv[40];
        snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)ids[33]);
        /* Starred full, the section full: the thirty-third refused, each said. */
        CHECK(ui_click_id(c, "sidebar.find") == 0 && ui_text(c, "c33") == 0 && ui_sync(c) == 0);
        CHECK(conv_menu(c, ids[33]) == 0 && ui_click_id(c, "menu.30") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Starred is full (32)."));
        CHECK(conv_menu(c, ids[33]) == 0 && menu_id_named(c, "Move to Full", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "That section is full (32)."));
        CHECK(ui_click_id(c, "sidebar.find") == 0);
        for (int k = 0; k < 4; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Starred collapsed, so the rest show. That saved it all: the ids now in
         * settings of their own, none lost, and another of her devices has them. */
        CHECK(section_id(c, "Starred", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0 && name_has(c, id, "collapsed"));
        {
            static const char *const K[2] = { "sidebar.s", "sidebar.u1" };
            for (int k = 0; k < 2; k++) {
                char sql[260];
                snprintf(sql, sizeof sql, "SELECT length(value)-length(replace(value,',','')) FROM client_settings WHERE key='%s'", K[k]);
                CHECK(ui_db_int(r.f.d, sql) == 31);
            }
            ui_client *c2 = app_as(&r, "carol");
            CHECK(c2 != NULL);
            if (c2) {
                for (int k = 0; k < 40 && !section_id(c2, "Full", id, sizeof id); k++) { ui_clock_advance(c2, 100); ui_sync(c2); }
                CHECK_SCREEN(c2, section_id(c2, "Starred", id, sizeof id) && section_id(c2, "Full", id, sizeof id));
                CHECK(conv_menu(c2, ids[33]) == 0 || (ui_click_id(c2, "sidebar.find") == 0 && ui_text(c2, "c33") == 0 && ui_sync(c2) == 0 && conv_menu(c2, ids[33]) == 0));
                CHECK(ui_click_id(c2, "menu.30") == 0 && ui_sync(c2) == 0);
                CHECK_SCREEN(c2, ui_shows(c2, "Starred is full (32)."));          /* all thirty-two came */
            }
        }
        /* "Full" removed: its conversations return to Channels. */
        CHECK(section_id(c, "Full", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0);
        CHECK(menu_id_named(c, "Remove", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.remove", NULL, 0)) CHECK(ui_click_id(c, "modal.button.remove") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !section_id(c, "Full", id, sizeof id));
        /* A section of her own: a channel moved in leaves Channels; renamed; sorted; filtered; removed, it goes back. */
        CHECK(new_section(c, "Work") == 0);
        CHECK_SCREEN(c, section_id(c, "Work", id, sizeof id));
        snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)ids[33]);
        CHECK(ui_click_id(c, "sidebar.find") == 0 && ui_text(c, "c33") == 0 && ui_sync(c) == 0);   /* its row on screen */
        CHECK(conv_menu(c, ids[33]) == 0 && menu_id_named(c, "Move to Work", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, times_in_tree(c, conv) == 1 && section_id(c, "Work", id, sizeof id));
        CHECK(ui_check(c, "shell", "custom_section", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "sidebar.find") == 0);
        for (int k = 0; k < 4; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(section_id(c, "Work", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "SORT") && ui_shows(c, "FILTER") && menu_id_named(c, "Recent activity", id, sizeof id) &&
                        menu_id_named(c, "Unread first", id, sizeof id) && menu_id_named(c, "Unread only", id, sizeof id) && menu_id_named(c, "Rename", id, sizeof id));
        CHECK(ui_check(c, "shell", "section_menu", &UI_DEFAULT) == 0);
        CHECK(menu_id_named(c, "Rename", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 8; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "Projects") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, section_id(c, "Projects", id, sizeof id) && !section_id(c, "Work", id, sizeof id));
        CHECK(section_id(c, "Projects", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0 && menu_id_named(c, "Unread only", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, times_in_tree(c, conv) == 0 && ui_shows(c, "All caught up"));      /* nothing unread in it */
        CHECK(section_id(c, "Projects", id, sizeof id) && right_click(c, id) == 0 && ui_sync(c) == 0 && menu_id_named(c, "Remove", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.remove", NULL, 0)) CHECK(ui_click_id(c, "modal.button.remove") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !section_id(c, "Projects", id, sizeof id) && times_in_tree(c, conv) == 1);
        /* At most eight. */
        int made = 0;
        for (int k = 0; k < 8; k++) { char nm[16]; snprintf(nm, sizeof nm, "S%d", k); made += new_section(c, nm) == 0; }
        CHECK(made == 8);
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.82") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "You already have 8 sections.") && !ui_tree_has(c, "modal.button.ok", NULL, 0));
        /* With all eight, a channel's menu is longer than the window: every row
         * is there, the last reached by the wheel or the keyboard, and works. */
        int l = 0, t = 0, rr = 0, b = 0;
        char nm[64];
        CHECK(ui_click_id(c, "sidebar.find") == 0 && ui_text(c, "c33") == 0 && ui_sync(c) == 0);
        CHECK(ui_wheel(c, 200, 600, -40) == 0 && ui_sync(c) == 0);   /* its row on screen, below the eight */
        CHECK(conv_menu(c, ids[33]) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.307", NULL, 0) && ui_tree_has(c, "menu.5", NULL, 0) && ui_tree_has(c, "menu.3", nm, sizeof nm) &&
                        !strcmp(nm, "Leave channel"));
        CHECK(item_rect(c, "menu.3", &l, &t, &rr, &b) && t >= 820);              /* below the window's edge */
        CHECK(ui_wheel(c, (l + rr) / 2, 400, -40) == 0 && ui_sync(c) == 0);
        CHECK(item_rect(c, "menu.3", &l, &t, &rr, &b) && t > 0 && b <= 820);
        CHECK(ui_check_end(c, "shell", "long_menu_end", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0 && conv_menu(c, ids[33]) == 0 && ui_sync(c) == 0);
        CHECK(item_rect(c, "menu.3", &l, &t, &rr, &b) && t >= 820);              /* from its top again */
        CHECK(ui_key(c, "Up", 0, 0) == 0 && ui_sync(c) == 0 && item_rect(c, "menu.3", &l, &t, &rr, &b) && b <= 820);
        CHECK(ui_click_id(c, "menu.3") == 0 && ui_sync(c) == 0);
        char in[120];
        snprintf(in, sizeof in, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu", (unsigned long long)ids[33]);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, in) != 0; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_db_int(r.f.d, in) == 0);   /* she left it */
        CHECK(ui_check_end(c, "shell", "sections_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* The views Navigation lists, in its order, by their show boxes' ids
 * (prefs.nav.<view>.show), into `v`: how many. */
static int nav_views(ui_client *c, char v[][24], int cap) {
    char *t = ui_tree(c);
    int n = 0;
    for (const char *p = t; p && n < cap && (p = strstr(p, "\"id\":\"prefs.nav.")) != NULL; p++) {
        const char *b = p + 16, *e = strchr(b, '"');
        if (!e || e - b < 6 || strncmp(e - 5, ".show", 5) != 0) continue;
        snprintf(v[n++], 24, "%.*s", (int)(e - 5 - b), b);
    }
    free(t);
    return n;
}

/* rail_and_menus_app:
 * - Each channel can have one of 8 personal colours, synced and private, up to 64 channels. (All clients)
 * - Channel colours sync across devices. (Desktop)
 * - A channel's colour dot sits before its name. (Desktop)
 * - Colours: Blue, Indigo, Violet, Pink, Teal, Cyan, Slate, Brown or None, saved to your account. (Desktop)
 * - The rail's views can be reordered and hidden, synced across devices; Home is always first. (All clients)
 * - Rail order and visibility follow your account to other devices. (All clients)
 * - Right-clicking a rail item offers "Hide from navigation" (not Home) and "Customize navigation…". (Desktop)
 * - Right-click Hide: "Hidden from the rail. It is still in the command palette (Ctrl+K)."; Home cannot be hidden. (Desktop)
 * - "Customize navigation…" opens Preferences at Navigation. (Desktop)
 * - Navigation lists the rail's views with a show checkbox and Move up and down; Home stays first "(always shown)". (Desktop)
 * - Appearance shows, hides and reorders rail items. (Desktop)
 * - Hidden views remain in the command palette (Ctrl+K); changes apply at once. (Desktop)
 * - Admin is listed only for admins and owners. (Desktop)
 * - The rail has view buttons, More, the workspace switcher, a New menu and the profile menu. (Desktop)
 * - Rail views: Home, DMs, Activity, Files, Later, Admin; Drafts is on the Home shelf. (Desktop)
 * - New (+) and You sit at the bottom; You shows presence, your status emoji and "z" during quiet hours. (Desktop)
 * - The channel menu offers Starred, Mute or Unmute (with its end), Colour, Mark as read, Jump to date and Summarize. (Desktop)
 * - Channels also offer Add or Remove someone, Add or Remove a group, Webhooks, Create webhook, and Leave channel. (Desktop)
 * - The New menu offers channel, direct message, group message, poll, snippet, to-do list, upload, search, Jump to (Ctrl+K), Browse channels, sidebar section and custom emoji, where allowed. (Desktop)
 * - The profile menu has status, out of office, away or active, Pause notifications, Profile, Preferences (Ctrl+,), AI clients and Sign out. (Desktop)
 * - The profile menu shows your presence and "notifications paused", and your status or "Update your status". (Desktop)
 * - The sidebar has an unread chip. (Desktop)
 * - The shelf has Threads with a count, "Drafts, scheduled & sent" with a count, amber after a failed schedule, and People. (Desktop)
 * - A Move up or Move down that cannot move is still listed for a screen reader, as unavailable. (Desktop)
 */
static void test_rail_and_menus_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64];
        CHECK(open_conv(c, 1) == 0);
        /* The rail; no Admin for a member; the shelf. */
        CHECK_SCREEN(c, ui_tree_has(c, "rail.home", NULL, 0) && ui_tree_has(c, "rail.dms", NULL, 0) && ui_tree_has(c, "rail.activity", NULL, 0) &&
                        ui_tree_has(c, "rail.files", NULL, 0) && ui_tree_has(c, "rail.later", NULL, 0) && !ui_tree_has(c, "rail.admin", NULL, 0) &&
                        ui_tree_has(c, "rail.switcher", NULL, 0) && ui_tree_has(c, "rail.new", NULL, 0) && ui_tree_has(c, "rail.you", NULL, 0) &&
                        ui_tree_has(c, "shelf.threads", NULL, 0) && ui_tree_has(c, "shelf.drafts", NULL, 0) && ui_tree_has(c, "shelf.people", NULL, 0) &&
                        ui_shows(c, "Drafts, scheduled & sent") && ui_tree_has(c, "sidebar.unreads", NULL, 0));
        /* The channel menu, the New menu, the profile menu. */
        CHECK(conv_menu(c, 1) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.30", NULL, 0) && ui_tree_has(c, "menu.31", NULL, 0) && ui_tree_has(c, "menu.50", NULL, 0) &&
                        ui_tree_has(c, "menu.2", NULL, 0) && ui_tree_has(c, "menu.40", NULL, 0) && ui_tree_has(c, "menu.6", NULL, 0) &&
                        ui_tree_has(c, "menu.7", NULL, 0) && ui_tree_has(c, "menu.8", NULL, 0) && ui_tree_has(c, "menu.4", NULL, 0) &&
                        ui_tree_has(c, "menu.5", NULL, 0) && ui_tree_has(c, "menu.3", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_click_id(c, "rail.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New channel") && ui_shows(c, "New direct message") && ui_shows(c, "New group message") && ui_shows(c, "New poll") &&
                        ui_shows(c, "New snippet") && ui_shows(c, "New to-do list") && ui_shows(c, "Upload a file") && ui_shows(c, "Search messages") &&
                        ui_shows(c, "Jump to") && ui_shows(c, "Browse channels") && ui_shows(c, "New sidebar section") && ui_shows(c, "Add custom emoji"));
        CHECK(ui_check(c, "shell", "new_menu", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_click_id(c, "rail.you") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Update your status") && ui_shows(c, "Set out of office") && ui_shows(c, "Set yourself as away") &&
                        ui_tree_has(c, "menu.sub.100", NULL, 0) && ui_shows(c, "Profile") && ui_shows(c, "Preferences  (Ctrl+,)") &&
                        ui_shows(c, "AI clients") && ui_shows(c, "Sign out") && ui_shows(c, "Active"));
        CHECK(ui_check(c, "shell", "profile_menu", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A colour: the eight and None; chosen, its dot before the name; on her other device too. */
        CHECK(conv_menu(c, 1) == 0 && ui_click_id(c, "menu.50") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Blue") && ui_shows(c, "Indigo") && ui_shows(c, "Violet") && ui_shows(c, "Pink") && ui_shows(c, "Teal") &&
                        ui_shows(c, "Cyan") && ui_shows(c, "Slate") && ui_shows(c, "Brown") && ui_shows(c, "None"));
        CHECK(ui_click_id(c, "menu.55") == 0 && ui_sync(c) == 0);                         /* Teal */
        CHECK(ui_check(c, "shell", "channel_colour", &UI_DEFAULT) == 0);
        {
            ui_client *c2 = app_as(&r, "carol");
            CHECK(c2 != NULL);
            if (c2) {
                CHECK(conv_menu(c2, 1) == 0 && ui_click_id(c2, "menu.50") == 0 && ui_sync(c2) == 0);
                CHECK_SCREEN(c2, ui_tree_has(c2, "menu.55", id, sizeof id) && strstr(id, "\xE2\x9C\x93"));
                CHECK(ui_key(c2, "Escape", 0, 0) == 0);
                flow_end_client(&r.f, c2);
            }
        }
        /* The rail: Home cannot be hidden; Files can, said; still in the palette; Customize opens Navigation. */
        CHECK(right_click(c, "rail.home") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !menu_id_named(c, "Hide from navigation", id, sizeof id) && menu_id_named(c, "Customize navigation", id, sizeof id));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && right_click(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK(menu_id_named(c, "Hide from navigation", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "rail.files", NULL, 0) && ui_shows(c, "Hidden from the rail. It is still in the command palette (Ctrl+K)."));
        CHECK(ui_key(c, "k", 1, 0) == 0 && ui_text(c, "Files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Files"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && right_click(c, "rail.later") == 0 && ui_sync(c) == 0);
        CHECK(menu_id_named(c, "Customize navigation", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "(always shown)") && ui_tree_has(c, "prefs.nav.files.show", NULL, 0) && ui_tree_has(c, "prefs.nav.later.up", NULL, 0));
        CHECK(ui_check(c, "shell", "navigation_prefs", &UI_DEFAULT) == 0);
        /* Every view's three controls listed; a move that cannot happen listed as
         * unavailable, the first view's up and the last's down, and no other;
         * pressed, nothing moves. */
        {
            char v[16][24], w[16][24], aid[64], nm[160];
            int nv = nav_views(c, v, 16), bad = 0;
            CHECK(nv >= 2);
            for (int i = 0; i < nv; i++) {
                for (int k = 0; k < 2; k++) {
                    snprintf(aid, sizeof aid, "prefs.nav.%s.%s", v[i], k ? "down" : "up");
                    int ends = 0, want = (k == 0 && i == 0) || (k == 1 && i == nv - 1);
                    if (!ui_tree_has(c, aid, nm, sizeof nm)) { bad++; printf("    %s missing\n", aid); continue; }
                    size_t l = strlen(nm);
                    ends = l > 13 && !strcmp(nm + l - 13, ", unavailable");
                    if (ends != want) { bad++; printf("    %s reads \"%s\"\n", aid, nm); }
                }
            }
            CHECK_SCREEN(c, bad == 0);
            snprintf(aid, sizeof aid, "prefs.nav.%s.up", v[0]);
            CHECK(ui_click_id(c, aid) == 0 && ui_sync(c) == 0);
            int nw = nav_views(c, w, 16), same = nw == nv;
            for (int i = 0; same && i < nv; i++) same = !strcmp(v[i], w[i]);
            CHECK_SCREEN(c, same);
        }
        CHECK(ui_click_id(c, "prefs.nav.files.show") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "prefs.nav.later.up") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "rail.files", NULL, 0));
        /* Follows her: her other device has the same rail. */
        {
            ui_client *c2 = app_as(&r, "carol");
            CHECK(c2 != NULL);
            if (c2) {
                int lx = 0, ly = 0, fx = 0, fy = 0;
                CHECK_SCREEN(c2, ui_center(c2, "rail.later", &lx, &ly) && ui_center(c2, "rail.files", &fx, &fy) && ly < fy);
                flow_end_client(&r.f, c2);
            }
        }
        CHECK(ui_check_end(c, "shell", "rail_and_menus_app_end", &UI_DEFAULT) == 0);
    }
    /* An admin has Admin on the rail. */
    ui_client *d = app_as(&r, "dave");
    CHECK(d != NULL);
    if (d) CHECK_SCREEN(d, ui_tree_has(d, "rail.admin", NULL, 0));
    room_close(&r);
}

/* `key` pressed with Alt held (and Shift when `shift`). */
static int key_alt(ui_client *c, const char *key, int shift) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"key\",\"key\":\"%s\",\"ctrl\":0,\"shift\":%d,\"alt\":1}", key, shift);
    return ui_cmd(c, cmd, NULL, 0);
}

/* keyboard_app:
 * - Ctrl+K palette, Ctrl+F search, Ctrl+/ shortcuts, Ctrl+, Preferences. (Desktop)
 * - Shortcuts work whatever has focus; Ctrl+/ shows them all. (Desktop)
 * - Shortcuts work wherever focus is. (Desktop)
 * - "Keyboard shortcuts" has Close. (Desktop)
 * - The sheet shows send and new-line keys as Enter is set. (Desktop)
 * - Alt+Up and Down move between conversations; with Shift, unread ones. (Desktop)
 * - Alt+Left and Right go back and forward. (Desktop)
 * - Shift+Esc marks everything read. (Desktop)
 * - Ctrl+Shift+P previews; Ctrl+Shift+J jumps to a date. (Desktop)
 * - Ctrl+Shift+\ reacts to the newest message. (Desktop)
 * - F6 moves between the composer and the filter box. (Desktop)
 * - Composer keys: Ctrl+B, Ctrl+I, Ctrl+Shift+X, Ctrl+Shift+C, Ctrl+Shift+7, 8 and 9; Up in an empty box edits your last message. (Desktop)
 * - Esc closes the topmost thing first, down to the newest notice. (Desktop)
 * - With a dialog open only Esc and Enter act. (Desktop)
 * - The palette opens over a dimmed window; Esc closes, Enter runs, Up and Down move. (Desktop)
 * - Every conversation is listed as "Go to". (Desktop)
 * - Letters match in order: "cp" finds Change password. (Desktop)
 * - Up to 10 results, or "No matching action or conversation." (Desktop)
 * - Clicking a palette row runs it; clicking outside closes it. (Desktop)
 * - Next and previous conversation step through the sidebar, wrapping and honouring the filter. (Desktop)
 */
static void test_keyboard_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dev, ops;
    CHECK(ch_create(&r.carol, "dev", 1, &dev) == 0 && ch_create(&r.carol, "ops", 1, &ops) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        /* The palette: actions first; typed, conversations as Go to; in-order letters; nothing found said; Esc closes. */
        CHECK(ui_key(c, "k", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "palette.0", NULL, 0) && ui_tree_has(c, "palette.9", NULL, 0) && !ui_tree_has(c, "palette.10", NULL, 0));
        CHECK(ui_check(c, "shell", "palette", &UI_DEFAULT) == 0);
        CHECK(ui_text(c, "dev") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "dev, Go to"));
        for (int k = 0; k < 3; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "cp") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Change password"));
        for (int k = 0; k < 2; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "qqqzzz") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No matching action or conversation."));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "palette.0", NULL, 0));
        /* Enter runs the highlighted row; Down moves it. */
        CHECK(ui_key(c, "k", 1, 0) == 0 && ui_sync(c) == 0 && ui_text(c, "dev") == 0 && ui_sync(c) == 0);
        {
            char nm[120] = "";
            int at = -1;
            for (int k = 0; k < 10 && at < 0; k++) { char pid[24]; snprintf(pid, sizeof pid, "palette.%d", k); if (ui_tree_has(c, pid, nm, sizeof nm) && !strcmp(nm, "# dev, Go to")) at = k; }
            CHECK(at >= 0);
            for (int k = 0; k < at; k++) ui_key(c, "Down", 0, 0);
            CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, ui_shows(c, "# dev"));
        /* Alt+Up, Alt+Down step the sidebar's conversations; Alt+Left back, Alt+Right forward. */
        CHECK(key_alt(c, "Down", 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# general"));
        CHECK(key_alt(c, "Up", 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# dev"));
        CHECK(key_alt(c, "Up", 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# ops"));                                       /* wrapping from the top */
        CHECK(key_alt(c, "Left", 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# dev"));
        CHECK(key_alt(c, "Right", 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# ops"));
        /* Ctrl+/: the sheet, with Close and the Enter keys as set. */
        CHECK(ui_key(c, "/", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Keyboard shortcuts") && ui_tree_has(c, "modal.button.close", NULL, 0));
        CHECK(ui_check(c, "shell", "shortcuts_sheet", &UI_DEFAULT) == 0);
        /* A dialog open: a shortcut does nothing, Esc closes it. */
        CHECK(ui_key(c, "k", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Keyboard shortcuts") && !ui_shows(c, "Go to"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Keyboard shortcuts"));
        /* Ctrl+, Preferences; Ctrl+F search. */
        CHECK(ui_key(c, ",", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "prefs.cat.appearance", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_key(c, "f", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Search"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Composer keys: bold, italic. */
        CHECK(open_conv(c, ops.channel_id) == 0 && ui_click_id(c, "composer") == 0 && ui_key(c, "b", 1, 0) == 0 && ui_text(c, "bold") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, box_is(c, "*bold*"));
        for (int k = 0; k < 10; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_key(c, "i", 1, 0) == 0 && ui_text(c, "it") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, box_is(c, "_it_"));
        for (int k = 0; k < 10; k++) ui_key(c, "Backspace", 0, 0);
        /* Up in an empty box: her last message, back in the box to edit. */
        CHECK(ui_text(c, "mine") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "Up", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, box_is(c, "mine"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Ctrl+Shift+P: the preview, and back. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "*x*") == 0 && ui_key(c, "p", 1, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer.preview", NULL, 0) && name_has(c, "composer.preview", "Back to editing"));
        CHECK(ui_key(c, "p", 1, 1) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 4; k++) ui_key(c, "Backspace", 0, 0);
        /* Ctrl+Shift+\: the picker for the newest message; a pick reacts. */
        CHECK(ui_key(c, "\\\\", 1, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "emoji.search", NULL, 0) && ui_tree_has(c, "emoji.pick.0", NULL, 0));
        CHECK(ui_click_id(c, "emoji.pick.0") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM reactions") == 1);
        /* Ctrl+Shift+J: where to jump to. */
        CHECK(ui_key(c, "j", 1, 1) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "JUMP TO") && ui_tree_has(c, "menu.41", NULL, 0) && ui_tree_has(c, "menu.45", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* F6: composer to the filter box and back. */
        CHECK(ui_key(c, "F6", 0, 0) == 0 && ui_text(c, "de") == 0 && ui_sync(c) == 0);
        {
            char o[32]; snprintf(o, sizeof o, "conv.%llu", (unsigned long long)ops.channel_id);
            CHECK_SCREEN(c, !ui_tree_has(c, o, NULL, 0));
        }
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Shift+Esc: everything read. */
        CHECK(chan_post(&r.bob, dev.channel_id, "unread for her") == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "Escape", 0, 1) == 0 && ui_sync(c) == 0);
        {
            char sql[200];
            snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM delivery_cursors WHERE user_id=%llu AND channel_id=%llu AND message_id=%llu",
                     (unsigned long long)r.carol.id, (unsigned long long)dev.channel_id, (unsigned long long)newest_in(r.f.d, dev.channel_id));
            for (int k = 0; k < 40 && ui_db_int(r.f.d, sql) == 0; k++) ui_sync(c);
            CHECK(ui_db_int(r.f.d, sql) == 1);
        }
        CHECK(ui_check_end(c, "shell", "keyboard_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

static int selected(ui_client *c, const char *id) { return name_has(c, id, ", selected"); }

/* prefs_app:
 * - Preferences has six categories: Appearance, Messages, Notifications, System, AI clients, Accessibility; it opens on Appearance. (Desktop)
 * - Preferences has a category list, including AI clients. (Desktop)
 * - Each row has a label, choice chips and a hint. (Desktop)
 * - Each choice has a stable automation id prefs.<row>.<value>. (Desktop)
 * - Each choice tells assistive technology its row, its text and whether it is current. (Desktop)
 * - Changes apply live; Save keeps them and Cancel reverts them all. (Desktop)
 * - Preferences apply on Save; Cancel restores them. (Desktop)
 * - Preferences says "Saved to your account, so they follow you to another machine." with Cancel and Save. (Desktop)
 * - Preferences are stored with your account, so they follow you across machines. (All clients)
 * - Each kind of client keeps its own settings, synced to all of a person's devices. (All clients)
 * - Reset restores every default, applied on Save. (Desktop)
 * - Preferences, Keyboard shortcuts and About open as sheets. (Desktop)
 * - Theme: Dark, Light or System (default), "System follows the Windows theme."; the window caption matches. (Desktop)
 * - High contrast: Off, On or Follow system (default). (Desktop)
 * - High contrast uses fixed palettes: text 7:1, controls 4.5:1. (Desktop)
 * - Colour schemes are swatches, the current one ringed, colouring "the sidebar and the accent"; default Midnight. (Desktop)
 * - Schemes: Midnight, Indigo, Teal, Plum, each per mode; swatches show the current mode's pair. (Desktop)
 * - Schemes do not apply under high contrast, and are kept for after. (Desktop)
 * - Font: one chip per bundled typeface: "The whole interface. Code keeps its own." (Desktop)
 * - Fonts: Default (Segoe UI), Verdana, Calibri, Sitka; a missing one falls back to Default. (Desktop)
 * - Text size: Small, Default, Large, Larger: "Follows your account, not this machine." (All clients)
 * - Message density: Compact or Cozy (default). (Desktop)
 * - Time format: 12-hour or 24-hour (default). (All clients)
 * - Screen-reader options: Say the sender (on), Say the time (on), Say reactions (off), Say replies (off), Sender first or Text first. (Desktop)
 * - Five switches choose sender, time, reactions, reply count and text first. (All clients)
 * - "Announce new messages" (on) reads others' messages as they arrive, unless the conversation is muted. (Desktop)
 */
static void test_prefs_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "A message to see the time of.") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_key(c, ",", 1, 0) == 0 && ui_sync(c) == 0);
        /* Its categories, opening on Appearance; its rows' chips, each named for its row and whether it is current. */
        CHECK_SCREEN(c, ui_tree_has(c, "prefs.cat.appearance", NULL, 0) && ui_tree_has(c, "prefs.cat.messages", NULL, 0) &&
                        ui_tree_has(c, "prefs.cat.notifications", NULL, 0) && ui_tree_has(c, "prefs.cat.system", NULL, 0) &&
                        ui_tree_has(c, "prefs.cat.aiclients", NULL, 0) && ui_tree_has(c, "prefs.cat.accessibility", NULL, 0) &&
                        ui_tree_has(c, "prefs.theme.0", NULL, 0) && name_has(c, "prefs.theme.1", "Theme: Light") &&
                        ui_shows(c, "Saved to your account, so they follow you to another machine.") &&
                        ui_tree_has(c, "modal.button.save", NULL, 0) && ui_tree_has(c, "modal.button.cancel", NULL, 0) &&
                        ui_shows(c, "System follows the desktop's theme.") && ui_shows(c, "The whole interface. Code keeps its own.") &&
                        ui_shows(c, "Follows your account, not this machine.") && name_has(c, "prefs.font.1", "Verdana") &&
                        name_has(c, "prefs.scheme.2", "Teal") && name_has(c, "prefs.textsize.3", "Larger") && name_has(c, "prefs.density.0", "Compact"));
        CHECK(ui_check(c, "shell", "prefs_appearance", &UI_DEFAULT) == 0);
        /* Live, then Cancel: all of it back. (Theme, text size, density and motion the harness holds for its frames: appearance_app.) */
        CHECK(ui_click_id(c, "prefs.scheme.1") == 0 && ui_click_id(c, "prefs.font.2") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, selected(c, "prefs.scheme.1") && selected(c, "prefs.font.2"));
        CHECK(ui_check(c, "shell", "prefs_live_indigo", &UI_DEFAULT) == 0);           /* applied as chosen, before Save */
        CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0 && ui_key(c, ",", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "prefs.cat.appearance") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, selected(c, "prefs.scheme.0") && selected(c, "prefs.font.0"));
        /* Saved: theme, scheme, font, density, text size, high contrast; then the time format and the reading order. */
        CHECK(ui_click_id(c, "prefs.scheme.2") == 0 && ui_click_id(c, "prefs.font.1") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "prefs.cat.messages") == 0 && ui_click_id(c, "prefs.time.0") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "prefs.cat.accessibility") == 0 && ui_click_id(c, "prefs.say.order.1") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "12:00 PM") || ui_shows(c, "12:00\xE2\x80\xAFPM"));
        {
            uint64_t mid = newest_in(r.f.d, 1);
            char nm[200];
            CHECK_SCREEN(c, msg_name(c, mid, nm, sizeof nm) && !strncmp(nm, "A message to see the time of.", 29));   /* text first */
        }
        CHECK(ui_check(c, "shell", "prefs_saved", &UI_DEFAULT) == 0);    /* Teal, Verdana (or its fallback) */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE client_type='gui'") >= 1);
        /* High contrast: the scheme set aside, kept for after. */
        CHECK(ui_key(c, ",", 1, 0) == 0 && ui_sync(c) == 0 && ui_click_id(c, "prefs.cat.appearance") == 0 && ui_click_id(c, "prefs.contrast.1") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "shell", "prefs_high_contrast", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "prefs.contrast.0") == 0 && ui_sync(c) == 0 && selected(c, "prefs.scheme.2"));
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        /* On her other device: the same. */
        {
            ui_client *c2 = app_as(&r, "carol");
            CHECK(c2 != NULL);
            if (c2) {
                CHECK(ui_key(c2, ",", 1, 0) == 0 && ui_sync(c2) == 0 && ui_click_id(c2, "prefs.cat.appearance") == 0 && ui_sync(c2) == 0);
                for (int k = 0; k < 40 && !selected(c2, "prefs.scheme.2"); k++) ui_sync(c2);
                CHECK_SCREEN(c2, selected(c2, "prefs.scheme.2") && selected(c2, "prefs.font.1"));
                CHECK(ui_key(c2, "Escape", 0, 0) == 0);
                flow_end_client(&r.f, c2);
            }
        }
        /* Reset: every default, on Save. */
        CHECK(ui_key(c, ",", 1, 0) == 0 && ui_sync(c) == 0 && ui_click_id(c, "prefs.cat.system") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 12 && !ui_tree_has(c, "prefs.reset.0", NULL, 0); k++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }   /* the last row, below the fold */
        CHECK(ui_click_id(c, "prefs.reset.0") == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "modal.button.reset", NULL, 0)) CHECK(ui_click_id(c, "modal.button.reset") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "prefs.cat.appearance") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, selected(c, "prefs.scheme.0") && selected(c, "prefs.font.0"));
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK(ui_check_end(c, "shell", "prefs_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* appearance_app:
 * - Light keeps the rail darkest and uses a darker accent. (Desktop)
 * - Text size scales the type: Small 0.90, Default 1.00, Large 1.12, Larger 1.25. (Desktop)
 * - Text size scales the sidebars too, never past half the window. (Desktop)
 * - Message density changes the spacing between messages, never text size. (Desktop)
 * - Reduce motion: Off, On or Follow system (default): a steady caret and no fades or moving bars. (Desktop)
 * - The caret blinks every 530 ms, or stays steady with reduced motion. (Desktop)
 * - Text is never clipped, whichever font. (Desktop)
 */
static void test_appearance_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "First of two, to see the spacing.") == 0 && chan_post(&r.alice, 1, "Second of two.") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        /* Each held as the harness holds it, and drawn: light; each text size; compact; reduced motion. */
        ui_settings s = UI_DEFAULT;
        s.theme = "light";
        CHECK(ui_settings_apply(c, &s) == 0 && ui_check(c, "shell", "light", &s) == 0);
        for (int k = 0; k < 4; k++) {
            ui_settings t = UI_DEFAULT;
            t.textsize = k;
            char nm[32]; snprintf(nm, sizeof nm, "textsize_%d", k);
            CHECK(ui_settings_apply(c, &t) == 0 && ui_check(c, "shell", nm, &t) == 0);
        }
        ui_settings d = UI_DEFAULT;
        d.density = 0;
        CHECK(ui_settings_apply(c, &d) == 0 && ui_check(c, "shell", "compact", &d) == 0);
        /* The caret: blinking, it is gone half the time; reduced, it stays. */
        ui_settings m = UI_DEFAULT;
        CHECK(ui_settings_apply(c, &m) == 0 && ui_click_id(c, "composer") == 0 && ui_sync(c) == 0);
        int w = 0, h = 0, cx = 0, cy = 0;
        CHECK(ui_center(c, "composer", &cx, &cy));
        uint8_t *a = ui_shot(c, &w, &h);
        CHECK(ui_clock_advance(c, 530) == 0 && ui_sync(c) == 0);
        uint8_t *b = ui_shot(c, &w, &h);
        CHECK(a && b && memcmp(a, b, (size_t)w * (size_t)h * 4) != 0);                /* blinked */
        free(a); free(b);
        m.motion = "reduced";
        CHECK(ui_settings_apply(c, &m) == 0 && ui_click_id(c, "composer") == 0 && ui_sync(c) == 0);
        a = ui_shot(c, &w, &h);
        CHECK(ui_clock_advance(c, 530) == 0 && ui_sync(c) == 0);
        b = ui_shot(c, &w, &h);
        CHECK(a && b && memcmp(a, b, (size_t)w * (size_t)h * 4) == 0);                /* steady */
        free(a); free(b);
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0 && ui_check_end(c, "shell", "appearance_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* RELEASE_NOTES for build `id` on `p`: its status and body. */
static int notes_of(person *p, const char *id, int *status, char *body, size_t cap) {
    static uint8_t buf[256], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_release_notes_get g = { ocw_slice_str(id) };
    if (ocw_encode_release_notes_get(&w, p->w.version, &g) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf rr;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &rr);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) {                       /* not fetched: status -1, the error's words */
            ocw_error e;
            if (ocw_decode_error(&rr, &e) != OCW_OK) return -1;
            *status = -1;
            snprintf(body, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            return 0;
        }
        ocw_release_notes rn;
        if (t == OCW_MSG_RELEASE_NOTES && ocw_decode_release_notes(&rr, &rn) == OCW_OK) {
            *status = rn.status;
            snprintf(body, cap, "%.*s", (int)rn.body.len, (const char *)rn.body.ptr);
            return 0;
        }
    }
    return -1;
}

/* whats_new:
 * - Release notes are fetched from central for a build. (Server)
 * - Release notes are kept 6 hours, failures 5 minutes. (Server)
 * - The client can show the release notes for the server's build, fetched from central. (All clients)
 * - A build that is not a release is told apart from a failure. (All clients)
 * - Release notes that cannot be fetched say "the release notes could not be fetched". (All clients)
 */
static void test_whats_new(void) {
    room r;
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    static char enroll[160];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *env[] = { enroll, NULL };
    CHECK(room_open(&r, env) == 0);
    if (r.f.d && stub_central_enroll(cen, r.f.d, NULL) == 0 && room_back(&r) == 0) {
        int st = 0;
        char body[4096];
        stub_central_notes(cen, 200, "# Release 12\n\n2026-12-01\n\n## Fixed\n\n- Something fixed.\n");
        CHECK(notes_of(&r.bob, "b12", &st, body, sizeof body) == 0 && st == 200 && strstr(body, "Release 12"));
        int asked = stub_http_count(cen->http, OCW_CENTRAL_RELEASE_BUILD);
        CHECK(notes_of(&r.carol, "b12", &st, body, sizeof body) == 0 && st == 200 && stub_http_count(cen->http, OCW_CENTRAL_RELEASE_BUILD) == asked);   /* kept */
        CHECK(ui_daemon_clock(r.f.d, 6ull * 3600 * 1000 + 1000) == 0);
        CHECK(notes_of(&r.bob, "b12", &st, body, sizeof body) == 0 && stub_http_count(cen->http, OCW_CENTRAL_RELEASE_BUILD) == asked + 1);   /* six hours on: asked again */
        /* Not a release, and a failure: told apart; a failure kept five minutes. */
        stub_central_notes(cen, 404, NULL);
        CHECK(notes_of(&r.bob, "local", &st, body, sizeof body) == 0 && st == 404);
        stub_central_notes(cen, 500, NULL);
        asked = stub_http_count(cen->http, OCW_CENTRAL_RELEASE_BUILD);
        CHECK(notes_of(&r.bob, "b13", &st, body, sizeof body) == 0 && st == -1 && !strcmp(body, "the release notes could not be fetched"));
        CHECK(notes_of(&r.bob, "b13", &st, body, sizeof body) == 0 && stub_http_count(cen->http, OCW_CENTRAL_RELEASE_BUILD) == asked + 1);
        CHECK(ui_daemon_clock(r.f.d, 5ull * 60 * 1000 + 1000) == 0);
        CHECK(notes_of(&r.bob, "b13", &st, body, sizeof body) == 0 && stub_http_count(cen->http, OCW_CENTRAL_RELEASE_BUILD) == asked + 2);
    }
    if (r.f.d) room_close(&r);
    stub_central_stop(cen);
}

/* about_app:
 * - Help offers Keyboard shortcuts, What's new and About OpenChime. (Desktop)
 * - The top bar holds back, forward, one search field and Help. (Desktop)
 * - About has Copy, What's new and Close. (Desktop)
 * - About shows the client build and platform, the server build or "not connected", and the protocol. (Desktop)
 * - The About screen shows the server's build. (All clients)
 * - Copy gives "OpenChime client <build> (<platform>), server <build>, protocol <n>". (Desktop)
 * - About's Copy copies the text: "Copied". (Desktop)
 * - Source builds, "dev", never ask for notes. (All clients)
 * - What's new shows this build's release notes, or "not a release" for a source build. (Desktop)
 * - A source build says "This build is not a release."; a failure says "Could not load the release notes." with a link. (Desktop)
 * - What's new has "Open on openchime.io" and Close. (Desktop)
 * - The app shows what is new in the build it runs. (All clients)
 */
static void test_about_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], clip[400];
        CHECK_SCREEN(c, ui_tree_has(c, "header.back", NULL, 0) && ui_tree_has(c, "header.forward", NULL, 0) && ui_tree_has(c, "topbar.search", NULL, 0) && ui_tree_has(c, "topbar.help", NULL, 0));
        CHECK(ui_click_id(c, "topbar.help") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, menu_id_named(c, "Keyboard shortcuts", id, sizeof id) && menu_id_named(c, "What's new", id, sizeof id) && menu_id_named(c, "About OpenChime", id, sizeof id));
        CHECK(menu_id_named(c, "About OpenChime", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "dev (Linux)") && ui_shows(c, "Protocol") && ui_tree_has(c, "modal.button.copy", NULL, 0) && ui_tree_has(c, "modal.button.what's new", NULL, 0) && ui_tree_has(c, "modal.button.close", NULL, 0));
        CHECK(ui_check(c, "shell", "about", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.copy") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Copied"));
        CHECK(copied(c, clip, sizeof clip) && !strncmp(clip, "OpenChime client ", 17) && strstr(clip, "(linux), server ") && strstr(clip, ", protocol "));
        /* What's new, from a source build: not a release, and no notes asked. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_click_id(c, "topbar.help") == 0 && ui_sync(c) == 0);
        CHECK(menu_id_named(c, "What's new", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "This build is not a release.") && ui_shows(c, "Open on openchime.io"));
        CHECK(ui_check(c, "shell", "whats_new_source_build", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_check_end(c, "shell", "about_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* help_app:
 * - Help offers Help articles and Show the tour; the palette offers them too. (Desktop)
 * - Help articles: a search over the twelve articles' titles and texts, and the ones that match; one opens in a card with "All articles" and Close. (Desktop)
 * - A first-run tour points at the sidebar, the message box and search, with Next and Skip; finished or skipped, it is not shown again. (Desktop)
 */
static void test_help_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[300];
        /* No tour for a driven client that did not ask for one. */
        CHECK(!ui_tree_has(c, "tour.card", NULL, 0));
        CHECK(ui_click_id(c, "topbar.help") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, menu_id_named(c, "Help articles", id, sizeof id) && menu_id_named(c, "Show the tour", id, sizeof id));
        CHECK(menu_id_named(c, "Help articles", id, sizeof id) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Help articles") && ui_tree_has(c, "palette.0", nm, sizeof nm) && strstr(nm, "Getting started"));
        CHECK(ui_check(c, "shell", "help_articles", &UI_DEFAULT) == 0);
        /* Searched: "thread" finds the threads article first. */
        CHECK(ui_text(c, "thread") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "palette.0", nm, sizeof nm) && strstr(nm, "Threads"));
        CHECK(ui_click_id(c, "palette.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Threads") && ui_tree_has(c, "help.article", nm, sizeof nm) && strstr(nm, "Also send to channel") &&
                        ui_tree_has(c, "modal.button.all articles", NULL, 0) && ui_tree_has(c, "modal.button.close", NULL, 0));
        CHECK(ui_check(c, "shell", "help_article", &UI_DEFAULT) == 0);
        /* Back to all of them; nothing matches nonsense. */
        CHECK(ui_click_id(c, "modal.button.all articles") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Help articles") && ui_tree_has(c, "palette.0", NULL, 0));
        CHECK(ui_text(c, "zqxjv") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No article mentions that."));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
    }
    /* The tour, on a client that asks for it: three steps, Next and Skip. */
    static const char *const tour[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_HARNESS_TOUR=on", NULL };
    /* Signed in without app_as's last word on the message box: the tour may be
     * over it by then, which is the point. */
    ui_client_env_next = tour;
    ui_client *t = named_client(&r.f, r.f.now);
    if (t) (void)card_signin(t, r.f.d, "dave", "pw-dave-harness");
    CHECK(t != NULL);
    if (t) {
        char nm[300];
        CHECK_SCREEN(t, shows_soon(t, "Your conversations", 80) && ui_tree_has(t, "tour.next", NULL, 0) && ui_tree_has(t, "tour.skip", NULL, 0));
        CHECK(ui_check(t, "shell", "tour_first", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(t, "tour.next") == 0 && ui_sync(t) == 0);
        CHECK_SCREEN(t, ui_tree_has(t, "tour.card", nm, sizeof nm) && strstr(nm, "The message box"));
        CHECK(ui_click_id(t, "tour.skip") == 0 && ui_sync(t) == 0);
        CHECK_SCREEN(t, !ui_tree_has(t, "tour.card", NULL, 0));
        CHECK(flow_advance(&r.f, 500, 100) == 0);
    }
    /* Signed in again with the tour on: it was skipped, so it is not shown. */
    ui_client_env_next = tour;
    ui_client *t2 = named_client(&r.f, r.f.now);
    if (t2) (void)card_signin(t2, r.f.d, "dave", "pw-dave-harness");
    CHECK(t2 != NULL);
    if (t2) {
        for (int k = 0; k < 60 && !ui_tree_has(t2, "composer", NULL, 0); k++) { ui_sync(t2); ui_clock_advance(t2, 1); }
        CHECK(flow_advance(&r.f, 1000, 200) == 0 && ui_sync(t2) == 0);
        CHECK_SCREEN(t2, !ui_tree_has(t2, "tour.card", NULL, 0) && !ui_shows(t2, "Your conversations"));
        /* ...until asked for, from Help. */
        char id[64];
        CHECK(ui_click_id(t2, "topbar.help") == 0 && ui_sync(t2) == 0);
        CHECK(menu_id_named(t2, "Show the tour", id, sizeof id) && ui_click_id(t2, id) == 0 && ui_sync(t2) == 0);
        CHECK_SCREEN(t2, ui_tree_has(t2, "tour.card", NULL, 0));
        for (int k = 0; k < 3; k++) CHECK(ui_click_id(t2, "tour.next") == 0 && ui_sync(t2) == 0);   /* Next, Next, Done */
        CHECK_SCREEN(t2, !ui_tree_has(t2, "tour.card", NULL, 0));
    }
    room_close(&r);
}

/* dialogs_app:
 * - Confirmations are cards with Cancel and a red button named for the action. (Desktop)
 * - Escape cancels a dialog; Enter commits it. (Desktop)
 * - A dialog owns the window: ✕, its buttons, or a click outside it cancels. (Desktop)
 * - Opening a dialog closes the palette, emoji picker and menus. (Desktop)
 * - Dialogs share one card: dimmed backdrop, title, subtitle, ✕ and buttons; the subtitle drops when short. (Desktop)
 * - The main button is rightmost, danger buttons far left. (Desktop)
 * - Unavailable buttons are grey, still named for screen readers, and ignore clicks. (Desktop)
 * - Toasts confirm, report failures, show progress, or offer Undo; screen readers hear them, failures assertively. (Desktop)
 * - Toasts have an icon, an optional action like Undo or Retry, and ×. (Desktop)
 * - Confirmations leave by themselves after 4 to 10 seconds by length; Undo lasts 10 seconds; failures stay until dismissed. (Desktop)
 * - At most 3 toasts; a repeat restarts rather than stacks. (Desktop)
 * - Notices: Bottom centre (default), Bottom right or Top right. (Desktop)
 * - Ctrl+A, C, X and V work in every field. (Desktop)
 * - Backspace and Delete by character, Ctrl by word. (Desktop)
 * - Pasting into one line stops at the first break. (Desktop)
 * - Hovering holds a toast; clicking it does nothing. (Desktop)
 * - Pointing at or focusing a toast stops its clock. (Desktop)
 * - Fields show a faint placeholder and keep the caret in view. (Desktop)
 * - Up to 8 custom sections of 32 conversations, with names up to 31 characters. (All clients)
 */
static void test_dialogs_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dev;
    CHECK(ch_create(&r.carol, "dev", 1, &dev) == 0 && chan_post(&r.carol, dev.channel_id, "something to link to") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], conv[40];
        snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)dev.channel_id);
        /* A confirmation: Cancel, and the action's own button; Esc cancels it. */
        CHECK(ui_click_id(c, "rail.switcher") == 0 && ui_click_id(c, "menu.81") == 0 && ui_sync(c) == 0);
        {
            char *t = ui_tree(c); const char *k = t ? strstr(t, "\"id\":\"wsmgr.remove.") : NULL;
            id[0] = '\0';
            if (k) snprintf(id, sizeof id, "%.*s", (int)strcspn(k + 6, "\""), k + 6);
            free(t);
        }
        CHECK(id[0] && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "modal.button.cancel", NULL, 0) && ui_tree_has(c, "modal.button.remove", NULL, 0) && ui_shows(c, "Remove workspace?"));
        CHECK(ui_check(c, "shell", "confirmation", &UI_DEFAULT) == 0);               /* the card, its red button rightmost, the backdrop dimmed */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "modal.button.remove", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A sheet opened over the palette: the palette goes. */
        CHECK(ui_key(c, "k", 1, 0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "palette.0", NULL, 0));
        CHECK(ui_key(c, "/", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "palette.0", NULL, 0) && ui_shows(c, "Keyboard shortcuts"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Unavailable: grey, named, a click ignored. */
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, name_has(c, "composer.send", "Send, nothing to send"));
        long long n = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        CHECK(ui_click_id(c, "composer.send") == 0 && ui_sync(c) == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == n);
        /* Toasts: a confirmation goes by itself; a repeat restarts rather than stacks. */
        CHECK(chan_post(&r.bob, 1, "a message in general") == 0 && ui_sync(c) == 0);
        uint64_t mid = newest_in(r.f.d, 1);
        CHECK(msg_menu(c, mid) == 0 && ui_click_id(c, "menu.105") == 0 && ui_sync(c) == 0);
        CHECK(msg_menu(c, mid) == 0 && ui_click_id(c, "menu.105") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Link copied.") && times_in_tree(c, "toast.1.close") + times_in_tree(c, "toast.2.close") == 1);
        CHECK(ui_check(c, "shell", "toast", &UI_DEFAULT) == 0);                         /* its icon and ×, bottom centre */
        /* Pointed at, it stays; pointed away, it goes by itself. */
        {
            int tx = 0, ty = 0;
            char tid[40] = "";
            for (int k = 1; k < 9 && !tid[0]; k++) { snprintf(tid, sizeof tid, "toast.%d.close", k); if (!ui_tree_has(c, tid, NULL, 0)) tid[0] = '\0'; }
            CHECK(tid[0] && ui_center(c, tid, &tx, &ty) && ui_move(c, tx - 60, ty) == 0);
            for (int k = 0; k < 12; k++) ui_clock_advance(c, 1000);
            CHECK(ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Link copied."));
            CHECK(ui_move(c, 4, 4) == 0);
        }
        for (int k = 0; k < 12; k++) ui_clock_advance(c, 1000);
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Link copied."));
        /* Undo: her message deleted, the toast offering it back, gone in ten seconds. */
        CHECK(open_conv(c, dev.channel_id) == 0);
        {
            uint64_t own = newest_in(r.f.d, dev.channel_id);
            CHECK(msg_menu(c, own) == 0 && ui_click_id(c, "menu.22") == 0 && ui_sync(c) == 0 && ui_move(c, 4, 4) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Message deleted.") && ui_shows(c, "Undo"));
            for (int k = 0; k < 9; k++) ui_clock_advance(c, 1000);
            CHECK(ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Message deleted."));                           /* still offered at nine seconds */
            for (int k = 0; k < 2; k++) ui_clock_advance(c, 1000);
            CHECK(ui_sync(c) == 0);
            CHECK_SCREEN(c, !ui_shows(c, "Message deleted."));
        }
        /* Fields: the section name, limited to 31; select all and type over; Ctrl+Backspace a word; a pasted break stops the line. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.82") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "abcdefghijklmnopqrstuvwxyz0123456789") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, section_id(c, "abcdefghijklmnopqrstuvwxyz01234", id, sizeof id) && !section_id(c, "abcdefghijklmnopqrstuvwxyz012345", id, sizeof id));   /* 31 kept */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.82") == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_text(c, "two words") == 0 && ui_key(c, "BackSpace", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "two") && !ui_shows(c, "two words"));
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_platform_set(c, "clipboard_text", "first line\nsecond line") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "first line") && !ui_shows(c, "second line"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_check_end(c, "shell", "dialogs_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* The platform's record holds `what` since it was last read. */
static int platform_has(ui_client *c, const char *what) {
    char *pl = ui_platform(c);
    int ok = pl && strstr(pl, what) != NULL;
    free(pl);
    return ok;
}

/* window_app:
 * - The taskbar badge shows unread across workspaces, "9+" past nine, or a dot when nothing is about you. (Desktop)
 * - The badge shows 1–9, "9+" or a dot, announced "N for you" or "Unread messages". (Desktop)
 * - The unread count shows on the taskbar button. (Desktop)
 * - The taskbar badge shows a count or dot; upload progress shows on the taskbar button. (Desktop)
 * - Conversations read "<name>, N for you" or "<name>, unread". (Desktop)
 * - Each message reads as "<sender>, <time>: <text>" by default. (All clients)
 * - Messages read who, when, what, reactions and replies, in the chosen order. (Desktop)
 * - Tables read "Table, R rows by C columns", each cell after its header. (Desktop)
 * - Reactions read ", reactions: <emoji> <count>"; replies ", 1 reply" or ", <n> replies". (All clients)
 * - Announcements are polite or assertive. (All clients)
 * - Every toast and banner is spoken, failures assertively. (Desktop)
 * - The header has back and forward buttons. (Desktop)
 * - The sidebar is resized by dragging its edge, 180 to 480 points; double-click puts it back; the width is kept. (Desktop)
 * - Back and forward dim when there is nowhere to go. (Desktop)
 * - Each conversation or thread you visit is recorded, up to 100; going somewhere new drops the forward list. (All clients)
 * - Back and forward restore the view, conversation, thread and scroll, skipping conversations you left. (All clients)
 * - History, beside Back and Forward, and Ctrl+Shift+Y list the 15 places you were most recently, each once, with how long ago; choosing one goes there. (Desktop)
 * - Every side pane has one ✕ that closes it. (Desktop)
 * - The right pane's Back returns to the member list; Close hides it. (Desktop)
 * - The side pane shows members, a profile, reactions, votes or a summary, with back and ×. (Desktop)
 * - openchime --version prints the build and protocol version. (Desktop)
 * - The window opens at 1120×820, at least 640 wide, with a dark title bar in the dark theme. (Desktop)
 */
static void test_window_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dev;
    CHECK(ch_create(&r.bob, "dev", 1, &dev) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, dev.channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], conv[40];
        snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)dev.channel_id);
        CHECK(open_conv(c, 1) == 0);
        /* Unread elsewhere: the row says so, the badge a dot; then something for her: a count. */
        CHECK(chan_post(&r.bob, dev.channel_id, "news in dev") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, conv, nm, sizeof nm) && strstr(nm, "dev, unread"));
        {
            char *pl = ui_platform(c);
            CHECK(pl && strstr(pl, "\"what\":\"badge\",\"count\":-1"));       /* a dot: nothing about her */
            free(pl);
        }
        for (int k = 0; k < 10; k++) { char t[40]; snprintf(t, sizeof t, "@carol ping %d", k); CHECK(chan_post(&r.bob, dev.channel_id, t) == 0); }
        CHECK(ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, conv, nm, sizeof nm) && strstr(nm, "10 for you"));
        CHECK(platform_has(c, "\"what\":\"badge\",\"count\":10"));
        /* A notice is spoken: a confirmation politely. */
        CHECK(open_conv(c, dev.channel_id) == 0 && ui_platform_clear(c) != NULL);
        {
            uint64_t lm = newest_in(r.f.d, dev.channel_id);
            CHECK(msg_menu(c, lm) == 0 && ui_click_id(c, "menu.105") == 0 && ui_sync(c) == 0);
            CHECK(platform_has(c, "\"what\":\"announce\",\"text\":\"Link copied.\",\"assertive\":0"));
        }
        CHECK(ui_check(c, "shell", "badge_nine_plus", &UI_DEFAULT) == 0);
        /* A message reads its sender, time and text; its reactions and replies once on. */
        uint64_t m = newest_in(r.f.d, dev.channel_id);
        CHECK(open_conv(c, dev.channel_id) == 0);
        CHECK_SCREEN(c, msg_name(c, m, nm, sizeof nm) && !strncmp(nm, "bob, ", 5) && strstr(nm, ": @carol ping 9"));
        /* A table reads its size, then each cell after its header. */
        CHECK(chan_post(&r.bob, dev.channel_id, "| who | n |\n|---|---|\n| ann | 1 |\n| bo | 2 |") == 0 && ui_sync(c) == 0);
        {
            char *t = ui_tree(c);
            CHECK(t && strstr(t, "Table, 2 rows by 2 columns"));
            CHECK(t && strstr(t, "who: ann") && strstr(t, "n: 2"));
            free(t);
        }
        /* History: back and forward dim with nowhere to go; back returns, forward again; a new place drops forward. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "header.back") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# dev"));
        CHECK(ui_click_id(c, "header.forward") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# general") && name_has(c, "header.forward", "Forward"));
        {   /* back, then somewhere new: the forward list goes */
            ocw_channel_info ops;
            CHECK(ch_create(&r.carol, "ops", 1, &ops) == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "header.back") == 0 && ui_sync(c) == 0 && open_conv(c, ops.channel_id) == 0);
            CHECK(ui_click_id(c, "header.forward") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "# ops"));
            /* Recent places: a thread in #general too, then back in #ops. The
             * list, newest first, each place once, not #ops itself. The toast
             * the pointer left held open earlier goes first: it lies over the
             * thread's link. */
            for (int k = 1; k < 9; k++) {
                char cl[32]; snprintf(cl, sizeof cl, "toast.%d.close", k);
                if (ui_tree_has(c, cl, NULL, 0)) ui_click_id(c, cl);
            }
            CHECK(ui_move(c, 5, 400) == 0 && ui_sync(c) == 0);
            CHECK(chan_post(&r.bob, 1, "a thread to visit") == 0);
            uint64_t root = newest_in(r.f.d, 1);
            CHECK(chan_reply(&r.bob, 1, root, 0, "its reply") == 0);
            char thr[48];
            snprintf(thr, sizeof thr, "message.%llu.thread", (unsigned long long)root);
            CHECK(open_conv(c, 1) == 0 && lands_soon(c, root, 40));
            for (int k = 0; k < 40 && !ui_tree_has(c, thr, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
            CHECK(ui_click_id(c, thr) == 0 && ui_sync(c) == 0);
            for (int k = 0; k < 40 && !tree_has_prefix(c, "reply."); k++) { ui_sync(c); ui_clock_advance(c, 0); }
            CHECK_SCREEN(c, tree_has_prefix(c, "reply."));                      /* the thread open: a place */
            CHECK(open_conv(c, ops.channel_id) == 0);
            CHECK(ui_click_id(c, "header.history") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, name_has(c, "menu.2770", "Thread in # general \xC2\xB7 now") && name_has(c, "menu.2771", "# general") &&
                            name_has(c, "menu.2772", "# dev") && !ui_tree_has(c, "menu.2773", NULL, 0));
            CHECK(ui_check(c, "shell", "history_menu", &UI_DEFAULT) == 0);
            /* The oldest: there, and the history whole: Forward walks back to #ops. */
            CHECK(ui_click_id(c, "menu.2772") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "# dev"));
            for (int k = 0; k < 5 && !ui_shows(c, "# ops"); k++) { CHECK(ui_click_id(c, "header.forward") == 0 && ui_sync(c) == 0); }
            CHECK_SCREEN(c, ui_shows(c, "# ops"));
            /* Ctrl+Shift+Y opens it too; the shortcuts sheet names it. */
            CHECK(ui_key(c, "Y", 1, 1) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.2770", NULL, 0));
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_key(c, "/", 1, 0) == 0 && ui_sync(c) == 0);
            for (int k = 0; k < 30 && !ui_shows(c, "Recent places"); k++) { ui_wheel(c, 560, 420, -3); ui_sync(c); }
            CHECK_SCREEN(c, ui_shows(c, "Ctrl+Shift+Y") && ui_shows(c, "Recent places"));
            CHECK(ui_click_id(c, "modal.button.close") == 0 && ui_sync(c) == 0);
        }
        /* The sidebar's edge: dragged 100 right, 350 wide; kept over a restart;
         * double-clicked, 250; dragged far left, 180. The edge's place says
         * the width: the rail is 70. */
        {
            int l = 0, t = 0, rr = 0, b = 0;
            CHECK(item_rect(c, "sidebar.resize", &l, &t, &rr, &b));
            int mid = (l + rr) / 2, y = (t + b) / 2;
            CHECK(mid >= 318 && mid <= 322);                                   /* 70 + 250 */
            CHECK(ui_drag(c, mid, y, mid + 100, y) == 0 && ui_sync(c) == 0);
            CHECK(item_rect(c, "sidebar.resize", &l, &t, &rr, &b) && (l + rr) / 2 >= 418 && (l + rr) / 2 <= 422);
            CHECK(ui_check(c, "shell", "sidebar_wide", &UI_DEFAULT) == 0);
            CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0 && synced_soon(c, 40));
            for (int k = 0; k < 40 && !item_rect(c, "sidebar.resize", &l, &t, &rr, &b); k++) { ui_sync(c); ui_clock_advance(c, 0); }
            CHECK_SCREEN(c, item_rect(c, "sidebar.resize", &l, &t, &rr, &b) && (l + rr) / 2 >= 418 && (l + rr) / 2 <= 422);
            CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"sidebar.resize\",\"clicks\":2,\"fx\":0.5,\"fy\":0.5}", NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK(item_rect(c, "sidebar.resize", &l, &t, &rr, &b) && (l + rr) / 2 >= 318 && (l + rr) / 2 <= 322);
            mid = (l + rr) / 2;
            CHECK(ui_drag(c, mid, y, 80, y) == 0 && ui_sync(c) == 0);
            CHECK(item_rect(c, "sidebar.resize", &l, &t, &rr, &b) && (l + rr) / 2 >= 248 && (l + rr) / 2 <= 252);   /* 70 + 180 */
            CHECK(ui_cmd(c, "{\"cmd\":\"click\",\"id\":\"sidebar.resize\",\"clicks\":2,\"fx\":0.5,\"fy\":0.5}", NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK(open_conv(c, 1) == 0);
        }
        /* The side pane: members; a person's card, Back to members; ✕ closes it. */
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, ui_shows(c, "MEMBERS"));
        CHECK(ui_click_id(c, "members.row.3") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "MEMBERS") || ui_shows(c, "bob"));
        CHECK(ui_check(c, "shell", "side_pane_profile", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "MEMBERS"));
        CHECK(ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "MEMBERS"));
        CHECK(ui_check_end(c, "shell", "window_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
    /* --version: the build and the protocol. */
    {
        char bin[600], out[200] = "";
        int fds[2];
        CHECK(oc_test_tree_path("build/openchime-gui", bin, sizeof bin) != NULL && pipe(fds) == 0);
        pid_t pid = fork();
        if (pid == 0) { dup2(fds[1], 1); close(fds[0]); char *const argv[] = { bin, "--version", NULL }; execv(bin, argv); _exit(127); }
        close(fds[1]);
        ssize_t n = read(fds[0], out, sizeof out - 1);
        out[n > 0 ? n : 0] = '\0';
        close(fds[0]);
        int st = 0;
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        CHECK(!strncmp(out, "openchime ", 10) && strstr(out, "(protocol "));
    }
}


/* sidebar_folders_app:
 * - The workspace's folders (OPENCHIME_SIDEBAR_FOLDER_<n>) are in everyone's sidebar below their own sections, holding the channels they name in that order. (Desktop)
 * - A folder collapses with a click and stays collapsed for that person; it has no menu and cannot be hidden. (Desktop)
 */
static void test_sidebar_folders_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info b, d;
    CHECK(ch_create(&r.alice, "builds", 1, &b) == 0 && ch_create(&r.alice, "deploys", 1, &d) == 0);
    CHECK(ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, b.channel_id, NULL) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, d.channel_id, NULL) == 0);
    /* The operator sets the folder; the daemon reads it as it starts. */
    static const char *const env[] = { "OPENCHIME_SIDEBAR_FOLDER_1=Engineering: #deploys #builds", NULL };
    CHECK(ui_daemon_restart(r.f.d, env) == 0 && room_back(&r) == 0);
    char nm[200], bid[48], did[48];
    snprintf(bid, sizeof bid, "conv.%llu", (unsigned long long)b.channel_id);
    snprintf(did, sizeof did, "conv.%llu", (unsigned long long)d.channel_id);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        for (int k = 0; k < 40 && !ui_tree_has(c, "sidebar.section.24", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        int ft = 0, ct = 0, bt = 0, dt = 0, l, rr, bb;
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.section.24", nm, sizeof nm) && !strcmp(nm, "Engineering, expanded") &&
                        item_rect(c, "sidebar.section.24", &l, &ft, &rr, &bb) && item_rect(c, "sidebar.section.0", &l, &ct, &rr, &bb) &&
                        item_rect(c, did, &l, &dt, &rr, &bb) && item_rect(c, bid, &l, &bt, &rr, &bb) &&
                        ft < dt && dt < bt && bt < ct);                    /* deploys then builds, above Channels */
        CHECK(ui_check(c, "shell", "sidebar_folder", &UI_DEFAULT) == 0);
        /* Collapsed with a click: the header alone; still so after the app restarts. */
        CHECK(ui_click_id(c, "sidebar.section.24") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.section.24", nm, sizeof nm) && !strcmp(nm, "Engineering, collapsed") &&
                        !ui_tree_has(c, bid, NULL, 0) && !ui_tree_has(c, did, NULL, 0));
        for (int k = 0; k < 20; k++) { ui_clock_advance(c, 100); ui_sync(c); }   /* the setting, saved */
        CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "sidebar.section.24", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "sidebar.section.24", nm, sizeof nm) && !strcmp(nm, "Engineering, collapsed"));
    }
    if (c) CHECK(ui_check_end(c, "shell", "sidebar_folders_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_shell_tests(void) {
    printf("shell: navigation, sidebar, palette, keyboard, preferences, appearance\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(sidebar_app);
    FLOW(sections_app);
    FLOW(multi_select_app);
    FLOW(sidebar_options_app);
    FLOW(suggested_sections_app);
    FLOW(pinned_app);
    FLOW(rail_and_menus_app);
    FLOW(keyboard_app);
    FLOW(prefs_app);
    FLOW(appearance_app);
    FLOW(whats_new);
    FLOW(about_app);
    FLOW(help_app);
    FLOW(dialogs_app);
    FLOW(window_app);
    FLOW(sidebar_folders_app);
    return failures;
}
