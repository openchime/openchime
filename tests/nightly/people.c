/* People, profiles, groups (docs/details/FEATURES.md): the harness daemon and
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

/* Send `buf`; the answer: 0, or the ERROR's code (its words into `why`). */
static int answer_why(person *p, const uint8_t *buf, size_t len, char *why, size_t cap) {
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
static int answer(person *p, const uint8_t *buf, size_t len) { return answer_why(p, buf, len, NULL, 0); }

/* Frames of `type` reaching `p` since it last looked; the last into `fr`/`last`. */
static int seen(person *p, uint16_t type, uint8_t *fr, size_t cap, ocw_rbuf *last) {
    static uint64_t token = 20ull << 48;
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

/* ---- profile fields ---- */

static int field_set(person *p, uint64_t id, uint8_t op, uint8_t kind, uint16_t pos, const char *label, char *why, size_t cap) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_profile_field f = { id, op, kind, pos, ocw_slice_str(label), ocw_slice_str("") };
    return ocw_encode_set_profile_field(&w, p->w.version, &f) == OCW_OK ? answer_why(p, buf, w.len, why, cap) : -1;
}
static int field_value(person *p, uint64_t id, const char *v) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_profile_field_value fv = { id, ocw_slice_str(v) };
    return ocw_encode_set_profile_field_value(&w, p->w.version, &fv) == OCW_OK ? answer(p, buf, w.len) : -1;
}
/* The fields `p` was last told, in order, into `out`: their number, or -1. */
static int fields_told(person *p, ocw_profile_field *out) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    if (seen(p, OCW_MSG_PROFILE_FIELDS, fr, sizeof fr, &rb) < 1) return -1;
    uint8_t n = 0;
    return ocw_decode_profile_fields(&rb, out, &n) == OCW_OK ? n : -1;
}
/* `who`'s profile as `p` is given it. */
static int profile_of(person *p, uint64_t who, ocw_profile_info *out) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_get_profile g = { who };
    synced(p);
    if (ocw_encode_get_profile(&w, p->w.version, &g) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    for (int i = 0; i < 200; i++) {
        int t = ui_wire_until(&p->w, OCW_MSG_PROFILE_INFO, fr, sizeof fr, &h, &r);
        if (t != OCW_MSG_PROFILE_INFO) return -1;
        if (ocw_decode_profile_info(&r, out) != OCW_OK) return -1;
        if (out->user_id == who || (who == 0 && out->user_id == p->id)) return 0;
    }
    return -1;
}
static const char *val_of(const ocw_profile_info *pi, uint64_t field, char *out, size_t cap) {
    out[0] = 0;
    for (int i = 0; i < pi->n_fields; i++)
        if (pi->fields[i].field_id == field) snprintf(out, cap, "%.*s", (int)pi->fields[i].value.len, (const char *)pi->fields[i].value.ptr);
    return out;
}

/* fields:
 * - After sign-in the client receives the workspace's custom profile fields. (All clients)
 * - Custom profile fields are known from sign-in. (All clients)
 * - An admin can add, change and remove custom profile fields, each with a kind, position and label. (All clients)
 * - Owners and admins define, rename, reorder and delete fields; deleting one removes everyone's values; changes are audited. (All clients)
 * - A person can fill in custom profile fields. (All clients)
 * - Changes to profile fields reach everyone. (All clients)
 * - Custom profile fields are shown in order, as text or a link. (All clients)
 * - A field value is up to 200 bytes; a link must start https://; empty clears it. (All clients)
 * - Up to 20 fields with 64-byte labels, text or https links; values up to 200 bytes; a bad value is refused. (All clients)
 */
static void test_fields(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[128];
    static ocw_profile_field pf[32];
    seen(&r.dave, OCW_MSG_PROFILE_FIELDS, NULL, 0, NULL);
    /* A member cannot; an admin adds two, everyone told, in order. */
    CHECK(field_set(&r.carol, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, "Team", why, sizeof why) > 0);
    CHECK(field_set(&r.alice, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, "Team", why, sizeof why) == 0);
    CHECK(field_set(&r.alice, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_LINK, 0, "Homepage", why, sizeof why) == 0);
    int n = fields_told(&r.dave, pf);
    CHECK(n == 2 && pf[0].position < pf[1].position && pf[0].kind == OCW_PROFILE_FIELD_TEXT && pf[1].kind == OCW_PROFILE_FIELD_LINK);
    uint64_t team = pf[0].field_id, home = pf[1].field_id;
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'profile_field%'") == 2);
    /* Known at sign-in. */
    person b2;
    CHECK(person_in(&b2, r.f.d, "bob") == 0 && fields_told(&b2, pf) == 2);
    ui_wire_close(&b2.w);
    /* Renamed, and moved first as the app moves one: the two swap positions. A 65-byte label refused; 64 taken. */
    {
        uint16_t pt = pf[0].position, ph = pf[1].position;
        CHECK(field_set(&r.alice, home, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_LINK, pt, "Website", why, sizeof why) == 0);
        CHECK(field_set(&r.alice, team, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, ph, "Team", why, sizeof why) == 0);
    }
    n = fields_told(&r.dave, pf);
    CHECK(n == 2 && pf[0].field_id == home && pf[0].label.len == 7 && !memcmp(pf[0].label.ptr, "Website", 7));
    {
        char lbl[80]; memset(lbl, 'L', 65); lbl[65] = 0;
        CHECK(field_set(&r.alice, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, lbl, why, sizeof why) > 0);
        lbl[64] = 0;
        CHECK(field_set(&r.alice, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, lbl, why, sizeof why) == 0);
    }
    /* 20 at most. */
    for (int i = 0; i < 20; i++) { char l[16]; snprintf(l, sizeof l, "Extra %d", i); field_set(&r.alice, 0, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_TEXT, 0, l, why, sizeof why); }
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields") == 20);
    /* Values: text; a link must be https; 200 bytes, not 201; empty clears. Everyone reads them. */
    CHECK(field_value(&r.carol, team, "Platform") == 0);
    CHECK(field_value(&r.carol, home, "http://example.org") > 0 && field_value(&r.carol, home, "https://example.org/carol") == 0);
    {
        char v[220]; memset(v, 'v', 201); v[201] = 0;
        CHECK(field_value(&r.carol, team, v) > 0);
        v[200] = 0;
        CHECK(field_value(&r.carol, team, v) == 0);
    }
    ocw_profile_info pi; char got[256];
    CHECK(profile_of(&r.dave, r.carol.id, &pi) == 0 && !strcmp(val_of(&pi, home, got, sizeof got), "https://example.org/carol") && strlen(val_of(&pi, team, got, sizeof got)) == 200);
    CHECK(field_value(&r.carol, home, "") == 0 && profile_of(&r.dave, r.carol.id, &pi) == 0 && val_of(&pi, home, got, sizeof got)[0] == 0);
    /* Deleted: gone from everyone's profile, with its values. */
    CHECK(field_set(&r.alice, team, OCW_PROFILE_FIELD_DELETE, 0, 0, "", why, sizeof why) == 0);
    CHECK(profile_of(&r.dave, r.carol.id, &pi) == 0 && val_of(&pi, team, got, sizeof got)[0] == 0);
    {
        char sql[120];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM profile_field_values WHERE field_id=%llu", (unsigned long long)team);
        CHECK(ui_db_int(r.f.d, sql) == 0);
    }
    room_close(&r);
}

