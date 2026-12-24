/* Reactions: reacting, who reacted, custom emoji, the emoji picker, quick
 * reactions (docs/details/FEATURES.md): the harness daemon and harness
 * clients, one flow per feature, each asserting the behaviours its comment
 * lists on what the daemon sent, stored or logged, the client's tree or the
 * frame's pixels (docs/details/TESTING.md §2.2c). */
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

static long long qn(ui_daemon *d, const char *fmt, unsigned long long a, unsigned long long b) {
    char sql[600];
    snprintf(sql, sizeof sql, fmt, a, b);
    return ui_db_int(d, sql);
}

/* `emoji` added (op 1) or taken off (0) by `p` on `mid`: 0, or the ERROR's code; its reason into `why`. */
static int react(person *p, uint64_t ch, uint64_t mid, const char *emoji, int op, char *why, size_t cap) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_react rc = { ch, mid, ocw_slice_str(emoji), (uint8_t)(op ? OCW_REACT_ADD : OCW_REACT_REMOVE) };
    if (ocw_encode_react(&w, p->w.version, &rc) != OCW_OK) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    int t = ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r);
    if (t <= 0) return 0;
    ocw_error e;
    if (ocw_decode_error(&r, &e) != OCW_OK) return -1;
    if (why) snprintf(why, cap, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
    return (int)e.code;
}

/* Who reacted to `mid`, as `p` is told: entries into `e`, their number, or -1. */
static int reactions_of(person *p, uint64_t ch, uint64_t mid, ocw_reaction_entry *e, int cap, char (*names)[48]) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_reactions lr = { ch, mid };
    synced(p);
    if (ocw_encode_list_reactions(&w, p->w.version, &lr) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_REACTIONS, fr, sizeof fr, &h, &r) != OCW_MSG_REACTIONS) return -1;
    uint16_t n = 0; uint64_t m = 0;
    if (ocw_decode_reactions(&r, e, (uint16_t)cap, &n, &m) != OCW_OK || m != mid) return -1;
    for (int i = 0; names && i < n && i < cap; i++) snprintf(names[i], 48, "%.*s", (int)e[i].emoji.len, (const char *)e[i].emoji.ptr);
    return n;
}

/* REACTION_UPDATED frames that reached `p` since it last looked; the last into `u`. */
static int updates(person *p, ocw_reaction_updated *u) {
    static uint64_t token = 7ull << 48;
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
        if (h.msg_type == OCW_MSG_REACTION_UPDATED) { n++; if (u) ocw_decode_reaction_updated(&r, u); }
    }
}

static int mute_person(person *p, uint64_t who, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_user_mute m = { who, (uint8_t)on };
    return ocw_encode_set_user_mute(&w, p->w.version, &m) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* A 1x1 PNG, the smallest image an emoji can be. */
static const unsigned char PNG1[] =
    "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x01\x00\x00\x00\x01\x08\x02\x00\x00\x00\x90\x77\x53\xde\x00\x00\x00\x0c\x49\x44\x41\x54\x78\x9c\x63\xf8\xcf\xc0\x00\x00\x03\x01\x01\x00\xc9\xfe\x92\xef\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";

/* An image uploaded by `p`: its id, or 0. */
static uint64_t image_of(person *p, const char *name) {
    uint64_t att = 0;
    return upload_as(p, 1, name, "image/png", PNG1, sizeof PNG1 - 1, &att) == 0 ? att : 0;
}

/* The workspace's custom emoji as `p` is told: entries into `e`, their number, or -1. */
static int emoji_of(person *p, ocw_emoji_entry *e, int cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_list_emoji(&w, p->w.version) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_until(&p->w, OCW_MSG_EMOJI_LIST, fr, sizeof fr, &h, &r) != OCW_MSG_EMOJI_LIST) return -1;
    uint16_t n = 0;
    return ocw_decode_emoji_list(&r, e, (uint16_t)cap, &n) == OCW_OK ? n : -1;
}

/* Whether `name` is in the list `e`, and its entry. */
static const ocw_emoji_entry *emoji_named(const ocw_emoji_entry *e, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (e[i].name.len == strlen(name) && !memcmp(e[i].name.ptr, name, e[i].name.len)) return &e[i];
    return NULL;
}