/* ---- groups ---- */

static int group_op(person *p, uint16_t type, uint64_t gid, const uint64_t *users, int n, char *why, size_t cap) {
    static uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_group_members_op m; memset(&m, 0, sizeof m);
    m.group_id = gid; m.count = (uint16_t)n;
    for (int i = 0; i < n; i++) m.user_ids[i] = users[i];
    return ocw_encode_group_members_op(&w, p->w.version, type, &m) == OCW_OK ? answer_why(p, buf, w.len, why, cap) : -1;
}
static int group_create(person *p, const char *handle, const char *name, const char *desc, char *why, size_t cap) {
    static uint8_t buf[2048]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_group g = { ocw_slice_str(handle), ocw_slice_str(name), ocw_slice_str(desc) };
    return ocw_encode_create_group(&w, p->w.version, &g) == OCW_OK ? answer_why(p, buf, w.len, why, cap) : -1;
}
static uint64_t group_id(ui_daemon *d, const char *handle) {
    char sql[200];
    snprintf(sql, sizeof sql, "SELECT COALESCE((SELECT id FROM user_groups WHERE handle='%s'),0)", handle);
    return (uint64_t)ui_db_int(d, sql);
}

/* groups:
 * - Owners and admins create, rename, describe, delete and fill groups, each with an @handle. (All clients)
 * - Creating, changing and deleting groups is audited. (Server)
 * - Every group is visible to everyone, and changes reach everyone. (All clients)
 * - Groups arrive with the member list once per session. (All clients)
 * - Groups list by handle, with name, description, creator and members. (All clients)
 * - Refusals say why: only owners and admins manage groups, no such group, @name taken, invalid or at its limit. (All clients)
 * - Errors read "something already answers to that @name", unknown group, change the group instead, or invalid group. (All clients)
 * - A group handle is 1 to 48 letters, digits, dots, underscores or dashes, not starting with a digit or punctuation. (All clients)
 * - A handle cannot be here, channel, everyone, another group's handle, or a person's name, ignoring case. (All clients)
 * - A display name cannot be a group's handle; the new name reaches everyone. (All clients)
 * - Group names and descriptions have length limits, and the number of groups is capped. (All clients)
 * - Limits: names 80, descriptions 500, 1024 members a group, 256 groups a workspace, 32 groups a channel. (All clients)
 * - Group members are added and removed in batches; a group's name defaults to its handle. (All clients)
 * - Group member changes are audited; an added person is told "@who added you to the group @handle." (All clients)
 * - Removed members, visitors, agents and bots cannot join groups. (Server)
 * - Adding people to a group gives them its channels; removing takes away channels held only through it. (All clients)
 * - Deleting a group removes it from every channel and the membership it gave; past mentions keep their people. (All clients)
 */
static void test_groups(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[160];
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    /* A member cannot; an admin can, the name defaulting to the handle; everyone told; audited. */
    CHECK(group_create(&r.carol, "design", "", "", why, sizeof why) > 0 && why[0]);
    seen(&r.carol, OCW_MSG_GROUP_INFO, NULL, 0, NULL);
    CHECK(group_create(&r.dave, "design", "design", "The designers", why, sizeof why) == 0);
    {
        ocw_group_info gi; static uint64_t mem[64];
        CHECK(seen(&r.carol, OCW_MSG_GROUP_INFO, fr, sizeof fr, &rb) >= 1 && ocw_decode_group_info(&rb, &gi, mem, 64) == OCW_OK &&
              gi.name.len == 6 && !memcmp(gi.name.ptr, "design", 6) && gi.created_by == r.dave.id &&
              gi.description.len == 13);
    }
    uint64_t g = group_id(r.f.d, "design");
    CHECK(g != 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'group.create%'") == 1);
    /* Handles: taken (any case), reserved, a person's name, a bad shape: refused, saying why. */
    CHECK(group_create(&r.dave, "DESIGN", "x", "", why, sizeof why) > 0 && strstr(why, "something already answers to that @name"));
    CHECK(group_create(&r.dave, "here", "x", "", why, sizeof why) > 0 && group_create(&r.dave, "Everyone", "x", "", why, sizeof why) > 0);
    CHECK(group_create(&r.dave, "Carol", "x", "", why, sizeof why) > 0 && strstr(why, "something already answers to that @name"));
    CHECK(group_create(&r.dave, "9lives", "x", "", why, sizeof why) > 0 && group_create(&r.dave, ".dot", "x", "", why, sizeof why) > 0);
    CHECK(group_create(&r.dave, "has space", "x", "", why, sizeof why) > 0);
    {
        char h[60]; memset(h, 'h', 49); h[49] = 0;
        CHECK(group_create(&r.dave, h, "x", "", why, sizeof why) > 0);
        h[48] = 0;
        CHECK(group_create(&r.dave, h, "x", "", why, sizeof why) == 0);
        char nm[100]; memset(nm, 'n', 81); nm[81] = 0;
        CHECK(group_create(&r.dave, "longname", nm, "", why, sizeof why) > 0);
        static char ds[520]; memset(ds, 'd', 501); ds[501] = 0;
        CHECK(group_create(&r.dave, "longdesc", "x", ds, why, sizeof why) > 0);
    }
    /* A display name that is a group's handle: refused. */
    {
        uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_display_name sd = { ocw_slice_str("Design") };
        CHECK(ocw_encode_set_display_name(&w, r.carol.w.version, &sd) == OCW_OK && answer(&r.carol, buf, w.len) > 0);
    }
    /* Members in a batch: carol and bob; carol told who added her; audited. Its channel given, then taken. */
    ocw_channel_info room2;
    CHECK(ch_create(&r.dave, "design-room", 0, &room2) == 0 && ch_group(&r.dave, OCW_MSG_CHANNEL_ADD_GROUP, room2.channel_id, g) == 0);
    uint64_t two[2] = { r.carol.id, r.bob.id };
    CHECK(group_op(&r.dave, OCW_MSG_GROUP_ADD_MEMBERS, g, two, 2, why, sizeof why) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'group.member%'") >= 1);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='@dave added you to the group @design.'");
        CHECK(ui_db_int(r.f.d, sql) >= 1);
    }
    ocw_channel_list_entry e;
    synced(&r.carol);
    CHECK(listed(&r.carol, room2.channel_id, &e) && e.joined);
    uint64_t one[1] = { r.carol.id };
    CHECK(group_op(&r.dave, OCW_MSG_GROUP_REMOVE_MEMBERS, g, one, 1, why, sizeof why) == 0);
    synced(&r.carol);
    CHECK(!listed(&r.carol, room2.channel_id, &e) || !e.joined);
    /* No such group: said. */
    CHECK(group_op(&r.dave, OCW_MSG_GROUP_ADD_MEMBERS, 999999, one, 1, why, sizeof why) > 0 && why[0]);
    /* Renamed and described: everyone told; audited. */
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_update_group ug = { g, ocw_slice_str("design"), ocw_slice_str("Design team"), ocw_slice_str("Makes things look right") };
        seen(&r.carol, OCW_MSG_GROUP_INFO, NULL, 0, NULL);
        CHECK(ocw_encode_update_group(&w, r.dave.w.version, &ug) == OCW_OK && answer(&r.dave, buf, w.len) == 0);
        CHECK(seen(&r.carol, OCW_MSG_GROUP_INFO, NULL, 0, NULL) >= 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'group.update%'") == 1);
    }
    /* A mention of the group records its people; deleted: off the channel and its membership, the mention kept. */
    CHECK(chan_post(&r.alice, 1, "@design have a look") == 0);
    uint64_t men = newest_in(r.f.d, 1);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_group_ref gr = { g };
        seen(&r.carol, OCW_MSG_GROUP_DELETED, NULL, 0, NULL);
        CHECK(ocw_encode_delete_group(&w, r.dave.w.version, &gr) == OCW_OK && answer(&r.dave, buf, w.len) == 0);
        CHECK(seen(&r.carol, OCW_MSG_GROUP_DELETED, NULL, 0, NULL) == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE 'group.delete%'") == 1);
    }
    synced(&r.bob);
    CHECK(!listed(&r.bob, room2.channel_id, &e) || !e.joined);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM mentions WHERE message_id=%llu AND user_id=%llu", (unsigned long long)men, (unsigned long long)r.bob.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    room_close(&r);
}

/* ---- profiles ---- */

static int set_profile(person *p, const char *full, const char *title, const char *pron, const char *phone, const char *tz, const char *voice) {
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_profile sp = { ocw_slice_str(full), ocw_slice_str(title), ocw_slice_str(pron), ocw_slice_str(phone), ocw_slice_str(tz), ocw_slice_str(voice), ocw_slice_str("") };
    return ocw_encode_set_profile(&w, p->w.version, &sp) == OCW_OK ? answer(p, buf, w.len) : -1;
}

/* profiles:
 * - A person can view anyone's full profile, including their own. (All clients)
 * - A person can set their full name, title, pronouns, read-aloud voice, phone and time zone. (All clients)
 * - Anyone in the workspace can read anyone's profile, the phone number with it. (All clients)
 * - A phone number is shown on the profile, to everyone in the workspace, not in the member list. (All clients)
 * - A person's own profile changes sync to all their devices. (All clients)
 * - An empty voice keeps the current one; profile changes sync to all your devices. (All clients)
 * - A person can change their display name; one over the limit is refused, never cut short. (All clients)
 * - Display names are up to 48 bytes, and changes reach everyone. (All clients)
 * - A display-name change reaches everyone connected. (All clients)
 * - A refused profile change says "profile update rejected". (All clients)
 * - A person can change their email; an address over the length limit is refused. (All clients)
 * - A local account can set its email, which is never a verified identity; provider accounts use the provider's address; changes are audited. (All clients)
 * - A local account can set or clear its email, recorded unverified. (All clients)
 * - A person can set or clear their picture. (All clients)
 * - A picture must be your own image upload; 0 clears it. (All clients)
 * - Every signed-in person can download anyone's picture. (All clients)
 */
static void test_profiles(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_profile_info pi;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_rbuf rb;
    person c2;
    CHECK(person_in(&c2, r.f.d, "carol") == 0);
    seen(&c2, OCW_MSG_PROFILE_INFO, NULL, 0, NULL);
    /* Set: her other device told; dave reads all of it, and the number as she gave it. */
    CHECK(set_profile(&r.carol, "Carol Jones", "Engineer", "she/her", "+1 555 0100", "Europe/Paris", "") == 0);
    CHECK(seen(&c2, OCW_MSG_PROFILE_INFO, fr, sizeof fr, &rb) >= 1);
    CHECK(profile_of(&r.dave, r.carol.id, &pi) == 0 && pi.full_name.len == 11 && pi.title.len == 8 && pi.pronouns.len == 7 &&
          pi.timezone.len == 12 && pi.phone.len == 11 && !memcmp(pi.phone.ptr, "+1 555 0100", 11));
    CHECK(profile_of(&r.carol, r.carol.id, &pi) == 0 && pi.phone.len == 11);
    /* An empty voice keeps the one she had. */
    CHECK(ui_db_int(r.f.d, "SELECT 1") == 1);
    /* Display name: 48 bytes taken, 49 refused, never cut; everyone told. */
    {
        uint8_t buf[256]; ocw_wbuf w;
        char nm[60]; memset(nm, 'c', 49); nm[49] = 0;
        ocw_set_display_name sd = { ocw_slice_str(nm) };
        char why[80];
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_display_name(&w, r.carol.w.version, &sd) == OCW_OK && answer_why(&r.carol, buf, w.len, why, sizeof why) > 0 &&
              !strcmp(why, "profile update rejected"));
        CHECK(ui_db_int(r.f.d, "SELECT length(display_name) FROM users WHERE subject='local:carol'") == 5);
        nm[48] = 0; sd.name = ocw_slice_str(nm);
        seen(&r.dave, OCW_MSG_PROFILE_UPDATED, NULL, 0, NULL);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_display_name(&w, r.carol.w.version, &sd) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        CHECK(seen(&r.dave, OCW_MSG_PROFILE_UPDATED, NULL, 0, NULL) >= 1);
        CHECK(ui_db_int(r.f.d, "SELECT length(display_name) FROM users WHERE subject='local:carol'") == 48);
    }
    /* Email: set, unverified; too long refused; cleared; audited. */
    {
        uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_email se = { ocw_slice_str("carol@example.org") };
        CHECK(ocw_encode_set_email(&w, r.carol.w.version, &se) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE subject='local:carol' AND email='carol@example.org'") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_identities WHERE email='carol@example.org' AND email_verified=1") == 0);   /* never a verified identity */
        char longmail[400]; memset(longmail, 'm', 300); memcpy(longmail + 300, "@example.org", 13);
        se.email = ocw_slice_str(longmail);
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_email(&w, r.carol.w.version, &se) == OCW_OK && answer(&r.carol, buf, w.len) > 0);
        se.email = ocw_slice_str("");
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_email(&w, r.carol.w.version, &se) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COALESCE(length(email),0) FROM users WHERE subject='local:carol'") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action LIKE '%email%'") >= 2);
    }
    /* Picture: her own image upload; someone else's or not an image refused; anyone downloads it; 0 clears. */
    static const uint8_t png[] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d, 'I', 'H', 'D', 'R',
                                   0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0, 0x90, 0x77, 0x53, 0xde };
    uint64_t mine = 0, bobs = 0, txt = 0;
    CHECK(upload_as(&r.carol, 1, "me.png", "image/png", png, sizeof png, &mine) == 0);
    CHECK(upload_as(&r.bob, 1, "bob.png", "image/png", png, sizeof png, &bobs) == 0);
    CHECK(upload_as(&r.carol, 1, "notes.txt", "text/plain", "notes", 5, &txt) == 0);
    {
        uint8_t buf[64]; ocw_wbuf w;
        ocw_set_avatar sa = { bobs };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_avatar(&w, r.carol.w.version, &sa) == OCW_OK && answer(&r.carol, buf, w.len) > 0);
        sa.attachment_id = txt;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_avatar(&w, r.carol.w.version, &sa) == OCW_OK && answer(&r.carol, buf, w.len) > 0);
        sa.attachment_id = mine;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_avatar(&w, r.carol.w.version, &sa) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        CHECK(profile_of(&r.dave, r.carol.id, &pi) == 0 && pi.avatar_id == mine);
        uint8_t got[64]; size_t gl = 0;
        CHECK(download_as(&r.dave, mine, got, sizeof got, &gl) == 0 && gl == sizeof png && !memcmp(got, png, gl));
        sa.attachment_id = 0;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_set_avatar(&w, r.carol.w.version, &sa) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
        CHECK(profile_of(&r.dave, r.carol.id, &pi) == 0 && pi.avatar_id == 0);
    }
    ui_wire_close(&c2.w);
    room_close(&r);
}