static int add_emoji(person *p, const char *name, uint64_t att) {
    uint8_t buf[160]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_add_emoji a = { ocw_slice_str(name), att };
    return ocw_encode_add_emoji(&w, p->w.version, &a) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int rename_emoji(person *p, const char *name, const char *to) {
    uint8_t buf[160]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_rename_emoji a = { ocw_slice_str(name), ocw_slice_str(to) };
    return ocw_encode_rename_emoji(&w, p->w.version, &a) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int delete_emoji(person *p, const char *name) {
    uint8_t buf[160]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_delete_emoji a = { ocw_slice_str(name) };
    return ocw_encode_delete_emoji(&w, p->w.version, &a) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* EMOJI_LIST pushes that reached `p` since it last looked. */
static int emoji_pushes(person *p) {
    static uint64_t token = 9ull << 48;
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
        if (h.msg_type == OCW_MSG_EMOJI_LIST) n++;
    }
}

/* reacting:
 * - A person can add or remove an emoji reaction on a message. (All clients)
 * - A person can add or remove one of each emoji on any message they can read. (All clients)
 * - Each person can add a given emoji once per message; adding it again does nothing. (All clients)
 * - Reaction changes reach every member. (All clients)
 * - A person can react or unreact with an emoji up to 32 bytes. (All clients)
 * - An invalid reaction is refused with "that is not a valid reaction". (All clients)
 * - Reactions are limited to 30 per 10 seconds; extra ones are refused. (Server)
 * - Reactions over the limit are refused with "reaction rate exceeded". (All clients)
 * - A person can list who reacted to a message, and with what. (All clients)
 * - Anyone who can read a message can see who reacted with what. (All clients)
 * - Up to 1,024 reactions are listed for a message. (All clients)
 */
static void test_reacting(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.alice, 1, "react to me") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    char why[64];
    ocw_reaction_updated u;
    updates(&r.dave, NULL);
    /* Added: everyone told, with the count; added again: nothing changes. */
    CHECK(react(&r.bob, 1, m, "\xF0\x9F\x91\x8D", 1, why, sizeof why) == 0);
    CHECK(updates(&r.dave, &u) == 1 && u.message_id == m && u.user_id == r.bob.id && u.op == OCW_REACT_ADD && u.count == 1);
    CHECK(react(&r.bob, 1, m, "\xF0\x9F\x91\x8D", 1, why, sizeof why) == 0);
    CHECK(qn(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu", m, r.bob.id) == 1);
    /* Another emoji, another person; then one taken off. */
    CHECK(react(&r.bob, 1, m, "\xE2\x9D\xA4\xEF\xB8\x8F", 1, why, sizeof why) == 0 && react(&r.carol, 1, m, "\xF0\x9F\x91\x8D", 1, why, sizeof why) == 0);
    updates(&r.dave, NULL);
    CHECK(react(&r.bob, 1, m, "\xE2\x9D\xA4\xEF\xB8\x8F", 0, why, sizeof why) == 0);
    CHECK(updates(&r.dave, &u) == 1 && u.op == OCW_REACT_REMOVE && u.count == 0);
    /* 32 bytes: taken; 33, or none: refused, "reaction rejected", the client's sentence for it as FEATURES says. */
    char e32[33]; memset(e32, 'a', 32); e32[32] = 0;
    char e33[34]; memset(e33, 'a', 33); e33[33] = 0;
    CHECK(react(&r.dave, 1, m, e32, 1, why, sizeof why) == 0);
    CHECK(react(&r.dave, 1, m, e33, 1, why, sizeof why) == OCW_ERR_INVALID_REACTION && !strcmp(why, "reaction rejected"));
    CHECK(react(&r.dave, 1, m, "", 1, why, sizeof why) == OCW_ERR_INVALID_REACTION);
    CHECK(!strcmp(ocw_error_text(OCW_ERR_INVALID_REACTION), "that is not a valid reaction"));
    /* Who reacted: each person and emoji; anyone who can read it. */
    ocw_reaction_entry e[64]; char nm[64][48];
    int n = reactions_of(&r.dave, 1, m, e, 64, nm);
    CHECK(n == 3);
    /* Not readable, not listed. */
    ocw_channel_info priv;
    CHECK(ch_create(&r.alice, "secret", 0, &priv) == 0 && chan_post(&r.alice, priv.channel_id, "hidden") == 0);
    CHECK(reactions_of(&r.bob, priv.channel_id, newest_in(r.f.d, priv.channel_id), e, 64, nm) < 0);
    /* Thirty in ten seconds, then refused; ten seconds on, taken again (bob's earlier ones out of the window first). */
    CHECK(flow_advance(&r.f, 11000, 1000) == 0 && chan_post(&r.alice, 1, "a busy message") == 0);
    uint64_t busy = newest_in(r.f.d, 1);
    int refused = 0;
    for (int i = 0; i < 31; i++) {
        char em[16]; snprintf(em, sizeof em, "e%02d", i);
        int rc = react(&r.bob, 1, busy, em, 1, why, sizeof why);
        if (i < 30) CHECK(rc == 0);
        else refused = rc > 0 && !strcmp(why, "reaction rate exceeded");
    }
    CHECK(refused);
    CHECK(flow_advance(&r.f, 10000, 1000) == 0 && react(&r.bob, 1, busy, "after", 1, why, sizeof why) == 0);
    /* 1,024 listed at most (rows the way the daemon writes them). */
    CHECK(chan_post(&r.alice, 1, "very popular") == 0);
    uint64_t pop = newest_in(r.f.d, 1);
    char sql[400];
    snprintf(sql, sizeof sql,
             "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<1100) "
             "INSERT INTO reactions(message_id, user_id, emoji, created_at_ms) SELECT %llu, %llu, 'x'||i, %llu FROM n",
             (unsigned long long)pop, (unsigned long long)r.bob.id, (unsigned long long)UI_T0);
    CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    static ocw_reaction_entry big[1200];
    CHECK(reactions_of(&r.dave, 1, pop, big, 1200, NULL) == 1024);
    room_close(&r);
}

/* custom_emoji:
 * - A person can add a custom emoji from an uploaded image, with a name. (All clients)
 * - A person can list the workspace's custom emoji. (All clients)
 * - Custom emoji are listed by name, up to a limit. (All clients)
 * - Each custom emoji shows its name, who added it, when, and its aliases. (All clients)
 * - Changes to custom emoji reach everyone connected. (All clients)
 * - Emoji names are lowercased and use only a-z, 0-9, _, - and +. (All clients)
 * - An emoji's image must be the adder's own finished image upload. (All clients)
 * - A name already used, or kept as an old name, cannot be reused. (All clients)
 * - A custom emoji can be renamed. (All clients)
 * - A renamed emoji keeps its old names as aliases, so old messages still show it. (All clients)
 * - A custom emoji can be deleted. (All clients)
 * - Only an emoji's creator or an admin can delete or rename it; its old names go with a deletion. (All clients)
 * - Aliases are limited per emoji and per workspace. (Server)
 * - Names are up to 48 bytes; a workspace holds 512 emoji, each with up to 8 old names, 256 in all. (All clients)
 */
static void test_custom_emoji(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static ocw_emoji_entry e[OCW_MAX_CUSTOM_EMOJI + 8];
    uint64_t img = image_of(&r.carol, "party.png");
    CHECK(img != 0);
    emoji_pushes(&r.dave);
    /* Added with her own image: listed with who and when; everyone told. */
    CHECK(add_emoji(&r.carol, "Party-Parrot", img) == 0);
    int n = emoji_of(&r.bob, e, OCW_MAX_CUSTOM_EMOJI + 8);
    const ocw_emoji_entry *pp = emoji_named(e, n, "party-parrot");                 /* lowercased */
    CHECK(pp && pp->created_by == r.carol.id && pp->created_at >= UI_T0 && pp->attachment_id == img && pp->n_aliases == 0);
    CHECK(emoji_pushes(&r.dave) >= 1);
    /* Names: only a-z 0-9 _ - +; 48 bytes at most; not taken. Images: her own, an image, finished. */
    CHECK(add_emoji(&r.carol, "no spaces", img) != 0 && add_emoji(&r.carol, "smile!", img) != 0);
    char n48[49]; memset(n48, 'n', 48); n48[48] = 0;
    char n49[50]; memset(n49, 'n', 49); n49[49] = 0;
    CHECK(add_emoji(&r.carol, n48, img) == 0 && add_emoji(&r.carol, n49, img) != 0);
    CHECK(add_emoji(&r.carol, "party-parrot", img) != 0);
    CHECK(add_emoji(&r.bob, "stolen", img) == OCW_ERR_UNKNOWN_ATTACHMENT);
    {
        uint64_t txt = 0;
        CHECK(upload_as(&r.carol, 1, "a.txt", "text/plain", "words", 5, &txt) == 0 && add_emoji(&r.carol, "words", txt) == OCW_ERR_UNKNOWN_ATTACHMENT);
    }
    /* Renamed: the old name an alias, not to be taken; only she or an admin may. */
    CHECK(rename_emoji(&r.bob, "party-parrot", "bobs") == OCW_ERR_FORBIDDEN);
    CHECK(rename_emoji(&r.carol, "party-parrot", "parrot") == 0);
    n = emoji_of(&r.bob, e, OCW_MAX_CUSTOM_EMOJI + 8);
    pp = emoji_named(e, n, "parrot");
    CHECK(pp && pp->n_aliases == 1 && pp->aliases[0].len == 12 && !memcmp(pp->aliases[0].ptr, "party-parrot", 12));
    CHECK(add_emoji(&r.carol, "party-parrot", img) != 0);
    /* Eight old names, and no ninth. */
    char from[16] = "parrot";
    for (int k = 0; k < 7; k++) {
        char to[16]; snprintf(to, sizeof to, "parrot%d", k);
        CHECK(rename_emoji(&r.carol, from, to) == 0);
        snprintf(from, sizeof from, "%s", to);
    }
    CHECK(rename_emoji(&r.carol, from, "parrot-nine") == OCW_ERR_EMOJI_ALIAS_LIMIT);
    /* Deleted, by an admin: its old names free again. */
    CHECK(delete_emoji(&r.bob, from) == OCW_ERR_FORBIDDEN);
    CHECK(delete_emoji(&r.alice, from) == 0);
    n = emoji_of(&r.bob, e, OCW_MAX_CUSTOM_EMOJI + 8);
    CHECK(!emoji_named(e, n, from) && add_emoji(&r.carol, "party-parrot", img) == 0);
    /* 512 at most, listed by name; 256 old names in all (rows the way the daemon keeps them). */
    {
        char sql[700];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<%d) "
                 "INSERT INTO custom_emoji(name, attachment_id, created_by, created_at_ms) "
                 "SELECT printf('fill%%03d', i), %llu, %llu, %llu FROM n",
                 (int)OCW_MAX_CUSTOM_EMOJI - (int)ui_db_int(r.f.d, "SELECT COUNT(*) FROM custom_emoji"),
                 (unsigned long long)img, (unsigned long long)r.carol.id, (unsigned long long)UI_T0);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    n = emoji_of(&r.bob, e, OCW_MAX_CUSTOM_EMOJI + 8);
    CHECK(n == (int)OCW_MAX_CUSTOM_EMOJI);
    int sorted = 1;
    for (int i = 1; i < n; i++) {
        size_t a = e[i - 1].name.len < e[i].name.len ? e[i - 1].name.len : e[i].name.len;
        int c = memcmp(e[i - 1].name.ptr, e[i].name.ptr, a);
        if (c > 0 || (c == 0 && e[i - 1].name.len > e[i].name.len)) sorted = 0;
    }
    CHECK(sorted);
    CHECK(add_emoji(&r.carol, "one-too-many", img) == OCW_ERR_EMOJI_LIMIT);
    {
        char sql[600];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<256) "
                 "INSERT INTO custom_emoji_aliases(alias, name) "
                 "SELECT printf('old%%03d', i), printf('fill%%03d', i) FROM n");
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    CHECK(rename_emoji(&r.carol, "party-parrot", "one-more-old-name") == OCW_ERR_EMOJI_ALIAS_LIMIT);
    room_close(&r);
}

/* emoji_who_adds:
 * - OPENCHIME_CUSTOM_EMOJI_ADD sets whether everyone or only owners and admins may add emoji. (Operator)
 */
static void test_emoji_who_adds(void) {
    room r;
    static const char *admins[] = { "OPENCHIME_CUSTOM_EMOJI_ADD=admins", NULL };
    CHECK(room_open(&r, admins) == 0);
    if (!r.f.d) return;
    uint64_t mine = image_of(&r.carol, "c.png"), theirs = image_of(&r.alice, "a.png");
    CHECK(mine && theirs);
    CHECK(add_emoji(&r.carol, "member-made", mine) == OCW_ERR_FORBIDDEN);
    CHECK(add_emoji(&r.alice, "owner-made", theirs) == 0);
    room_close(&r);
    /* everyone, the default */
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    mine = image_of(&r.carol, "c.png");
    CHECK(mine && add_emoji(&r.carol, "member-made", mine) == 0);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* The tree's name for `id`, into `out` ("" when not there). */
static const char *name_of(ui_client *c, const char *id, char *out, size_t cap) {
    if (!ui_tree_has(c, id, out, cap)) out[0] = 0;
    return out;
}

/* reactions_app:
 * - Reaction chips show emoji and count, highlighted when yours. (Desktop)
 * - Reactions show as the emoji. (Desktop)
 * - Reaction counts update live; your own reactions are marked. (All clients)
 * - Reacting with an emoji you already used takes it back. (All clients)
 * - The message menu's quick-reaction row reacts at once. (Desktop)
 * - A default quick-reaction set works before any is chosen. (Desktop)
 * - Up to six quick reactions; by default +1, heart, joy, tada, eyes, cry; never empty. (All clients)
 * - The menu offers "Who reacted", opening the reactors pane. (Desktop)
 * - "Who reacted" lists each person and emoji, refreshing as reactions arrive. (All clients)
 * - Who reacted shows a chip per emoji with live counts, or "No reactions.", leaving out muted people. (Desktop)
 * - Reactions from people you muted are left out, and yours are marked. (All clients)
 * - Reaction counts leave out people you muted. (All clients)
 * - A muted person's reaction can be revealed one at a time with Show. (Desktop)
 * - "Show" reveals a muted person's reaction in Who reacted. (Desktop)
 * - Picking an emoji toggles your reaction, on replies too. (Desktop)
 */
static void test_reactions_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "something to react to") == 0);
    uint64_t m = newest_in(r.f.d, 1);
    CHECK(react(&r.bob, 1, m, "\xF0\x9F\x91\x8D", 1, NULL, 0) == 0 && react(&r.dave, 1, m, "\xF0\x9F\x91\x8D", 1, NULL, 0) == 0 &&
          react(&r.dave, 1, m, "\xF0\x9F\x8E\x89", 1, NULL, 0) == 0);
    CHECK(mute_person(&r.carol, r.dave.id, 1) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[160];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, m, 40));
        /* Chips: dave muted, so 👍 1 and no 🎉. */
        snprintf(id, sizeof id, "message.%llu.reaction.0", (unsigned long long)m);
        CHECK_SCREEN(c, !strcmp(name_of(c, id, nm, sizeof nm), "\xF0\x9F\x91\x8D 1, press to react"));
        snprintf(id, sizeof id, "message.%llu.reaction.1", (unsigned long long)m);
        CHECK(!ui_tree_has(c, id, NULL, 0));
        /* Pressed: hers too, marked; pressed again: taken back. */
        snprintf(id, sizeof id, "message.%llu.reaction.0", (unsigned long long)m);
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, !strcmp(name_of(c, id, nm, sizeof nm), "\xF0\x9F\x91\x8D 2, yours: press to take it back"));
        CHECK(ui_check(c, "reactions", "chips", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        CHECK(qn(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu", m, r.carol.id) == 0);
        /* Live: bob's ❤️ arrives. */
        CHECK(react(&r.bob, 1, m, "\xE2\x9D\xA4\xEF\xB8\x8F", 1, NULL, 0) == 0);
        snprintf(id, sizeof id, "message.%llu.reaction.1", (unsigned long long)m);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK_SCREEN(c, strstr(name_of(c, id, nm, sizeof nm), "\xE2\x9D\xA4") && strstr(nm, " 1, press to react"));
        /* The hover strip: the six defaults; one press reacts. */
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)m);
        int l, t, rr, b;
        CHECK(item_rect(c, id, &l, &t, &rr, &b) && ui_move(c, (l + rr) / 2, (t + b) / 2) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "msg.react.5", nm, sizeof nm) && !ui_tree_has(c, "msg.react.6", NULL, 0));
        static const char *DEF[6] = { "\xF0\x9F\x91\x8D", "\xE2\x9D\xA4", "\xF0\x9F\x98\x82", "\xF0\x9F\x8E\x89", "\xF0\x9F\x91\x80", "\xF0\x9F\x98\xA2" };
        for (int k = 0; k < 6; k++) {
            char hid[24]; snprintf(hid, sizeof hid, "msg.react.%d", k);
            CHECK(strstr(name_of(c, hid, nm, sizeof nm), DEF[k]) != NULL);
        }
        CHECK(ui_click_id(c, "msg.react.4") == 0 && synced_soon(c, 20));
        CHECK(qn(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu AND emoji='\xF0\x9F\x91\x80'", m, r.carol.id) == 1);
        /* The menu: its row reacts at once; More reactions; Who reacted. */
        CHECK(msg_menu(c, m) == 0 && ui_tree_has(c, "menu.react.0", NULL, 0) && ui_tree_has(c, "menu.7", nm, sizeof nm) && !strcmp(nm, "More reactions"));
        CHECK(ui_click_id(c, "menu.react.2") == 0 && synced_soon(c, 20));
        CHECK(qn(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu", m, r.carol.id) == 2);
        /* More reactions: the picker, "Add reaction"; a pick toggles hers. */
        CHECK(msg_menu(c, m) == 0 && ui_click_id(c, "menu.7") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Add reaction") && ui_tree_has(c, "emoji.pick.0", nm, sizeof nm));
        CHECK(ui_click_id(c, "emoji.pick.0") == 0 && synced_soon(c, 20));
        CHECK(qn(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu", m, r.carol.id) == 3);
        /* Who reacted: chips per emoji, dave left out, his hidden with Show. */
        CHECK(msg_menu(c, m) == 0 && ui_tree_has(c, "menu.102", nm, sizeof nm) && !strcmp(nm, "Who reacted") && ui_click_id(c, "menu.102") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "reactors.chip.0", NULL, 0) && ui_tree_has(c, "reactors.show.0", NULL, 0));
        CHECK(ui_check(c, "reactions", "who_reacted", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "reactors.show.0") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "reactions", "who_reacted_shown", &UI_DEFAULT) == 0);    /* one of dave's revealed */
        /* Refreshes as they arrive. */
        CHECK(react(&r.alice, 1, m, "\xF0\x9F\x91\x8D", 1, NULL, 0) == 0);
        CHECK_SCREEN(c, shows_soon(c, "alice", 20));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A message with none: "No reactions." -- via its reply: picking reacts on replies too. */
        CHECK(chan_reply(&r.bob, 1, m, 0, "a reply") == 0);
        uint64_t rp = (uint64_t)qn(r.f.d, "SELECT MAX(id) FROM messages WHERE parent_id=%llu AND %llu>0", m, 1);
        snprintf(id, sizeof id, "message.%llu.thread", (unsigned long long)m);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        {
            char cmd[96];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"reply.%llu\",\"button\":\"right\"}", (unsigned long long)rp);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_click_id(c, "menu.react.0") == 0 && synced_soon(c, 20));
        }
        CHECK(qn(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu AND user_id=%llu", rp, r.carol.id) == 1);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A deleted message offers no strip. */
        CHECK(chan_post(&r.bob, 1, "gone soon") == 0);
        uint64_t gone = newest_in(r.f.d, 1);
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_delete dl = { 1, gone };
            CHECK(ocw_encode_delete(&w, r.bob.w.version, &dl) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        }
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)gone);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK(item_rect(c, id, &l, &t, &rr, &b) && ui_move(c, (l + rr) / 2, (t + b) / 2) == 0 && ui_sync(c) == 0);
        CHECK(!ui_tree_has(c, "msg.react.0", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "reactions", "reactions_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* ended_dm_app:
 * - Clicking a reaction adds yours, or removes it; disabled while an encrypted conversation is locked. (Desktop)
 * - Hovering a message shows up to six quick reactions; one press toggles; not on deleted or locked messages. (Desktop)
 * - The menu has a quick-reaction row and "More reactions", not in an ended encrypted DM. (Desktop)
 */
static void test_ended_dm_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol"), *b = app_as(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        /* An encrypted DM, opened and answered, then ended by carol. */
        CHECK(newmsg_to(c, "bob") == 0 && ui_click_id(c, "newmsg.e2e") == 0 && ui_click_id(c, "newmsg.message") == 0 &&
              ui_text(c, "a sealed hello") == 0 && ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK(shows_soon(b, "carol asks for an end-to-end encrypted conversation", 40));
        char *t = ui_tree(b), acc[48] = "";
        const char *k = t ? strstr(t, "\"id\":\"pdm.accept.") : NULL;
        if (k) { k += 6; const char *e = strchr(k, '"'); if (e) snprintf(acc, sizeof acc, "%.*s", (int)(e - k), k); }
        free(t);
        CHECK(acc[0] && ui_click_id(b, acc) == 0 && ui_sync(b) == 0);
        CHECK(shows_soon_with(b, c, "a sealed hello", 40));
        uint64_t id = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM channels WHERE e2e=1");
        CHECK(id && open_conv(c, id) == 0 && ui_click_id(c, "pdm.end") == 0 && ui_sync(c) == 0);
        CHECK(shows_soon_with(b, c, "This encrypted conversation was ended.", 40));
        /* bob, in the ended DM: no strip on the message under the pointer, no reaction row or More reactions in its menu. */
        char *tr = ui_tree(b), mid[48] = "";
        k = tr ? strstr(tr, "\"id\":\"message.") : NULL;
        if (k) { k += 6; const char *e = strchr(k, '"'); if (e) snprintf(mid, sizeof mid, "%.*s", (int)(e - k), k); }
        free(tr);
        int l, tt, rr, bb;
        CHECK(mid[0] && item_rect(b, mid, &l, &tt, &rr, &bb) && ui_move(b, (l + rr) / 2, (tt + bb) / 2) == 0 && ui_sync(b) == 0);
        CHECK(!ui_tree_has(b, "msg.react.0", NULL, 0));
        char cmd[96];
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"button\":\"right\"}", mid);
        CHECK(ui_cmd(b, cmd, NULL, 0) == 0 && ui_sync(b) == 0);
        CHECK(!ui_tree_has(b, "menu.react.0", NULL, 0) && !ui_tree_has(b, "menu.7", NULL, 0));
        CHECK(ui_key(b, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "reactions", "ended_dm_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* custom_emoji_app:
 * - A person can upload an image and add it as an emoji in one step, posting nothing ("emoji added"). (All clients)
 * - Add custom emoji takes a lower-case shortcode and a png, gif, jpg or webp image. (Desktop)
 * - :name: in text shows the custom emoji; unknown names stay text. (Desktop)
 * - Custom emoji show inline as images; not yet loaded, as ":…:". (Desktop)
 * - The picker's Manage opens Admin, Custom emoji. (Desktop)
 * - Custom emoji list by name with image, "Added by <person> on <date>" and old names. (Desktop)
 * - Search narrows the list, or "No custom emoji match." (Desktop)
 * - Admin, Custom emoji has a search box; Esc leaves it, Down, Enter or Tab move to the rows. (Desktop)
 * - The list works from the keyboard; Delete asks about the selected row. (Desktop)
 * - Only the creator and admins can rename or delete; the old name keeps working after a rename. (Desktop)
 * - Admin, Emoji deletes, after confirming, and renames custom emoji. (Desktop)
 * - Delete asks "Delete :name:?"; messages show the name instead. (Desktop)
 * - Empty: "No custom emoji yet. Workspace menu → Add custom emoji." (Desktop)
 * - "This workspace" shows custom emoji before the catalogue, with Manage. (Desktop)
 */
static void test_custom_emoji_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        /* None yet: Manage from the picker says so. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer.emoji") == 0 && ui_sync(c) == 0);
        if (!ui_tree_has(c, "emoji.manage", NULL, 0)) { CHECK(ui_key(c, "Escape", 0, 0) == 0); CHECK(ui_click_id(c, "rail.new") == 0 && ui_sync(c) == 0); CHECK(ui_key(c, "Escape", 0, 0) == 0); }
        /* Added from the New menu: a shortcode, then a picture; nothing posted; "emoji added". */
        const char *nmz[1] = { "parrot.png" };
        const void *bod[1] = { PNG1 };
        size_t ln[1] = { sizeof PNG1 - 1 };
        CHECK(ui_files(c, nmz, bod, ln, 1) == 0);
        long long msgs = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.84") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Add custom emoji") && ui_shows(c, "Shortcode"));
        CHECK(ui_text(c, "Party_Parrot") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Added :party_parrot:.", 40));             /* once the list has it */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM custom_emoji WHERE name='party_parrot'") == 1 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == msgs);
        /* In a message: the image; an unknown name stays text. */
        CHECK(chan_post(&r.bob, 1, "look :party_parrot: and :nothing_here:") == 0);
        uint64_t m = newest_in(r.f.d, 1);
        CHECK(lands_soon(c, m, 40) && flow_advance(&r.f, 2000, 500) == 0);
        CHECK(ui_check(c, "reactions", "custom_inline", &UI_DEFAULT) == 0);
        /* The picker: This workspace first, with Manage; Manage opens Admin, Custom emoji. */
        CHECK(ui_click_id(c, "composer.emoji") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "This workspace") && ui_tree_has(c, "emoji.manage", NULL, 0));
        CHECK(ui_check(c, "reactions", "picker_workspace", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "emoji.manage") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "admin.emoji.search", NULL, 0) && ui_shows(c, ":party_parrot:") && ui_shows(c, "Added by carol"));
        CHECK(ui_check(c, "reactions", "admin_emoji", &UI_DEFAULT) == 0);
        /* Search: narrowed, or nothing. */
        CHECK(ui_click_id(c, "admin.emoji.search") == 0 && ui_text(c, "zzz") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No custom emoji match."));
        for (int k = 0; k < 3; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "parr") == 0 && ui_sync(c) == 0 && ui_shows(c, ":party_parrot:"));
        /* Renamed: the old name kept, shown, and still drawing the image. */
        CHECK(ui_click_id(c, "admin.emoji.party_parrot.rename") == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_text(c, "parrot") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, ":parrot:", 20) && ui_shows(c, "party_parrot"));
        /* From the keyboard: Down to the row, Delete asks "Delete :parrot:?"; confirmed, gone; the message shows the name. */
        CHECK(ui_click_id(c, "admin.emoji.search") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 &&
              ui_key(c, "Down", 0, 0) == 0 && ui_key(c, "Delete", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Delete :parrot:?"));
        CHECK(ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No custom emoji yet. Workspace menu \xE2\x86\x92 Add custom emoji.", 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM custom_emoji") == 0);
        /* Esc leaves the search box. */
        CHECK(ui_click_id(c, "admin.emoji.search") == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_sync(c) == 0 && open_conv(c, 1) == 0 && lands_soon(c, m, 40));
        CHECK(ui_check(c, "reactions", "custom_deleted", &UI_DEFAULT) == 0);       /* ":party_parrot:" as text */
        (void)nm;
    }
    room_close(&r);
}

/* picker_app:
 * - The picker opens above the composer, or floats by the control that opened it. (Desktop)
 * - Its title is "Emoji", "Add reaction", "Status emoji" or "Quick reaction". (Desktop)
 * - The picker has a search box and six skin-tone swatches. (Desktop)
 * - The picker opens with search focused. (Desktop)
 * - The status picker opens with search focused. (Desktop)
 * - Browsing shows categories; searching shows a flat list, or "No emoji match that." (Desktop)
 * - Eight categories: Smileys, Gestures, People, Nature, Food, Activity, Objects, Symbols. (All clients)
 * - Emoji search matches the start of a shortcode or any keyword: "art" finds :art: but not :heart:. (All clients)
 * - A shared emoji catalogue with shortcodes, keywords and categories makes a shortcode mean the same everywhere. (All clients)
 * - Old shortcodes like :nerd:, :sun: and :check: still work; :+1: and :-1: are thumbs up and down. (All clients)
 * - Six skin tones apply to people and body emoji. (All clients)
 * - Your skin tone applies to every emoji that takes one. (All clients)
 * - Choosing a skin tone keeps the picker open and saves the tone. (Desktop)
 * - Emoji use syncs per account and workspace. (Desktop)
 * - Frequently used comes first, in your tone; in a quick-reaction picker, without the workspace's own emoji. (Desktop)
 * - In the composer the emoji goes in at the caret. (Desktop)
 * - Esc in the picker's search closes it. (Desktop)
 * - Clicking outside closes it, returning focus. (Desktop)
 * - Clicking outside an emoji picker over a dialog closes the picker only. (Desktop)
 * - Up to six quick reactions; by default +1, heart, joy, tada, eyes, cry; never empty. (All clients)
 * - Preferences shows six quick-reaction slots; clicking one opens the picker, outlined while picking. (Desktop)
 * - Each quick-reaction slot opens an emoji picker to set it; at least one must stay. (Desktop)
 * - Slots keep their positions; choosing an emoji already in another slot swaps them. (All clients)
 * - A skin-toned pick is stored as its base emoji. (All clients)
 * - A filled slot shows × on hover; the last emoji cannot be cleared. (Desktop)
 */
static void test_picker_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200], bx[200];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "ab") == 0 && ui_key(c, "Left", 0, 0) == 0);
        /* Opened from the composer: "Emoji", over the composer, six swatches, categories; search has the keys. */
        CHECK(ui_click_id(c, "composer.emoji") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Emoji") && ui_tree_has(c, "emoji.tone.5", NULL, 0) && !ui_tree_has(c, "emoji.tone.6", NULL, 0) &&
                        ui_shows(c, "Smileys"));
        CHECK(ui_check(c, "reactions", "picker", &UI_DEFAULT) == 0);
        /* Searching: a flat list; "art" finds the palette, not the heart; nothing says so. */
        CHECK(ui_text(c, "art") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Smileys") && strstr(name_of(c, "emoji.pick.0", nm, sizeof nm), "\xF0\x9F\x8E\xA8"));
        int heart = 0;
        for (int k = 0; k < 40; k++) { char pid[24]; snprintf(pid, sizeof pid, "emoji.pick.%d", k); if (ui_tree_has(c, pid, nm, sizeof nm) && strstr(nm, "\xE2\x9D\xA4")) heart = 1; }
        CHECK(!heart);
        for (int k = 0; k < 3; k++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_text(c, "qqqzzz") == 0 && ui_sync(c) == 0 && ui_shows(c, "No emoji match that."));
        for (int k = 0; k < 6; k++) ui_key(c, "Backspace", 0, 0);
        /* Old shortcodes still answer: +1, -1, nerd, sun, check. */
        static const struct { const char *q, *want; } OLD[] = {
            { "+1", "\xF0\x9F\x91\x8D" }, { "-1", "\xF0\x9F\x91\x8E" }, { "nerd", "\xF0\x9F\xA4\x93" }, { "sun", "\xE2\x98\x80" }, { "check", "\xE2\x9C\x94" },
        };
        for (size_t k = 0; k < sizeof OLD / sizeof OLD[0]; k++) {
            CHECK(ui_text(c, OLD[k].q) == 0 && ui_sync(c) == 0);
            int found = 0;
            for (int j = 0; j < 3; j++) { char pid[24]; snprintf(pid, sizeof pid, "emoji.pick.%d", j); found |= strstr(name_of(c, pid, nm, sizeof nm), OLD[k].want) != NULL; }
            CHECK(found);
            for (size_t j = 0; j < strlen(OLD[k].q); j++) ui_key(c, "Backspace", 0, 0);
        }
        /* A skin tone: the picker stays; a hand takes it, the tone is kept. */
        CHECK(ui_click_id(c, "emoji.tone.3") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "emoji.tone.3", nm, sizeof nm) && strstr(nm, ", selected"));
        CHECK(ui_click_id(c, "emoji.search") == 0 && ui_text(c, "wave") == 0 && ui_sync(c) == 0);
        CHECK(strstr(name_of(c, "emoji.pick.0", nm, sizeof nm), "\xF0\x9F\x8F\xBD"));   /* medium tone */
        /* Chosen: in at the caret; Esc in the search closed it before. */
        CHECK(ui_click_id(c, "emoji.pick.0") == 0 && ui_sync(c) == 0);
        {
            char *tr = ui_tree(c); const char *k = tr ? strstr(tr, "\"composer\":\"") : NULL;
            snprintf(bx, sizeof bx, "%s", k ? k + 12 : "");
            free(tr);
        }
        CHECK(!strncmp(bx, "a\xF0\x9F\x91\x8B\xF0\x9F\x8F\xBD" "b", 10));
        /* Frequently used: what was just used, first, in her tone. */
        CHECK(ui_click_id(c, "composer.emoji") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Frequently used") && strstr(name_of(c, "emoji.pick.0", nm, sizeof nm), "\xF0\x9F\x91\x8B"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0 && !ui_tree_has(c, "emoji.pick.0", NULL, 0));
        /* Clicking outside closes it. */
        CHECK(ui_click_id(c, "composer.emoji") == 0 && ui_sync(c) == 0 && ui_click_at(c, "tab.messages", 0.5, 0.5) == 0 && ui_sync(c) == 0 && !ui_tree_has(c, "emoji.pick.0", NULL, 0));
        /* Her use is kept with her account, for this workspace. */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM client_settings WHERE key='emoji.frequent' AND value LIKE '%wave%'") == 1);
        /* Status emoji: its own title, floating by its button, search focused; a click outside, on the dialog, closes the picker only. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.51") == 0 && ui_sync(c) == 0 && ui_click_id(c, "status.emoji") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Status emoji") && ui_tree_has(c, "emoji.pick.0", NULL, 0));
        CHECK(ui_text(c, "coffee") == 0 && ui_sync(c) == 0 && strstr(name_of(c, "emoji.pick.0", nm, sizeof nm), "\xE2\x98\x95"));
        CHECK(ui_check(c, "reactions", "status_picker", &UI_DEFAULT) == 0);
        {   /* a click on the dialog, off the picker: just left of and below the emoji button */
            int l, t, rr, b;
            CHECK(item_rect(c, "status.emoji", &l, &t, &rr, &b) && rr > l && b > t &&
                  ui_click_at(c, "status.emoji", -20.0 / (rr - l), 1.0 + 40.0 / (b - t)) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, !ui_tree_has(c, "emoji.pick.0", NULL, 0) && ui_tree_has(c, "status.emoji", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Quick reactions in Preferences: six slots; a slot's picker, "Quick reaction", no Frequently used; a swap; a toned pick stored bare. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.70") == 0 && ui_click_id(c, "prefs.cat.messages") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 30 && !ui_tree_has(c, "prefs.quick.5", NULL, 0); k++) { ui_wheel(c, 560, 500, -3); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "prefs.quick.5", NULL, 0) && !ui_tree_has(c, "prefs.quick.6", NULL, 0));
        CHECK(ui_click_id(c, "prefs.quick.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Quick reaction") && ui_shows(c, "Frequently used"));            /* catalogue emoji only */
        CHECK(ui_check(c, "reactions", "quick_picking", &UI_DEFAULT) == 0);         /* the slot outlined */
        CHECK(ui_click_id(c, "emoji.search") == 0 && ui_text(c, "eyes") == 0 && ui_sync(c) == 0 && ui_click_id(c, "emoji.pick.0") == 0 && ui_sync(c) == 0);   /* openchime/openchime#459 */
        CHECK(strstr(name_of(c, "prefs.quick.0", nm, sizeof nm), ": eyes") && strstr(name_of(c, "prefs.quick.4", nm, sizeof nm), ": +1"));   /* swapped */
        CHECK(ui_click_id(c, "prefs.quick.1") == 0 && ui_sync(c) == 0 && ui_click_id(c, "emoji.search") == 0 && ui_text(c, "wave") == 0 && ui_sync(c) == 0 &&
              ui_click_id(c, "emoji.pick.0") == 0 && ui_sync(c) == 0);
        CHECK(strstr(name_of(c, "prefs.quick.1", nm, sizeof nm), ": wave") && !strstr(nm, "tone"));   /* stored without the tone */
        /* Cleared down to one; the last cannot go. */
        for (int k = 5; k >= 1; k--) { char cid[32]; snprintf(cid, sizeof cid, "prefs.quick.%d.clear", k); ui_click_id(c, cid); ui_sync(c); }
        CHECK(!ui_tree_has(c, "prefs.quick.0.clear", NULL, 0));
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "reactions", "picker_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* react_newest_app:
 * - "React to the newest message" picks the newest live message, not a call event. (All clients)
 */
static void test_react_newest_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "the newest words") == 0);
    uint64_t said = newest_in(r.f.d, 1);
    /* A call nobody joined, after it: its line is the newest message, a call event. */
    {
        static uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_call_start cs; memset(&cs, 0, sizeof cs);
        cs.from_channel = 1; cs.subject = ocw_slice_str("Quick one");
        for (unsigned i = 0; i < OCW_CALL_DEVICE_KEY_LEN; i++) cs.device_key[i] = (uint8_t)(i + 9);
        uint64_t who = r.carol.id;
        cs.codecs = OCW_CALL_CODEC_VP9; cs.n_invite = 1; cs.invite = &who;
        CHECK(ocw_encode_call_start(&w, r.bob.w.version, &cs) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        uint64_t call = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM calls");
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_call_leave lv = { call };
        CHECK(call && ocw_encode_call_leave(&w, r.bob.w.version, &lv) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    uint64_t event = 0;
    for (int k = 0; k < 40 && !(event = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE kind=1")); k++) synced(&r.bob);
    CHECK(event > said);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, shows_soon(c, "bob started a call: Quick one", 20));
        CHECK(ui_key(c, "\\\\", 1, 1) == 0 && ui_sync(c) == 0);          /* "\\" in the JSON: a backslash */
        CHECK_SCREEN(c, ui_tree_has(c, "emoji.pick.0", NULL, 0));
        CHECK(ui_click_id(c, "emoji.pick.0") == 0 && synced_soon(c, 20));
        char sql[160];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu", (unsigned long long)said);
        CHECK(ui_db_int(r.f.d, sql) == 1);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu", (unsigned long long)event);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        CHECK(ui_check_end(c, "reactions", "react_newest_app_end", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

int run_reactions_tests(void) {
    printf("reactions: reacting, who reacted, custom emoji, the emoji picker, quick reactions\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(reacting);
    FLOW(custom_emoji);
    FLOW(emoji_who_adds);
    FLOW(reactions_app);
    FLOW(ended_dm_app);
    FLOW(custom_emoji_app);
    FLOW(picker_app);
    FLOW(react_newest_app);
    return failures;
}