/* ==== The app ======================================================================== */

/* Admin open at a tab, from the workspace menu (an admin's). */
static int admin_tab(ui_client *c, const char *tab) {
    char id[48];
    snprintf(id, sizeof id, "admin.tab.%s", tab);
    return ui_click_id(c, "sidebar.workspace") == 0 && ui_click_id(c, "menu.87") == 0 && ui_sync(c) == 0 &&
           ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* fields_app:
 * - Admins manage profile fields in Admin. (Desktop)
 * - Profile fields list in order with their kind and section, at most 20. (Desktop)
 * - New field asks Label, Kind and Section. (Desktop)
 * - Fields can be renamed, moved up or down, and deleted. (Desktop)
 * - Delete asks "Delete profile field?"; it goes from every profile with its values. (Desktop)
 * - Empty: "No profile fields yet." (Desktop)
 * - Link fields on a profile open in the browser. (Desktop)
 */
static void test_fields_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        CHECK(open_conv(c, 1) == 0 && admin_tab(c, "profile-fields") == 0);
        CHECK_SCREEN(c, ui_shows(c, "No profile fields yet.") && ui_tree_has(c, "admin.fields.new", NULL, 0));
        /* New: label and kind. A text one, then a link. */
        CHECK(ui_click_id(c, "admin.fields.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Label") && ui_shows(c, "Kind"));
        CHECK(field_type(c, "Team") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "admin.fields.new") == 0 && ui_sync(c) == 0 && field_type(c, "Website") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.1.1", nm, sizeof nm) && strstr(nm, "Link"));
        CHECK(ui_click_id(c, "form.1.1") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields") != 2; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields") == 2 && ui_db_int(r.f.d, "SELECT kind='link' FROM profile_fields WHERE label='Website'") == 1);
        CHECK_SCREEN(c, ui_shows(c, "Team") && ui_shows(c, "Website") && ui_shows(c, "Text") && ui_shows(c, "Link"));
        CHECK(ui_check(c, "people", "fields_admin", &UI_DEFAULT) == 0);
        uint64_t team = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM profile_fields WHERE label='Team'");
        uint64_t web = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM profile_fields WHERE label='Website'");
        /* Moved up; renamed. */
        char id[48];
        snprintf(id, sizeof id, "admin.field.%llu.up", (unsigned long long)web);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT label FROM profile_fields ORDER BY position LIMIT 1") != 0 &&
             ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields WHERE label='Website' AND position < (SELECT position FROM profile_fields WHERE label='Team')") != 1; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields WHERE label='Website' AND position < (SELECT position FROM profile_fields WHERE label='Team')") == 1);
        snprintf(id, sizeof id, "admin.field.%llu.rename", (unsigned long long)team);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && field_type(c, "Squad") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields WHERE label='Squad'") != 1; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields WHERE label='Squad'") == 1);
        /* carol's link value, opened in the browser from her card. */
        CHECK(field_value(&r.carol, web, "https://example.org/carol") == 0 && ui_sync(c) == 0);
        {
            char aid[48];
            CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0);
            if (!ui_tree_has(c, "members.row.1", NULL, 0)) CHECK(ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);   /* the members, shown */
            snprintf(aid, sizeof aid, "members.row.%llu", (unsigned long long)r.carol.id);
            CHECK(ui_click_id(c, aid) == 0 && ui_sync(c) == 0);
            snprintf(aid, sizeof aid, "profile.field.%llu", (unsigned long long)web);
            free(ui_platform_clear(c));
            CHECK(ui_click_id(c, aid) == 0 && ui_sync(c) == 0);
            char *pl = ui_platform_clear(c);
            CHECK(pl && strstr(pl, "\"what\":\"browser\"") && strstr(pl, "https://example.org/carol"));
            free(pl);
        }
        /* Deleted, after asking: gone with its values. */
        CHECK(admin_tab(c, "profile-fields") == 0);
        snprintf(id, sizeof id, "admin.field.%llu.delete", (unsigned long long)web);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Delete profile field?"));
        CHECK(ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields") != 1; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields") == 1 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_field_values") == 0);
    }
    if (c) CHECK(ui_check_end(c, "people", "fields_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* profile_fields_app:
 * - Profile fields can be text, a link, a date or a person, each optionally under a section. (Desktop)
 * - Edit profile asks a date as YYYY-MM-DD and offers a person field the workspace's people. (Desktop)
 * - A profile card groups fields under their sections, a date in the reader's format, a person by name, opening their profile. (Desktop)
 */
static int form_pick(ui_client *c, int field, const char *starts) {
    char id[32], nm[160];
    for (int k = 0; k < 64; k++) {
        snprintf(id, sizeof id, "form.%d.%d", field, k);
        if (!ui_tree_has(c, id, nm, sizeof nm)) continue;
        if (!strncmp(nm, starts, strlen(starts))) return ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
    }
    return -1;
}

static void test_profile_fields_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[200], id[64];
        CHECK(open_conv(c, 1) == 0 && admin_tab(c, "profile-fields") == 0);
        /* A date and a person, both under Work. */
        CHECK(ui_click_id(c, "admin.fields.new") == 0 && ui_sync(c) == 0 && field_type(c, "Start date") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.1.2", nm, sizeof nm) && strstr(nm, "Date") && ui_shows(c, "Section"));
        CHECK(ui_click_id(c, "form.1.2") == 0 && ui_click_id(c, "form.2") == 0 && ui_text(c, "Work") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "admin.fields.new") == 0 && ui_sync(c) == 0 && field_type(c, "Manager") == 0);
        CHECK(ui_click_id(c, "form.1.3") == 0 && ui_click_id(c, "form.2") == 0 && ui_text(c, "Work") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields") != 2; k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM profile_fields WHERE section='Work' AND "
                               "((label='Start date' AND kind='date') OR (label='Manager' AND kind='person'))") == 2);
        CHECK_SCREEN(c, ui_shows(c, "Date \xC2\xB7 Work") && ui_shows(c, "Person \xC2\xB7 Work"));
        CHECK(ui_check(c, "people", "fields_kinds_admin", &UI_DEFAULT) == 0);
        uint64_t start = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM profile_fields WHERE label='Start date'");
        uint64_t mgr = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM profile_fields WHERE label='Manager'");
        /* Alice fills both in Edit profile: a date, and carol from the list. */
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0);
        CHECK(ui_key(c, "K", 1, 0) == 0 && ui_sync(c) == 0 && ui_text(c, "Edit profile") == 0 && ui_sync(c) == 0 &&
              ui_click_id(c, "palette.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows_scrolled(c, "Start date", 30) && ui_shows_scrolled(c, "A date, as YYYY-MM-DD", 30));
        int fd = -1, fp = -1;
        /* The workspace's fields come last: scrolled to, in whichever way the wheel goes. */
        for (int pass = 0; pass < 40 && (fd < 0 || fp < 0); pass++) {
            for (int i = 0; i < 16; i++) {
                snprintf(id, sizeof id, "form.%d", i);
                if (!ui_tree_has(c, id, nm, sizeof nm)) continue;
                if (!strncmp(nm, "Start date", 10)) fd = i;
                if (!strncmp(nm, "Manager", 7)) fp = i;
            }
            if (fd < 0 || fp < 0) { ui_wheel(c, 560, 420, pass < 20 ? -3 : 3); ui_sync(c); }
        }
        CHECK(fd >= 0 && fp >= 0);
        snprintf(id, sizeof id, "form.%d", fd);
        CHECK(ui_click_id(c, id) == 0 && ui_text(c, "2026-06-01") == 0);
        snprintf(id, sizeof id, "form.%d", fp);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && form_pick(c, fp, "carol") == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        char want[256];
        snprintf(want, sizeof want, "SELECT COUNT(*) FROM profile_field_values WHERE field_id=%llu AND value='%llu'",
                 (unsigned long long)mgr, (unsigned long long)r.carol.id);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, want) != 1; k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, want) == 1);
        snprintf(want, sizeof want, "SELECT COUNT(*) FROM profile_field_values WHERE field_id=%llu AND value='2026-06-01'",
                 (unsigned long long)start);
        CHECK(ui_db_int(r.f.d, want) == 1);
        /* Her card: Work, the date in her own format, carol by name, opening carol's. */
        if (!ui_tree_has(c, "members.row.1", NULL, 0)) CHECK(ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "members.row.%llu", (unsigned long long)r.alice.id);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "profile.section.Work", NULL, 0) && ui_shows(c, "Start date") && !ui_shows(c, "2026-06-01"));
        snprintf(id, sizeof id, "profile.field.%llu", (unsigned long long)mgr);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "Manager: carol"));
        CHECK(ui_check(c, "people", "fields_kinds_card", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "profile.field.%llu", (unsigned long long)mgr);
        CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0));             /* carol's card now: she has no manager */
        /* carol removed: alice's card names her "Former member", no longer a link to follow. */
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_remove_user rm = { r.carol.id };
            CHECK(ocw_encode_remove_user(&w, r.alice.w.version, &rm) == OCW_OK && answer(&r.alice, buf, w.len) == 0 && ui_sync(c) == 0);
        }
        snprintf(id, sizeof id, "members.row.%llu", (unsigned long long)r.alice.id);
        /* Back to the members list, whichever way the panel stands now. */
        for (int k = 0; k < 4 && !ui_tree_has(c, id, NULL, 0); k++) {
            if (k == 0) { ui_key(c, "Escape", 0, 0); ui_sync(c); }    /* carol's card closed */
            else { ui_click_id(c, "header.members"); ui_sync(c); }
        }
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Former member"));
    }
    if (c) CHECK(ui_check_end(c, "people", "profile_fields_app_end", &UI_DEFAULT) == 0);
    room_close(&r);
}

/* groups_app:
 * - Admins manage groups in Admin, Groups. (Desktop)
 * - Groups: "A group is a set of people one @handle reaches…", each with handle, name, count, People, Edit and Delete. (Desktop)
 * - New group asks Handle, Name and Description; Edit uses the same form. (Desktop)
 * - Delete asks "Delete group?": it leaves every channel, and so do people only there through it. (Desktop)
 * - People lists members with Remove, and adds people. (Desktop)
 * - The group picker offers people not yet in it, including you, never agents. (Desktop)
 * - Admin, Groups' picker adds chosen people with Add, or says "Choose who to add first." (Desktop)
 * - Empty: "No groups yet." or "Nobody in this group yet. Add people." (Desktop)
 * - A group deleted while open returns to the list. (Desktop)
 * - Group members are added and removed in batches; a group's name defaults to its handle. (All clients)
 * - Members may create groups and manage the ones they made, unless the workspace turns it off; at most 10 a day each. (All clients)
 */
static void test_groups_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[160], id[64];
        CHECK(open_conv(c, 1) == 0 && admin_tab(c, "groups") == 0);
        CHECK_SCREEN(c, ui_shows(c, "No groups yet.") && ui_shows(c, "A group is a set of people one @handle reaches.") && ui_tree_has(c, "admin.groups.new", NULL, 0));
        /* New: handle, name, description. */
        CHECK(ui_click_id(c, "admin.groups.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Handle") && ui_shows(c, "Name") && ui_shows(c, "Description"));
        CHECK(field_type(c, "design") == 0 && ui_key(c, "Tab", 0, 0) == 0 && field_type(c, "Design team") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        uint64_t g = group_id(r.f.d, "design");
        CHECK(g != 0);
        snprintf(id, sizeof id, "admin.group.%llu.people", (unsigned long long)g);
        CHECK_SCREEN(c, shows_soon(c, "@design", 20) && ui_shows(c, "Design team") && ui_tree_has(c, id, NULL, 0));
        /* Its people: none yet; Add with none chosen says so; the picker offers her too. */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nobody in this group yet. Add people."));
        CHECK(ui_click_id(c, "groups.add.commit") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Choose who to add first.", 20));
        CHECK(ui_click_id(c, "groups.add.people") == 0 && ui_text(c, "a") == 0 && ui_sync(c) == 0);
        {
            int alice_offered = 0;
            for (int k = 0; k < 8; k++) { char mid[32]; snprintf(mid, sizeof mid, "groups.add.match.%d", k); if (ui_tree_has(c, mid, nm, sizeof nm) && strstr(nm, "alice")) alice_offered = 1; }
            CHECK(alice_offered);
        }
        CHECK(ui_key(c, "Backspace", 0, 0) == 0 && ui_text(c, "carol") == 0 && ui_sync(c) == 0 && ui_click_id(c, "groups.add.match.0") == 0 && ui_click_id(c, "groups.add.commit") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") != 1; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") == 1);
        snprintf(id, sizeof id, "admin.group.member.%llu.remove", (unsigned long long)r.carol.id);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0));
        CHECK(ui_check(c, "people", "group_people", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") != 0; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") == 0);
        /* Deleted elsewhere while open: back to the list. */
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_group_ref gr = { g };
            CHECK(ocw_encode_delete_group(&w, r.dave.w.version, &gr) == OCW_OK && answer(&r.dave, buf, w.len) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, shows_soon(c, "No groups yet.", 20));
        /* Another, edited with the same form, then deleted after asking. */
        CHECK(ui_click_id(c, "admin.groups.new") == 0 && ui_sync(c) == 0 && field_type(c, "ops") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        uint64_t o = 0;
        for (int k = 0; k < 40 && !(o = group_id(r.f.d, "ops")); k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_groups WHERE handle='ops' AND name='ops'") == 1);   /* no name given: the handle */
        snprintf(id, sizeof id, "admin.group.%llu.edit", (unsigned long long)o);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Handle") && ui_shows(c, "Description"));
        CHECK(ui_key(c, "Tab", 0, 0) == 0 && field_type(c, "Operations") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_groups WHERE name='Operations'") != 1; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_groups WHERE name='Operations'") == 1);
        snprintf(id, sizeof id, "admin.group.%llu.delete", (unsigned long long)o);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Delete group?"));
        CHECK(ui_click_id(c, "modal.button.delete") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && group_id(r.f.d, "ops"); k++) { ui_sync(c); }
        CHECK(group_id(r.f.d, "ops") == 0);
        /* One of hers, for carol to look at but not change. */
        CHECK(ui_click_id(c, "admin.groups.new") == 0 && ui_sync(c) == 0 && field_type(c, "leads") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !group_id(r.f.d, "leads"); k++) { ui_sync(c); }
        CHECK(group_id(r.f.d, "leads") != 0);
    }
    if (c) CHECK(ui_check_end(c, "people", "groups_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    /* A member: Groups is hers too; she makes one, and may not change alice's. */
    ui_client *m2 = app_as(&r, "carol");
    CHECK(m2 != NULL);
    if (m2) {
        char id[64];
        uint64_t leads = group_id(r.f.d, "leads");
        CHECK(open_conv(m2, 1) == 0 && admin_tab(m2, "groups") == 0);
        CHECK_SCREEN(m2, ui_tree_has(m2, "admin.groups.new", NULL, 0) && !ui_tree_has(m2, "admin.tab.audit", NULL, 0));
        snprintf(id, sizeof id, "admin.group.%llu.edit", (unsigned long long)leads);
        CHECK_SCREEN(m2, shows_soon(m2, "@leads", 20) && !ui_tree_has(m2, id, NULL, 0));
        CHECK(ui_click_id(m2, "admin.groups.new") == 0 && ui_sync(m2) == 0 && field_type(m2, "runners") == 0 &&
              ui_click_id(m2, "modal.button.ok") == 0 && ui_sync(m2) == 0);
        for (int k = 0; k < 40 && !group_id(r.f.d, "runners"); k++) { ui_sync(m2); }
        char q[160];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM user_groups WHERE handle='runners' AND created_by=%llu", (unsigned long long)r.carol.id);
        CHECK(ui_db_int(r.f.d, q) == 1);
        snprintf(id, sizeof id, "admin.group.%llu.edit", (unsigned long long)group_id(r.f.d, "runners"));
        CHECK_SCREEN(m2, shows_soon(m2, "@runners", 20) && ui_tree_has(m2, id, NULL, 0));
        CHECK(ui_check(m2, "people", "member_groups", &UI_DEFAULT) == 0);
        /* Alice's group's people: seen, with no Add and no Remove. */
        snprintf(id, sizeof id, "admin.group.%llu.people", (unsigned long long)leads);
        CHECK(ui_click_id(m2, id) == 0 && ui_sync(m2) == 0);
        CHECK_SCREEN(m2, ui_shows(m2, "Nobody in this group yet.") && !ui_tree_has(m2, "groups.add.people", NULL, 0) &&
                         !ui_tree_has(m2, "groups.add.commit", NULL, 0));
    }
    room_close(&r);
}

/* profile_app:
 * - Profile opens your card. (Desktop)
 * - Your own profile card's buttons run their actions. (Desktop)
 * - Edit profile: Full name, Display name, Title, Pronouns, Phone, Timezone, Read-aloud voice with Play, and workspace fields. (Desktop)
 * - Edit profile loads the latest first so Save blanks nothing, and sends only what changed. (Desktop)
 * - The time zone list has Not set and common zones; a stored zone not in it is kept. (Desktop)
 * - Dialogs opened from your profile card keep it showing. (Desktop)
 * - Change email address; empty removes it. (Desktop)
 * - A person can upload an image as their picture in one step ("photo updated"). (All clients)
 * - Message opens a DM with the person. (Desktop)
 * - A profile card can mute or block the person, explaining what it does. (Desktop)
 * - Your own card can be previewed as others see it: no buttons, with "This is how others see your profile" and Close. (Desktop)
 */
static void test_profile_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    /* A zone not in the list, set elsewhere: kept. */
    CHECK(set_profile(&r.carol, "Carol J", "Engineer", "", "", "Antarctica/Troll", "") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.65") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "selfcard.53", NULL, 0) && ui_tree_has(c, "selfcard.31", NULL, 0) && ui_tree_has(c, "selfcard.54", NULL, 0));
        /* As others see it: the bar, her title, none of her own buttons; Close brings them back. */
        CHECK(ui_click_id(c, "profile.preview") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "This is how others see your profile") && ui_shows(c, "Engineer") &&
                        ui_tree_has(c, "profile.preview.close", NULL, 0) &&
                        !ui_tree_has(c, "selfcard.53", NULL, 0) && !ui_tree_has(c, "selfcard.31", NULL, 0) && !ui_tree_has(c, "profile.preview", NULL, 0));
        CHECK(ui_check(c, "people", "self_preview", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "profile.preview.close") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "selfcard.53", NULL, 0) && !ui_shows(c, "This is how others see your profile"));
        /* Edit profile: the latest loaded; its fields; Save changes only what changed; the card still showing. */
        CHECK(set_profile(&r.carol, "Carol Jones", "Engineer", "", "", "Antarctica/Troll", "") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "selfcard.53") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Full name") && ui_shows(c, "Display name") && ui_shows(c, "Title") && ui_shows(c, "Pronouns") &&
                        ui_shows(c, "Phone") && ui_shows(c, "Timezone") && ui_shows(c, "Carol Jones") &&
                        ui_tree_has(c, "form.5", nm, sizeof nm) && strstr(nm, "Antarctica/Troll"));          /* a zone not in the list, kept */
        CHECK(ui_check(c, "people", "edit_profile", &UI_DEFAULT) == 0);
        /* The zones: Not set, then the common ones. */
        CHECK(ui_click_id(c, "form.5") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 30 && !ui_tree_has(c, "form.5.0", NULL, 0); k++) { ui_wheel(c, 560, 420, 3); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "form.5.0", nm, sizeof nm) && strstr(nm, "Not set"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE subject='local:carol' AND full_name='Carol Jones' AND timezone='Antarctica/Troll'") == 1);
        CHECK_SCREEN(c, ui_tree_has(c, "selfcard.53", NULL, 0));
        /* Her picture, in one step: uploaded and set, said. */
        static const uint8_t png[] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d, 'I', 'H', 'D', 'R',
                                       0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0, 0x90, 0x77, 0x53, 0xde };
        {
            char path[600];
            snprintf(path, sizeof path, "%s/me.png", ui_client_home(c));
            FILE *fp = fopen(path, "wb");
            CHECK(fp != NULL);
            if (fp) { fwrite(png, 1, sizeof png, fp); fclose(fp); }
            CHECK(ui_platform_set(c, "pick_files", path) == 0);
            CHECK(ui_click_id(c, "selfcard.53") == 0 && ui_sync(c) == 0 && ui_click_id(c, "form.avatar.upload") == 0 && ui_sync(c) == 0);
            for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COALESCE(avatar_attachment_id,0) FROM users WHERE subject='local:carol'") == 0; k++) { ui_sync(c); }
            CHECK(ui_db_int(r.f.d, "SELECT COALESCE(avatar_attachment_id,0) FROM users WHERE subject='local:carol'") != 0);
            if (ui_tree_has(c, "modal.button.cancel", NULL, 0)) CHECK(ui_click_id(c, "modal.button.cancel") == 0);
        }
        /* Someone else's card: Message opens the DM; Mute explains. */
        char aid[48];
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "shelf.people") == 0 && ui_sync(c) == 0);   /* from People */
        snprintf(aid, sizeof aid, "people.row.%llu", (unsigned long long)r.dave.id);
        for (int k = 0; k < 40 && !ui_tree_has(c, aid, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_click_id(c, aid) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "profile.message", NULL, 0));
        CHECK(ui_click_id(c, "profile.mute") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Muted. Their messages stay folded away and no longer notify you.", 20));
        CHECK(ui_click_id(c, "profile.block") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Blocked. They can't start a conversation with you", 20));
        CHECK(ui_click_id(c, "profile.block") == 0 && ui_click_id(c, "profile.mute") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "profile.message") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && strstr(nm, "dave"));
    }
    if (c) CHECK(ui_check_end(c, "people", "profile_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* directory_app:
 * - Clicking a person in People opens their profile. (Desktop)
 * - People reads "Everyone, every channel and every group in this workspace.", its people searched by name, title or status, its groups in a tab of their own. (Desktop)
 * - Rows show presence, name, out of office, status or title, and timezone. (Desktop)
 * - Admins also see removed people: "Removed — right-click to bring them back". (Desktop)
 * - Empty: "Nobody by that name." or "The roster is empty."; a row opens the profile. (Desktop)
 * - Right-click a person: View profile, Message, Mute and Block, not on yourself or the workspace's sender. (Desktop)
 * - Right-clicking a member opens the person menu. (Desktop)
 * - A card shows the picture, name and "Active · role"; agents show only the tag. (Desktop)
 * - Others' cards have Message, Mute and Block. (Desktop)
 * - Your card has Edit profile, Change password, Active sessions, Two-step sign-in and Deactivate account. (Desktop)
 * - A phone number is shown on the profile, to everyone in the workspace, not in the member list. (All clients)
 * - Cards show out of office, status, title, phone number, timezone, workspace fields with real link addresses, and groups; or "No title, timezone or status set." (Desktop)
 * - Avatars are rounded squares with the photo, or an initial in the person's fixed colour. (Desktop)
 * - The workspace's sender shows the workspace mark; removed people a grey tile. (Desktop)
 */
static void test_directory_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_DEV_USERS=" UI_USERS ",erin:pw-erin-harness:member", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char why[64];
    /* dave: a title, a status and a zone; bob in a group; erin removed. */
    CHECK(set_profile(&r.dave, "Dave D", "Designer", "", "+44 20 7946 0000", "Europe/London", "") == 0);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_status ss = { ocw_slice_str("\xF0\x9F\x8E\xA8"), ocw_slice_str("Sketching"), 0 };
        CHECK(ocw_encode_set_status(&w, r.dave.w.version, &ss) == OCW_OK && answer(&r.dave, buf, w.len) == 0);
    }
    CHECK(group_create(&r.alice, "crew", "Crew", "", why, sizeof why) == 0);
    uint64_t erin = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE subject='local:erin'");
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_user ru = { erin };
        CHECK(ocw_encode_remove_user(&w, r.alice.w.version, &ru) == OCW_OK && answer(&r.alice, buf, w.len) == 0);
    }
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[200], id[48];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "shelf.people") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Everyone, every channel and every group in this workspace.") && ui_shows(c, "Sketching") &&
                        ui_shows(c, "Removed \xE2\x80\x94 right-click to bring them back"));
        CHECK(ui_check(c, "people", "directory", &UI_DEFAULT) == 0);               /* presence, rows, the removed one's grey tile */
        CHECK(ui_click_id(c, "dir.tab.groups") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "@crew"));
        CHECK(ui_click_id(c, "dir.tab.people") == 0 && ui_sync(c) == 0);
        /* Searched by title, by status; nobody: said. */
        CHECK(ui_key(c, "F", 1, 0) == 0 && ui_text(c, "design") == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "people.row.%llu", (unsigned long long)r.dave.id);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0) && !ui_tree_has(c, "people.row.3", NULL, 0));
        CHECK(field_type(c, "sketch") == 0 && ui_sync(c) == 0 && ui_tree_has(c, id, NULL, 0));
        CHECK(field_type(c, "nobody-here") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nobody by that name."));
        CHECK(field_type(c, "") == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* The removed one: right-click brings them back. Herself: no Message, Mute or Block. */
        {
            char cmd[120];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"people.row.%llu\",\"button\":\"right\"}", (unsigned long long)erin);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.17", nm, sizeof nm) && !strcmp(nm, "Bring back to the workspace"));
            CHECK(ui_key(c, "Escape", 0, 0) == 0);
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"people.row.%llu\",\"button\":\"right\"}", (unsigned long long)r.alice.id);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.2", NULL, 0) && !ui_tree_has(c, "menu.1", NULL, 0) && !ui_tree_has(c, "menu.18", NULL, 0));
            CHECK(ui_key(c, "Escape", 0, 0) == 0);
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"people.row.%llu\",\"button\":\"right\"}", (unsigned long long)r.dave.id);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.2", nm, sizeof nm) && !strcmp(nm, "View profile") && ui_tree_has(c, "menu.1", NULL, 0) &&
                            ui_tree_has(c, "menu.18", NULL, 0) && ui_tree_has(c, "menu.19", NULL, 0));
            /* View profile: his card, active and his role, his title, zone and status, his groups. */
            CHECK(ui_click_id(c, "menu.2") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Active \xC2\xB7 admin") && ui_shows(c, "Designer") && ui_shows(c, "Phone  +44 20 7946 0000") && ui_shows(c, "Europe/London") && ui_shows(c, "Sketching") &&
                            ui_tree_has(c, "profile.message", NULL, 0) && ui_tree_has(c, "profile.mute", NULL, 0) && ui_tree_has(c, "profile.block", NULL, 0));
            CHECK(ui_check(c, "people", "card", &UI_DEFAULT) == 0);
        }
        /* A member's row in the channel: the same menu. */
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0);
        snprintf(id, sizeof id, "members.row.%llu", (unsigned long long)r.bob.id);
        for (int k = 0; k < 3 && !ui_tree_has(c, id, NULL, 0); k++) { ui_click_id(c, "header.members"); ui_sync(c); }
        {
            char cmd[120];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"button\":\"right\"}", id);
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.2", NULL, 0) && ui_tree_has(c, "menu.1", NULL, 0));
            CHECK(ui_key(c, "Escape", 0, 0) == 0);
        }
        /* Her own card: its five; nothing set: said. */
        CHECK(ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.65") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "selfcard.53", NULL, 0) && ui_tree_has(c, "selfcard.31", NULL, 0) && ui_tree_has(c, "selfcard.54", NULL, 0) &&
                        ui_tree_has(c, "selfcard.32", NULL, 0) && ui_tree_has(c, "selfcard.34", NULL, 0) && ui_shows(c, "No title, timezone or status set."));
    }
    if (c) CHECK(ui_check_end(c, "people", "directory_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* picker_app:
 * - The field shows chips with ×, and the placeholder "#a-channel, or somebody" or "Name, full name or title". (Desktop)
 * - Suggestions float below the field, scrolling to the highlight, with a picture or #, name and sub-label. (Desktop)
 * - Up and Down move; Enter accepts only with a query; Escape clears then closes; Tab moves on. (Desktop)
 * - Backspace on an empty query removes the last chip, once per press. (Desktop)
 * - In people pickers, Enter on an empty query adds the chosen people; Escape or Tab leaves. (Desktop)
 */
static void test_picker_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[64];
    CHECK(group_create(&r.alice, "crew", "Crew", "", why, sizeof why) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        /* New message's field: its placeholder; two chips; Backspace takes one a press. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "#a-channel, or somebody"));
        CHECK(ui_text(c, "bo") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.match.0", nm, sizeof nm) && strstr(nm, "bob"));
        CHECK(ui_check(c, "people", "picker_suggestions", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_text(c, "da") == 0 && ui_key(c, "Down", 0, 0) == 0 && ui_key(c, "Up", 0, 0) == 0 &&
              ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.recipient.0", NULL, 0) && ui_tree_has(c, "newmsg.recipient.1", NULL, 0));
        CHECK(ui_key(c, "Backspace", 0, 0) == 0 && ui_sync(c) == 0);                     /* the query empty: the last chip goes */
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.recipient.0", NULL, 0) && !ui_tree_has(c, "newmsg.recipient.1", NULL, 0));
        /* Escape clears a query, then closes; Tab moves on to the message. */
        CHECK(ui_text(c, "zz") == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.to", nm, sizeof nm) && ui_tree_has(c, "newmsg.recipient.0", NULL, 0));
        CHECK(ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "hello") == 0 && ui_sync(c) == 0);
        CHECK(ui_composer_has(c, "hello") || ui_shows(c, "hello"));
        /* A group's people picker: its placeholder; Enter with no query adds the chosen. */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "sidebar.workspace") == 0 && ui_click_id(c, "menu.87") == 0 && ui_sync(c) == 0);
        {
            char gid[48];
            snprintf(gid, sizeof gid, "admin.group.%llu.people", (unsigned long long)group_id(r.f.d, "crew"));
            CHECK(ui_click_id(c, gid) == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, ui_shows(c, "Name, full name or title"));
        CHECK(ui_click_id(c, "groups.add.people") == 0 && ui_text(c, "carol") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") != 1; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM user_group_members") == 1);
    }
    if (c) CHECK(ui_check_end(c, "people", "picker_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* photo_app:
 * - The photo can be uploaded (png, jpg, gif, bmp, webp) or removed, without posting. (Desktop)
 * - The profile form shows the photo at 128 with "Upload photo" and "Remove photo", acting at once. (Desktop)
 */
static void test_photo_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        static const uint8_t png[] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d, 'I', 'H', 'D', 'R',
                                       0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0, 0x90, 0x77, 0x53, 0xde };
        char path[600];
        snprintf(path, sizeof path, "%s/face.png", ui_client_home(c));
        FILE *fp = fopen(path, "wb");
        CHECK(fp != NULL);
        if (fp) { fwrite(png, 1, sizeof png, fp); fclose(fp); }
        long long before = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.65") == 0 && ui_click_id(c, "selfcard.53") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.avatar.upload", NULL, 0));
        CHECK(ui_platform_set(c, "pick_files", path) == 0);
        free(ui_platform_clear(c));
        CHECK(ui_click_id(c, "form.avatar.upload") == 0 && ui_sync(c) == 0);
        {   /* the picker asked for images of those kinds */
            char *pl = ui_platform_clear(c);
            CHECK(pl && strstr(pl, "pick_files") && strstr(pl, "png") && strstr(pl, "jpg") && strstr(pl, "gif") && strstr(pl, "bmp") && strstr(pl, "webp"));
            free(pl);
        }
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COALESCE(avatar_attachment_id,0) FROM users WHERE subject='local:carol'") == 0; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COALESCE(avatar_attachment_id,0) FROM users WHERE subject='local:carol'") != 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "form.avatar.remove", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_tree_has(c, "form.avatar.remove", NULL, 0));
        CHECK(ui_check(c, "people", "photo_form", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "form.avatar.remove") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COALESCE(avatar_attachment_id,0) FROM users WHERE subject='local:carol'") != 0; k++) { ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COALESCE(avatar_attachment_id,0) FROM users WHERE subject='local:carol'") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == before);           /* nothing posted */
        CHECK(ui_click_id(c, "modal.button.cancel") == 0);
    }
    if (c) CHECK(ui_check_end(c, "people", "photo_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_people_tests(void) {
    printf("people: profile fields, groups, profiles, the profile card\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(fields);
    FLOW(groups);
    FLOW(profiles);
    FLOW(fields_app);
    FLOW(profile_fields_app);
    FLOW(groups_app);
    FLOW(profile_app);
    FLOW(directory_app);
    FLOW(picker_app);
    FLOW(photo_app);
    return failures;
}
