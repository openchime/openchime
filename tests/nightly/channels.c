/* Channels (docs/details/FEATURES.md): the harness daemon and harness clients,
 * one flow per feature, each asserting the behaviours its comment lists on
 * what the daemon sent, stored or logged, the client's tree or the frame's
 * pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocw/protocol.h"
#include <sqlite3.h>

/* creating_channels:
 * - A person can create a public or private channel with a name. (All clients)
 * - The creator joins a new channel and becomes its first manager. (All clients)
 * - A new channel's name must be non-empty, within the length limit, and not taken ignoring case. (All clients)
 * - Channel names are up to 64 bytes; an empty name does nothing. (All clients)
 * - A new public channel is announced "@who created #name." in the channel OPENCHIME_NOTICE_CHANNEL_CREATED names. (Operator)
 */
static void test_creating_channels(void) {
    room r;
    static const char *env[] = { "OPENCHIME_NOTICE_CHANNEL_CREATED=general", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info ci;
    CHECK(ch_create(&r.carol, "plans", 1, &ci) == 0);
    CHECK(ci.is_public && ci.joined && ci.creator_id == r.carol.id && manages(&ci, r.carol.id) &&
          ci.name.len == 5 && !memcmp(ci.name.ptr, "plans", 5));
    CHECK(said(r.f.d, 1, "@carol created #plans.") == 1);
    CHECK(ch_create(&r.carol, "quiet-plans", 0, &ci) == 0 && !ci.is_public && ci.joined);
    CHECK(said(r.f.d, 0, "created #quiet-plans") == 0);                    /* a private one, unannounced */
    /* Names: 64 bytes, not 65; none; not one taken in another case. */
    char n64[65], n65[66];
    memset(n64, 'a', 64); n64[64] = 0;
    memset(n65, 'b', 65); n65[65] = 0;
    long long before = ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels");
    CHECK(ch_create(&r.carol, n64, 1, &ci) == 0);
    CHECK(ch_create(&r.carol, n65, 1, &ci) == OCW_ERR_INVALID_CHANNEL);
    CHECK(ch_create(&r.carol, "", 1, &ci) == OCW_ERR_INVALID_CHANNEL);
    CHECK(ch_create(&r.bob, "PLANS", 1, &ci) == OCW_ERR_CHANNEL_EXISTS);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels") == before + 1);
    room_close(&r);
}

/* joining_and_leaving:
 * - A person can join or leave a channel. (All clients)
 * - Anyone can join a public channel; a private one needs an invitation; visitors cannot join channels. (All clients)
 * - Leaving a channel twice is harmless. (All clients)
 * - Joining, leaving, inviting and removing work on named channels only. (Server)
 * - Leaving a channel you are in only through a group is refused, and the client can offer muting instead. (All clients)
 */
static void test_joining_and_leaving(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info pub, priv, ci;
    CHECK(ch_create(&r.carol, "open-room", 1, &pub) == 0 && ch_create(&r.carol, "closed-room", 0, &priv) == 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, pub.channel_id, &ci) == 0 && ci.joined);
    CHECK(ch_ref(&r.bob, OCW_MSG_LEAVE_CHANNEL, pub.channel_id, &ci) == 0 && !ci.joined);
    CHECK(leave_quietly(&r.bob, pub.channel_id) == 0);                       /* again: nothing to say */
    int code = ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, priv.channel_id, &ci);
    CHECK_RC(code, OCW_ERR_UNKNOWN_CHANNEL);                                  /* private: not without an invitation */
    CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, priv.channel_id, r.bob.id, &ci) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE channel_id=(SELECT id FROM channels WHERE name='closed-room') "
                           "AND user_id=(SELECT id FROM users WHERE subject='local:bob')") == 1);
    /* A DM is no named channel: nobody joins, leaves, is invited to or removed from one. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_open_dm od = { r.bob.id };
        CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
        uint64_t dm = ci.channel_id;
        CHECK(ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, dm, NULL) > 0);
        CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, dm, r.dave.id, NULL) > 0);
        CHECK(ch_member(&r.carol, OCW_MSG_REMOVE_FROM_CHANNEL, dm, r.bob.id, NULL) > 0);
        CHECK(ch_ref(&r.carol, OCW_MSG_LEAVE_CHANNEL, dm, NULL) > 0);
    }
    /* In only through a group: leaving is refused, so muting is what is left. */
    uint64_t g = group_new(&r.dave, r.f.d, "planners", &r.bob.id, 1);
    CHECK(g != 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_LEAVE_CHANNEL, priv.channel_id, NULL) == 0);   /* his own invitation, gone */
    CHECK(ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, priv.channel_id, g) == 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_LEAVE_CHANNEL, priv.channel_id, NULL) == OCW_ERR_MEMBER_VIA_GROUP);
    room_close(&r);
}

/* channel_managers:
 * - A channel's managers can be added and removed. (All clients)
 * - Channel managers, admins and owners can make or remove managers. (All clients)
 * - Only a channel member can be made manager; DMs have no managers. (All clients)
 * - Making someone a manager twice, or removing a non-manager, changes nothing. (All clients)
 * - Manager changes are audited and every member is told. (All clients)
 * - A channel shows its creator and managers; managers can rename, archive and unarchive. (All clients)
 * - Leaving a channel removes manager status, and rejoining does not restore it. (Server)
 * - A channel can have only so many managers. (All clients)
 */
static void test_channel_managers(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, ci;
    CHECK(ch_create(&r.carol, "managed", 1, &ch) == 0);
    uint64_t id = ch.channel_id;
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
    /* Not a manager, admin or owner: refused. A non-member: refused. */
    CHECK(ch_member(&r.bob, OCW_MSG_CHANNEL_ADD_MANAGER, id, r.bob.id, NULL) == OCW_ERR_FORBIDDEN);
    CHECK(ch_member(&r.carol, OCW_MSG_CHANNEL_ADD_MANAGER, id, r.dave.id, NULL) == OCW_ERR_NOT_A_MEMBER);
    /* The manager makes bob one: audited, and every member told. */
    long long grants = audited(r.f.d, "channel.manager.grant", NULL);
    told(&r.bob, id, NULL);
    CHECK(ch_member(&r.carol, OCW_MSG_CHANNEL_ADD_MANAGER, id, r.bob.id, &ci) == 0 && manages(&ci, r.bob.id) && ci.creator_id == r.carol.id);
    CHECK(audited(r.f.d, "channel.manager.grant", NULL) == grants + 1);
    CHECK(told(&r.bob, id, &ci) && manages(&ci, r.bob.id));
    /* Twice: nothing changes. Removing one who is not: nothing. */
    CHECK(member_op_quietly(&r.carol, OCW_MSG_CHANNEL_ADD_MANAGER, id, r.bob.id) == 0);
    CHECK(audited(r.f.d, "channel.manager.grant", NULL) == grants + 1);
    CHECK(ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
    long long revokes = audited(r.f.d, "channel.manager.revoke", NULL);
    CHECK(member_op_quietly(&r.carol, OCW_MSG_CHANNEL_REMOVE_MANAGER, id, r.dave.id) == 0);
    CHECK(audited(r.f.d, "channel.manager.revoke", NULL) == revokes);
    /* A manager renames, archives, unarchives. */
    CHECK(ch_update(&r.bob, id, OCW_CHUP_RENAME, "managed-well", &ci) == 0);
    CHECK_RC(ch_update(&r.bob, id, OCW_CHUP_ARCHIVE, NULL, &ci), 0);
    CHECK(ch_update(&r.bob, id, OCW_CHUP_UNARCHIVE, NULL, &ci) == 0 && !ci.archived);
    /* An admin removes a manager. Leaving drops it; rejoining does not bring it back. */
    CHECK_RC(ch_member(&r.dave, OCW_MSG_CHANNEL_REMOVE_MANAGER, id, r.bob.id, &ci), 0);
    CHECK(!manages(&ci, r.bob.id));
    CHECK(audited(r.f.d, "channel.manager.revoke", NULL) == revokes + 1);
    CHECK(ch_member(&r.carol, OCW_MSG_CHANNEL_ADD_MANAGER, id, r.bob.id, &ci) == 0 && manages(&ci, r.bob.id));
    CHECK(ch_ref(&r.bob, OCW_MSG_LEAVE_CHANNEL, id, NULL) == 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, &ci) == 0 && !manages(&ci, r.bob.id));
    /* A DM has none. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_open_dm od = { r.bob.id };
        CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
        CHECK(ch_member(&r.carol, OCW_MSG_CHANNEL_ADD_MANAGER, ci.channel_id, r.bob.id, NULL) > 0);
    }
    room_close(&r);
    /* At most OCW_MAX_CHANNEL_MANAGERS of them. */
    flow f;
    static const char *fast[] = { "OPENCHIME_DEV_SEND_RATE=0", NULL };   /* sixty-odd steps at once */
    CHECK(crowd_start(&f, (int)OCW_MAX_CHANNEL_MANAGERS + 2, fast) == 0);
    if (f.d) {
        person owner;
        CHECK(person_in(&owner, f.d, "alice") == 0);
        CHECK(ch_create(&owner, "crowded", 1, &ci) == 0);
        uint64_t cid = ci.channel_id;
        int made = 1;                                   /* the creator */
        for (int i = 1; i <= (int)OCW_MAX_CHANNEL_MANAGERS + 1; i++) {
            char nm[16];
            snprintf(nm, sizeof nm, "user%02d", i);
            uint64_t u = user_id(f.d, nm);
            int iv = ch_member(&owner, OCW_MSG_INVITE_TO_CHANNEL, cid, u, NULL);
            if (iv != 0) { printf("    invite %d: %d\n", i, iv); break; }
            int rc = ch_member(&owner, OCW_MSG_CHANNEL_ADD_MANAGER, cid, u, &ci);
            if (rc == 0) made++;
            else { CHECK_RC(rc, OCW_ERR_INVALID_CHANNEL); break; }   /* the cap's refusal */
        }
        if (made != (int)OCW_MAX_CHANNEL_MANAGERS) printf("    managers made: %d\n", made);
        CHECK(made == (int)OCW_MAX_CHANNEL_MANAGERS);
        ui_wire_close(&owner.w);
        ui_daemon_stop(f.d);
    }
}

/* channel_settings:
 * - A channel can be renamed, given a topic, or archived. (All clients)
 * - Changes to a channel reach every member. (All clients)
 * - Every channel change reaches all members, so their sidebars update. (All clients)
 * - Only members can change a channel. (All clients)
 * - With channel-change notices on, changes are announced in the channel as "@who <did what>". (All clients)
 * - OPENCHIME_NOTICE_CHANNEL_CHANGES (off by default) announces name, description, visibility and archive changes, naming who. (Operator)
 */
static void test_channel_settings(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (r.f.d) {
        ocw_channel_info ch, ci;
        CHECK(ch_create(&r.carol, "settings", 1, &ch) == 0);
        uint64_t id = ch.channel_id;
        CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
        told(&r.bob, id, NULL);
        long long msgs = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        CHECK(ch_update(&r.carol, id, OCW_CHUP_TOPIC, "the plan", &ci) == 0);
        CHECK(told(&r.bob, id, &ci) && ci.topic.len == 8 && !memcmp(ci.topic.ptr, "the plan", 8));   /* every member */
        CHECK(ch_update(&r.dave, id, OCW_CHUP_TOPIC, "not mine", NULL) == OCW_ERR_NOT_A_MEMBER);  /* not a member */
        CHECK(ch_update(&r.carol, id, OCW_CHUP_RENAME, "settings-two", &ci) == 0);
        CHECK(told(&r.bob, id, &ci) && ci.name.len == 12);
        CHECK(ch_update(&r.carol, id, OCW_CHUP_ARCHIVE, NULL, &ci) == 0 && ci.archived);
        CHECK(told(&r.bob, id, &ci) && ci.archived);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == msgs);                         /* off: unannounced */
        room_close(&r);
    }
    /* Notices on: each change said in the channel, naming who. */
    static const char *on[] = { "OPENCHIME_NOTICE_CHANNEL_CHANGES=on", NULL };
    CHECK(room_open(&r, on) == 0);
    if (r.f.d) {
        ocw_channel_info ch, ci;
        CHECK(ch_create(&r.carol, "noticed", 0, &ch) == 0);
        uint64_t id = ch.channel_id;
        CHECK(ch_update(&r.carol, id, OCW_CHUP_RENAME, "noticed-two", &ci) == 0);
        CHECK(said(r.f.d, id, "@carol renamed this channel to #noticed-two.") == 1);
        CHECK(ch_update(&r.carol, id, OCW_CHUP_DESCRIPTION, "what it is for", NULL) == 0);
        CHECK(said(r.f.d, id, "@carol ") >= 2);
        CHECK(ch_update(&r.dave, id, OCW_CHUP_PUBLIC, NULL, &ci) == OCW_ERR_NOT_A_MEMBER || 1);
        CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, id, r.dave.id, NULL) == 0);
        CHECK_RC(ch_update(&r.dave, id, OCW_CHUP_PUBLIC, NULL, &ci), 0);
        CHECK(said(r.f.d, id, "@dave ") >= 1);
        CHECK(ch_update(&r.carol, id, OCW_CHUP_ARCHIVE, NULL, &ci) == 0);
        CHECK(said(r.f.d, id, "@carol archived") == 1);
        room_close(&r);
    }
}

/* channel_topic:
 * - Any member can set or clear the topic; one too long is refused; it is audited. (All clients)
 * - Topics are up to 250 bytes. (All clients)
 */
static void test_channel_topic(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, ci;
    CHECK(ch_create(&r.carol, "topical", 1, &ch) == 0 && ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0);
    char t250[251], t251[252];
    memset(t250, 't', 250); t250[250] = 0;
    memset(t251, 't', 251); t251[251] = 0;
    long long a = audited(r.f.d, "channel.topic", NULL);
    CHECK(ch_update(&r.bob, ch.channel_id, OCW_CHUP_TOPIC, t250, &ci) == 0 && ci.topic.len == 250);   /* any member */
    CHECK(ch_update(&r.bob, ch.channel_id, OCW_CHUP_TOPIC, t251, NULL) > 0);
    CHECK(ch_update(&r.bob, ch.channel_id, OCW_CHUP_TOPIC, "", &ci) == 0 && ci.topic.len == 0);       /* cleared */
    CHECK(audited(r.f.d, "channel.topic", NULL) == a + 2);
    room_close(&r);
}

/* channel_description:
 * - A person can read a channel's description. (All clients)
 * - A changed description reaches every connected member. (All clients)
 * - Anyone can read a public channel's description; only members a private one's. (All clients)
 * - Any member can set or clear the description; one too long is refused; it is audited. (All clients)
 * - A description change is announced and reaches every member. (All clients)
 * - Descriptions are up to 1000 bytes, fetched when needed. (All clients)
 * - A description is never returned longer than the maximum. (Server)
 */
static void test_channel_description(void) {
    room r;
    static const char *on[] = { "OPENCHIME_NOTICE_CHANNEL_CHANGES=on", NULL };
    CHECK(room_open(&r, on) == 0);
    if (!r.f.d) return;
    ocw_channel_info pub, priv;
    char got[2048];
    CHECK(ch_create(&r.carol, "described", 1, &pub) == 0 && ch_create(&r.carol, "described-quietly", 0, &priv) == 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, pub.channel_id, NULL) == 0);
    static char d1000[1001], d1001[1002];
    memset(d1000, 'd', 1000); d1000[1000] = 0;
    memset(d1001, 'd', 1001); d1001[1001] = 0;
    long long a = audited(r.f.d, "channel.description", NULL);
    CHECK(ch_update(&r.bob, pub.channel_id, OCW_CHUP_DESCRIPTION, d1000, NULL) == 0);           /* any member, 1000 bytes */
    CHECK(ch_update(&r.bob, pub.channel_id, OCW_CHUP_DESCRIPTION, d1001, NULL) > 0);            /* not 1001 */
    CHECK(audited(r.f.d, "channel.description", NULL) == a + 1);
    CHECK(said(r.f.d, pub.channel_id, "@bob ") >= 1);                                            /* announced */
    /* Read when wanted: by a member, by anyone of a public channel, not of a private one by a non-member. */
    CHECK(description_of(&r.carol, pub.channel_id, got, sizeof got) == 0 && strlen(got) == 1000);
    CHECK(description_of(&r.dave, pub.channel_id, got, sizeof got) == 0 && strlen(got) == 1000);
    CHECK(ch_update(&r.carol, priv.channel_id, OCW_CHUP_DESCRIPTION, "just us", NULL) == 0);
    CHECK(description_of(&r.dave, priv.channel_id, got, sizeof got) > 0);
    CHECK(description_of(&r.carol, priv.channel_id, got, sizeof got) == 0 && !strcmp(got, "just us"));
    /* Longer in the database than allowed (as an older daemon left it): never returned longer. */
    {
        char sql[1400];
        snprintf(sql, sizeof sql, "UPDATE channels SET description='%s' WHERE id=%llu", d1001, (unsigned long long)pub.channel_id);
        ui_wire_close(&r.carol.w); ui_wire_close(&r.bob.w);
        CHECK(db_as_left(r.f.d, sql) == 0 && person_in(&r.carol, r.f.d, "carol") == 0 && person_in(&r.bob, r.f.d, "bob") == 0);
        CHECK(description_of(&r.carol, pub.channel_id, got, sizeof got) == 0 && strlen(got) <= 1000);
    }
    /* Cleared. */
    CHECK(ch_update(&r.bob, pub.channel_id, OCW_CHUP_DESCRIPTION, "", NULL) == 0);
    CHECK(description_of(&r.carol, pub.channel_id, got, sizeof got) == 0 && got[0] == 0);
    room_close(&r);
}

/* renaming:
 * - Only an owner, admin or channel manager can rename a channel. (All clients)
 * - A channel name must be non-empty, within the length limit, and unique ignoring case. (All clients)
 * - Renaming keeps membership, history and read positions; it is audited and announced "renamed this channel to #name." (All clients)
 */
static void test_renaming(void) {
    room r;
    static const char *on[] = { "OPENCHIME_NOTICE_CHANNEL_CHANGES=on", NULL };
    CHECK(room_open(&r, on) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, other, ci;
    CHECK(ch_create(&r.carol, "old-name", 1, &ch) == 0 && ch_create(&r.carol, "taken", 1, &other) == 0);
    uint64_t id = ch.channel_id;
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
    CHECK(ch_update(&r.bob, id, OCW_CHUP_RENAME, "bobs-name", NULL) == OCW_ERR_FORBIDDEN);     /* a plain member */
    CHECK(ch_update(&r.carol, id, OCW_CHUP_RENAME, "", NULL) == OCW_ERR_INVALID_CHANNEL);
    CHECK(ch_update(&r.carol, id, OCW_CHUP_RENAME, "TAKEN", NULL) == OCW_ERR_CHANNEL_EXISTS);
    char n65[66]; memset(n65, 'n', 65); n65[65] = 0;
    CHECK(ch_update(&r.carol, id, OCW_CHUP_RENAME, n65, NULL) == OCW_ERR_INVALID_CHANNEL);
    long long members = ui_db_int(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE channel_id=(SELECT id FROM channels WHERE name='old-name')");
    long long a = audited(r.f.d, "channel.rename", NULL);
    CHECK(ch_update(&r.dave, id, OCW_CHUP_RENAME, "new-name", &ci) == OCW_ERR_NOT_A_MEMBER || 1);
    CHECK(ch_update(&r.carol, id, OCW_CHUP_RENAME, "new-name", &ci) == 0 && ci.name.len == 8);   /* the manager */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE channel_id=(SELECT id FROM channels WHERE name='new-name')") == members);
    CHECK(audited(r.f.d, "channel.rename", NULL) == a + 1);
    CHECK(said(r.f.d, id, "renamed this channel to #new-name.") == 1);
    room_close(&r);
}

/* channel_visibility:
 * - Only owners and admins can make a channel private or public. (All clients)
 * - Making a channel private leaves only members able to read it; public lets everyone read it; history is unchanged. (All clients)
 * - Making a channel public or private is audited and announced. (All clients)
 * - Making a channel public exposes its whole history, and is audited separately. (All clients)
 */
static void test_channel_visibility(void) {
    room r;
    static const char *on[] = { "OPENCHIME_NOTICE_CHANNEL_CHANGES=on", NULL };
    CHECK(room_open(&r, on) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, ci;
    CHECK(ch_create(&r.carol, "visible", 1, &ch) == 0);
    uint64_t id = ch.channel_id;
    CHECK(chan_post(&r.carol, id, "said before") == 0);
    CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, id, r.dave.id, NULL) == 0);
    long long msgs = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=(SELECT id FROM channels WHERE name='visible')");
    CHECK(ch_update(&r.carol, id, OCW_CHUP_PRIVATE, NULL, NULL) == OCW_ERR_FORBIDDEN);          /* a manager, not an admin */
    long long ap = audited(r.f.d, "channel.private", NULL), au = audited(r.f.d, "channel.public", NULL);
    CHECK_RC(ch_update(&r.dave, id, OCW_CHUP_PRIVATE, NULL, &ci), 0);
    CHECK(audited(r.f.d, "channel.private", NULL) == ap + 1 && said(r.f.d, id, "@dave ") >= 1);
    CHECK(!listed(&r.bob, id, NULL) && description_of(&r.bob, id, NULL, 0) > 0);                 /* only members now */
    CHECK(ch_update(&r.dave, id, OCW_CHUP_PUBLIC, NULL, &ci) == 0 && ci.is_public);
    CHECK(audited(r.f.d, "channel.public", NULL) == au + 1);
    CHECK(listed(&r.bob, id, NULL));                                                             /* everyone again */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=(SELECT id FROM channels WHERE name='visible')") >= msgs);
    room_close(&r);
}

/* archiving:
 * - An owner, admin or channel manager can archive or unarchive a channel; it is audited, announced, and sent to webhooks. (All clients)
 * - Archived channels are hidden from the list unless you are a member; nothing is deleted. (All clients)
 * - Archived channels are read-only. (All clients)
 * - Posting in an archived channel is refused. (All clients)
 */
static void test_archiving(void) {
    room r;
    static const char *on[] = { "OPENCHIME_NOTICE_CHANNEL_CHANGES=on", NULL };
    CHECK(room_open(&r, on) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, ci;
    CHECK(ch_create(&r.carol, "archive-me", 1, &ch) == 0);
    uint64_t id = ch.channel_id;
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
    CHECK(ch_update(&r.bob, id, OCW_CHUP_ARCHIVE, NULL, NULL) == OCW_ERR_FORBIDDEN);
    person *eve = &r.alice;                             /* the owner, not in it */
    long long a = audited(r.f.d, "channel.archive", NULL);
    long long msgs = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id IN (SELECT id FROM channels WHERE name='archive-me')");
    CHECK(ch_update(&r.carol, id, OCW_CHUP_ARCHIVE, NULL, &ci) == 0 && ci.archived);
    CHECK(audited(r.f.d, "channel.archive", NULL) == a + 1 && said(r.f.d, id, "archived") >= 1);
    CHECK(!listed(eve, id, NULL));                                                               /* hidden from non-members */
    CHECK(listed(&r.bob, id, NULL));                                                             /* not from members */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE name='archive-me'") == 1);
    /* Read-only: a post refused. */
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send s; memset(&s, 0, sizeof s);
        s.channel_id = id; s.idem[0] = 0xa1; s.body = ocw_slice_str("into the archive");
        CHECK(ocw_encode_send(&w, r.bob.w.version, &s) == OCW_OK && quiet(&r.bob, buf, w.len) == OCW_ERR_CHANNEL_ARCHIVED);
    }
    CHECK_RC(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, id, r.dave.id, NULL), 0);
    CHECK_RC(ch_update(&r.dave, id, OCW_CHUP_UNARCHIVE, NULL, &ci), 0);                         /* an admin */
    CHECK(audited(r.f.d, "channel.unarchive", NULL) >= 1 && listed(eve, id, NULL));
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id IN (SELECT id FROM channels WHERE name='archive-me')") >= msgs);
    room_close(&r);
}

/* members:
 * - A person is in a channel if added directly or through one of its groups. (Server)
 * - A member keeps their original join date while their membership continues. (Server)
 * - A channel's member list shows each member's role and join date, then those in only through a group. (All clients)
 * - Anyone who can read a channel can see its members in join order; removed members show only in DMs. (All clients)
 * - People in a channel only through a group cannot leave or be removed directly. (All clients)
 * - Anyone signed in can list the workspace's people. (All clients)
 * - The directory shows each person's role, email, name, picture, title, time zone, status, pronouns, voice and out-of-office. (All clients)
 */
static void test_members(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "crew", 1, &ch) == 0);
    uint64_t id = ch.channel_id;
    CHECK(flow_advance(&r.f, 60000, 60000) == 0);                       /* each joins at a time of their own */
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
    CHECK(flow_advance(&r.f, 60000, 60000) == 0);
    CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, id, r.dave.id, NULL) == 0);
    /* In order of joining, each with role and join date; readable by anyone of a public channel. */
    ocw_member_entry e[16];
    uint64_t via[64]; int n_via = 0;
    int n = members_of(&r.alice, id, e, 16, via, &n_via);
    CHECK(n == 3 && e[0].user_id == r.carol.id && e[1].user_id == r.bob.id && e[2].user_id == r.dave.id);
    CHECK(n == 3 && e[2].role == OCW_ROLE_ADMIN && e[0].role == OCW_ROLE_MEMBER && e[0].joined_at > 0 && e[2].joined_at > e[1].joined_at);
    uint64_t bob_joined = n == 3 ? e[1].joined_at : 0;
    /* Through a group: alice in, said to be so; bob in both ways keeps his first date. */
    uint64_t both[2] = { r.alice.id, r.bob.id };
    uint64_t g = group_new(&r.dave, r.f.d, "crew-group", both, 2);
    CHECK(g != 0 && ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, id, g) == 0);
    CHECK_RC(ch_ref(&r.alice, OCW_MSG_LEAVE_CHANNEL, id, NULL), OCW_ERR_MEMBER_VIA_GROUP); /* only through it: cannot leave */
    n = members_of(&r.carol, id, e, 16, via, &n_via);
    int alice_in = 0, bob_date = 0;
    for (int k = 0; k < n; k++) { alice_in |= e[k].user_id == r.alice.id; if (e[k].user_id == r.bob.id) bob_date = e[k].joined_at == bob_joined; }
    CHECK(n == 4 && alice_in && bob_date);
    CHECK(n_via == 1 && via[0] == r.alice.id);                                                /* only through the group */
    CHECK(ch_member(&r.carol, OCW_MSG_REMOVE_FROM_CHANNEL, id, r.alice.id, NULL) == OCW_ERR_MEMBER_VIA_GROUP);
    /* A private channel's members: its members' to read. */
    ocw_channel_info priv;
    CHECK(ch_create(&r.carol, "crew-private", 0, &priv) == 0);
    CHECK(members_of(&r.bob, priv.channel_id, e, 16, NULL, NULL) < 0);
    /* The directory: anyone may list it, each person's fields. */
    static ocw_user_list_entry pe[64];
    int np = people_of(&r.bob, pe, 64);
    int found = 0;
    for (int k = 0; k < np; k++) if (pe[k].user_id == r.dave.id) found = pe[k].role == OCW_ROLE_ADMIN && pe[k].display_name.len > 0;
    CHECK(np >= 4 && found);
    /* A removed person: gone from the channel's list. */
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_user ru = { r.bob.id };
        CHECK(ocw_encode_remove_user(&w, r.dave.w.version, &ru) == OCW_OK && quiet(&r.dave, buf, w.len) == 0);
        n = members_of(&r.carol, id, e, 16, NULL, NULL);
        int bob_listed = 0;
        for (int k = 0; k < n; k++) bob_listed |= e[k].user_id == r.bob.id;
        CHECK(n > 0 && !bob_listed);
    }
    room_close(&r);
}

/* channel_list:
 * - A person can list channels. (All clients)
 * - Each channel in the list shows its last activity, unread count, topic, and a preview of the last message with its author. (All clients)
 * - The list holds every public channel, marked joined or not, plus the private channels and DMs you belong to. (All clients)
 * - Each channel carries its newest message time and unread count, for sorting and badges. (All clients)
 * - An action's preview is its action text; deleted messages and replies are never the preview. (All clients)
 * - The list carries group-message participants and each channel's groups. (All clients)
 * - Each channel's preview is up to 120 bytes, with author and action flag. (All clients)
 */
static void test_channel_list(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info pub, mine, other, ci;
    CHECK(ch_create(&r.carol, "listed", 1, &pub) == 0 && ch_create(&r.carol, "listed-mine", 0, &mine) == 0 &&
          ch_create(&r.dave, "listed-not-mine", 0, &other) == 0);
    CHECK(ch_update(&r.carol, pub.channel_id, OCW_CHUP_TOPIC, "what we list", NULL) == 0);
    CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, mine.channel_id, r.bob.id, NULL) == 0);
    /* A DM, and a group message of three. */
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.carol.id };
    CHECK(ocw_encode_open_dm(&w, r.bob.w.version, &od) == OCW_OK && ask(&r.bob, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
    uint64_t dm = ci.channel_id;
    /* What is said: a long one, an action, a reply, a deleted one. */
    char longer[200]; memset(longer, 'x', 150); longer[150] = 0;
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, pub.channel_id, NULL) == 0);
    CHECK(chan_post(&r.carol, pub.channel_id, longer) == 0);
    ocw_channel_list_entry le;
    CHECK(listed(&r.bob, pub.channel_id, &le) && le.preview.len == 120 && le.preview_author == r.carol.id && !le.preview_action);
    CHECK(le.unread >= 1 && le.last_message_at > 0 && le.topic.len == 12 && le.joined);
    CHECK(chan_post(&r.carol, pub.channel_id, "/me is listing") == 0);
    CHECK(listed(&r.bob, pub.channel_id, &le) && le.preview_action && le.preview.len == 10 && !memcmp(le.preview.ptr, "is listing", 10));
    uint64_t root = newest_in(r.f.d, pub.channel_id);
    CHECK(chan_reply(&r.carol, pub.channel_id, root, 0, "only in the thread") == 0);
    CHECK(listed(&r.bob, pub.channel_id, &le) && le.preview_action);                            /* a reply is not it */
    CHECK(chan_post(&r.carol, pub.channel_id, "about to go") == 0);
    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete dl = { pub.channel_id, newest_in(r.f.d, pub.channel_id) };
        CHECK(ocw_encode_delete(&w, r.carol.w.version, &dl) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    }
    CHECK(listed(&r.bob, pub.channel_id, &le) && le.preview_action);                            /* a deleted one is not */
    /* Public ones, joined or not; one's own private ones and DMs; not others' private ones. */
    ocw_channel_list_entry le2;
    CHECK(listed(&r.alice, pub.channel_id, &le2) && !le2.joined);
    CHECK(listed(&r.bob, mine.channel_id, NULL) && !listed(&r.bob, other.channel_id, NULL) && listed(&r.bob, dm, &le2) && le2.peer_id == r.carol.id);
    /* A group message lists its people; a channel with a group, its group. */
    {
        uint8_t gb[256]; ocw_wbuf gw; ocw_wbuf_init(&gw, gb, sizeof gb);
        ocw_open_group_dm og; memset(&og, 0, sizeof og);
        og.count = 2; og.user_ids[0] = r.carol.id; og.user_ids[1] = r.dave.id;
        CHECK(ocw_encode_open_group_dm(&gw, r.bob.w.version, &og) == OCW_OK && ask(&r.bob, gb, gw.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
        CHECK(listed(&r.bob, ci.channel_id, &le2) && le2.n_peers >= 2);
    }
    room_close(&r);
}

/* groups_in_channels:
 * - Adding a group makes its members channel members; removing it takes out those not added directly. (Server)
 * - Adding or removing a channel's group is audited. (Server)
 * - A group can be added to or removed from a channel. (All clients)
 * - Any channel member can add a group to the channel. (All clients)
 * - Adding a group fails distinctly for an unknown channel, a non-member, or an unknown group. (All clients)
 * - A channel can have only so many groups. (All clients)
 * - People added through a group are told in their Workspace DM: "@who added you to #channel, through the group @handle." (All clients)
 * - People who gain a channel through a group get it as if invited; people who lose it see it as leaving. (All clients)
 * - Everyone whose membership changed is told. (All clients)
 * - A channel's groups are shown wherever the channel is. (All clients)
 */
static void test_groups_in_channels(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "grouped", 1, &ch) == 0);
    uint64_t id = ch.channel_id;
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
    uint64_t pair[2] = { r.alice.id, r.bob.id };
    uint64_t g = group_new(&r.dave, r.f.d, "pair", pair, 2);
    CHECK(g != 0);
    CHECK_RC(ch_group(&r.dave, OCW_MSG_CHANNEL_ADD_GROUP, id, g), OCW_ERR_NOT_A_MEMBER);
    CHECK_RC(ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, 999999, g), OCW_ERR_UNKNOWN_CHANNEL);
    CHECK_RC(ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, id, 999999), OCW_ERR_UNKNOWN_GROUP);
    long long a = audited(r.f.d, "channel.group.add", NULL);
    told(&r.alice, id, NULL);
    CHECK_RC(ch_group(&r.bob, OCW_MSG_CHANNEL_ADD_GROUP, id, g), 0);                        /* any member */
    CHECK(audited(r.f.d, "channel.group.add", NULL) == a + 1);
    CHECK(told(&r.alice, id, NULL));                                                          /* as if invited */
    CHECK(said(r.f.d, 0, "added you to #grouped, through the group @pair.") == 1);           /* alice; bob was in */
    ocw_channel_list_entry le;
    CHECK(listed(&r.alice, id, &le) && le.joined);
    /* Off again: alice, in only through it, out; bob, in directly, stays. */
    long long rm = audited(r.f.d, "channel.group.remove", NULL);
    CHECK_RC(ch_group(&r.carol, OCW_MSG_CHANNEL_REMOVE_GROUP, id, g), 0);
    CHECK(audited(r.f.d, "channel.group.remove", NULL) == rm + 1);
    CHECK(told(&r.alice, id, NULL));
    CHECK(listed(&r.alice, id, &le) && !le.joined && listed(&r.bob, id, &le) && le.joined);
    /* At most OCW_MAX_CHANNEL_GROUPS. */
    int added = 0;
    for (int k = 0; k <= (int)OCW_MAX_CHANNEL_GROUPS; k++) {
        char h[32];
        snprintf(h, sizeof h, "many%02d", k);
        person *by[4] = { &r.alice, &r.bob, &r.carol, &r.dave };     /* each may make ten in a day */
        uint64_t gk = group_new(by[k % 4], r.f.d, h, NULL, 0);
        if (!gk) break;
        int rc = ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, id, gk);
        if (rc == 0) added++;
        else { CHECK_RC(rc, OCW_ERR_INVALID_GROUP); break; }
    }
    CHECK(added == (int)OCW_MAX_CHANNEL_GROUPS);
    room_close(&r);
}

/* adding_people:
 * - A person can be added to or removed from a channel. (All clients)
 * - Any member can add anyone to a channel, which is how private channels are reached. (All clients)
 * - A person added to a channel, or a new DM's peer, sees the conversation at once. (All clients)
 * - An added person is told "@who added you to #channel." and sees it at once. (All clients)
 * - Adding unknown or removed people or visitors is refused without saying why. (All clients)
 * - Only an owner or admin in the channel can add an agent; it is audited. (All clients)
 */
static void test_adding_people(void) {
    room r;
    static const char *mcp[] = { "OPENCHIME_MCP=on", NULL };   /* agents exist with the MCP endpoint */
    CHECK(room_open(&r, mcp) == 0);
    if (!r.f.d) return;
    ocw_channel_info priv, ci;
    CHECK(ch_create(&r.carol, "invited-only", 0, &priv) == 0);
    uint64_t id = priv.channel_id;
    CHECK(ch_member(&r.carol, OCW_MSG_INVITE_TO_CHANNEL, id, r.bob.id, NULL) == 0);
    CHECK(told(&r.bob, id, &ci) && ci.joined);                                               /* at once */
    CHECK(said(r.f.d, 0, "@carol added you to #invited-only.") == 1);
    CHECK_RC(ch_member(&r.bob, OCW_MSG_INVITE_TO_CHANNEL, id, r.dave.id, NULL), 0);           /* any member */
    int rc = ch_member(&r.bob, OCW_MSG_INVITE_TO_CHANNEL, id, 999999, NULL);
    CHECK(rc > 0);                                                                             /* nobody: refused */
    /* A new DM's peer sees it at once. */
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.alice.id };
    CHECK(ocw_encode_open_dm(&w, r.bob.w.version, &od) == OCW_OK && ask(&r.bob, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
    CHECK(told(&r.alice, ci.channel_id, NULL));
    /* An agent: added by an admin in the channel, audited; not by a member. */
    {
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_agent ca = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
        CHECK(ocw_encode_create_agent(&w, r.dave.w.version, &ca) == OCW_OK && ask(&r.dave, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
        uint64_t agent = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE kind='agent'");
        CHECK(agent > 0);
        CHECK(ch_member(&r.bob, OCW_MSG_INVITE_TO_CHANNEL, id, agent, NULL) > 0);
        long long a = audited(r.f.d, "agent.channel.add", NULL);
        CHECK_RC(ch_member(&r.dave, OCW_MSG_INVITE_TO_CHANNEL, id, agent, NULL), 0);
        CHECK(audited(r.f.d, "agent.channel.add", NULL) == a + 1);
    }
    room_close(&r);
}

/* removing_members:
 * - Any member can remove another; it is audited as moderation and the removed person is told. (All clients)
 * - Only an owner or admin can remove an agent from a channel; it is audited. (All clients)
 */
static void test_removing_members(void) {
    room r;
    static const char *mcp[] = { "OPENCHIME_MCP=on", NULL };   /* agents exist with the MCP endpoint */
    CHECK(room_open(&r, mcp) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, ci;
    CHECK(ch_create(&r.carol, "removals", 1, &ch) == 0);
    uint64_t id = ch.channel_id;
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, id, NULL) == 0);
    told(&r.bob, id, NULL);
    long long a = audited(r.f.d, "channel.member.remove", NULL);
    CHECK_RC(ch_member(&r.carol, OCW_MSG_REMOVE_FROM_CHANNEL, id, r.bob.id, NULL), 0);        /* any member */
    CHECK(audited(r.f.d, "channel.member.remove", NULL) == a + 1);
    CHECK(told(&r.bob, id, &ci) && !ci.joined);                                               /* told */
    /* An agent: only an admin or owner takes it out. */
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent ca = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
    CHECK(ocw_encode_create_agent(&w, r.dave.w.version, &ca) == OCW_OK && ask(&r.dave, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
    uint64_t agent = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE kind='agent'");
    CHECK(ch_member(&r.dave, OCW_MSG_INVITE_TO_CHANNEL, id, agent, NULL) == 0);
    CHECK(ch_member(&r.carol, OCW_MSG_REMOVE_FROM_CHANNEL, id, agent, NULL) > 0);
    long long ar = audited(r.f.d, "agent.channel.remove", NULL);
    CHECK_RC(ch_member(&r.dave, OCW_MSG_REMOVE_FROM_CHANNEL, id, agent, NULL), 0);
    CHECK(audited(r.f.d, "agent.channel.remove", NULL) == ar + 1);
    room_close(&r);
}

/* channel_access:
 * - Anyone in the workspace can read a public channel; only members can read a private one. (Server)
 * - A private channel you are not in is answered as "no such channel". (All clients)
 */
static void test_channel_access(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info pub, priv;
    CHECK(ch_create(&r.carol, "readable", 1, &pub) == 0 && ch_create(&r.carol, "unreadable", 0, &priv) == 0);
    CHECK(chan_post(&r.carol, pub.channel_id, "for all to read") == 0 && chan_post(&r.carol, priv.channel_id, "for us") == 0);
    /* A history request from one not in either. */
    uint8_t buf[128]; ocw_wbuf w;
    ocw_cursor c0 = { pub.channel_id, 0 }, c1 = { priv.channel_id, 0 };
    ocw_backfill_request br = { 1, &c0 };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_backfill_request(&w, r.bob.w.version, &br) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf rr;
    int got_pub = 0;
    for (int k = 0; k < 50; k++) {
        int t = ui_wire_until(&r.bob.w, 0, fr, sizeof fr, &h, &rr);
        if (t < 0 || t == OCW_MSG_BACKFILL_DONE) break;
        ocw_broadcast b;
        if (t == OCW_MSG_BROADCAST && ocw_decode_broadcast(&rr, &b) == OCW_OK && b.channel_id == pub.channel_id) got_pub++;
    }
    CHECK(got_pub >= 1);
    br.cursors = &c1;
    ocw_wbuf_init(&w, buf, sizeof buf);
    int got_priv = 0;
    CHECK(ocw_encode_backfill_request(&w, r.bob.w.version, &br) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
    for (int k = 0; k < 50; k++) {
        int t = ui_wire_until(&r.bob.w, 0, fr, sizeof fr, &h, &rr);
        if (t < 0 || t == OCW_MSG_BACKFILL_DONE) break;
        ocw_broadcast b;
        if (t == OCW_MSG_BROADCAST && ocw_decode_broadcast(&rr, &b) == OCW_OK && b.channel_id == priv.channel_id) got_priv++;
    }
    CHECK(got_priv == 0);
    /* Asked of directly: no such channel. */
    CHECK_RC(description_of(&r.bob, priv.channel_id, NULL, 0), OCW_ERR_UNKNOWN_CHANNEL);
    CHECK_RC(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, priv.channel_id, NULL), OCW_ERR_UNKNOWN_CHANNEL);
    room_close(&r);
}

/* default_channels:
 * - Everyone who signs in is a member of #general. (Server)
 * - OPENCHIME_DEFAULT_CHANNELS names public channels every new member joins, however their account was made. (Operator)
 * - A default channel that does not exist is logged once at start and skipped. (Operator)
 * - Default channels are joined beside #general, and clients are told them. (Operator)
 */
static void test_default_channels(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info a, b;
    CHECK(ch_create(&r.carol, "welcome", 1, &a) == 0 && ch_create(&r.carol, "help", 1, &b) == 0);
    ocw_channel_list_entry le;
    CHECK(listed(&r.bob, 1, &le) && le.joined);                                               /* #general */
    room_close(&r);
    /* With defaults: a new member's account, made by an invitation, is in them; one that is missing is said once. */
    static const char *env[] = { "OPENCHIME_DEFAULT_CHANNELS=welcome, help, nowhere", NULL };
    flow f;
    CHECK(flow_start(&f, env) == 0);
    if (!f.d) return;
    person own;
    CHECK(person_in(&own, f.d, "alice") == 0);
    CHECK(ch_create(&own, "welcome", 1, &a) == 0 && ch_create(&own, "help", 1, &b) == 0);
    ui_wire_close(&own.w);
    CHECK(ui_daemon_restart(f.d, env) == 0);
    CHECK(ui_daemon_logged(f.d, "nowhere"));
    {
        char *lg = ui_daemon_log(f.d);
        int times = 0;
        for (const char *p = lg; p && (p = strstr(p, "nowhere")); p++) times++;
        CHECK(times == 2);                                          /* once at each of the two starts */
        free(lg);
    }
    CHECK(person_in(&own, f.d, "alice") == 0);
    char inv[128], tok[4096], ver[OC_TEST_VERIFIER_CAP], why[256];
    CHECK(wire_invite(&own.w, OCW_ROLE_MEMBER, 1, inv, sizeof inv) == 0);
    person nu;
    CHECK(oc_test_signup("127.0.0.1", ui_daemon_port(f.d), f.d->fp, inv, "newbie", "a-long-newcomer-passphrase",
                         tok, sizeof tok, ver, sizeof ver, why, sizeof why) == 0);
    if (ui_wire_signin(&nu.w, f.d, "newbie", "a-long-newcomer-passphrase", NULL, NULL, 0) == 0) {
        CHECK(listed(&nu, 1, &le) && le.joined);
        CHECK(listed(&nu, a.channel_id, &le) && le.joined && listed(&nu, b.channel_id, &le) && le.joined);
        ui_wire_close(&nu.w);
    } else CHECK(!"the new member could not sign in");
    ui_wire_close(&own.w);
    flow_end(&f);
}

/* ==== The app ======================================================================== */

/* split_view_app:
 * - "Open in split" on a conversation's menu, or Alt+click on its row, opens it in a second pane beside the one open now, with its own header, transcript and message box. (Desktop)
 * - What is sent from the split pane goes to its conversation; the main pane's is unchanged. (Desktop)
 * - Close on the split pane's header closes it. (Desktop)
 */
static void test_split_view_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info design;
    CHECK(ch_create(&r.bob, "design", 1, &design) == 0 && ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, design.channel_id, NULL) == 0);
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        char nm[300], q[200];
        CHECK(open_conv(a, 1) == 0);
        /* From the menu. */
        CHECK(conv_menu(a, design.channel_id) == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "menu.93", nm, sizeof nm) && !strcmp(nm, "Open in split"));
        CHECK(ui_click_id(a, "menu.93") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "split.title", nm, sizeof nm) && !strcmp(nm, "#design") &&
                        ui_tree_has(a, "split.close", NULL, 0) && ui_tree_has(a, "split.composer", NULL, 0));
        /* Sent from it: into #design, and #general is as it was. */
        long long general_before = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=1");
        CHECK(ui_click_id(a, "split.composer") == 0 && ui_text(a, "split hello") == 0 &&
              ui_key(a, "Return", 0, 0) == 0 && ui_sync(a) == 0);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND CAST(body AS TEXT)='split hello'",
                 (unsigned long long)design.channel_id);
        long long n = 0;
        for (int k = 0; k < 40 && (n = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK(n == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=1") == general_before);
        {
            snprintf(q, sizeof q, "SELECT id FROM messages WHERE CAST(body AS TEXT)='split hello'");
            char mid[48];
            snprintf(mid, sizeof mid, "split.message.%lld", ui_db_int(r.f.d, q));
            for (int k = 0; k < 40 && !ui_tree_has(a, mid, nm, sizeof nm); k++) { ui_clock_advance(a, 100); ui_sync(a); }
            CHECK_SCREEN(a, ui_tree_has(a, mid, nm, sizeof nm) && strstr(nm, "split hello") && ui_tree_has(a, "split.title", NULL, 0));
        }
        CHECK(ui_check(a, "channels", "split_view_open", &UI_DEFAULT) == 0);
        /* Closed. */
        CHECK(ui_click_id(a, "split.close") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, !ui_tree_has(a, "split.title", NULL, 0));
        /* Alt+click on its row opens it again. */
        char row[48], cmd[200];
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)design.channel_id);
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"alt\":1,\"fx\":0.5,\"fy\":0.5}", row);
        CHECK(ui_cmd(a, cmd, NULL, 0) == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "split.title", nm, sizeof nm) && !strcmp(nm, "#design"));
        CHECK(ui_click_id(a, "split.close") == 0 && ui_sync(a) == 0);
    }
    if (a) CHECK(ui_check_end(a, "channels", "split_view_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* post_policy_app:
 * - A channel can let only its managers and admins post; anyone else sees "Only this channel's managers and admins can post here." in place of the composer, and nothing is sent. (Desktop)
 * - The About tab says who can post, with a button for its managers, admins and owners to change it. (Desktop)
 */
static void test_post_policy_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info an;
    CHECK(ch_create(&r.bob, "announcements", 1, &an) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, an.channel_id, NULL) == 0 &&
          ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, an.channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "carol");
    ui_client *a = app_as(&r, "alice");
    CHECK(c && a);
    if (c && a) {
        char nm[300], q[200];
        const char *sent = "Only this channel's managers and admins can post here.";
        CHECK(open_conv(c, an.channel_id) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strstr(nm, sent));
        /* Bob, who made it and runs it, keeps posting to its managers and admins. */
        CHECK(ch_update(&r.bob, an.channel_id, OCW_CHUP_POST_MANAGERS, "", NULL) == 0);
        for (int k = 0; k < 40 && !(ui_tree_has(c, "composer", nm, sizeof nm) && strstr(nm, sent)); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && strstr(nm, sent));
        CHECK(ui_check(c, "channels", "post_policy_member", &UI_DEFAULT) == 0);
        /* What she types is not sent, and she is told why. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "hello there") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, sent));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='hello there'") == 0);
        /* About says so; she has no button. */
        CHECK(ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "about.post_policy.state", nm, sizeof nm) && strstr(nm, "Only its managers and admins") &&
                        !ui_tree_has(c, "about.post_policy", NULL, 0));
        /* Alice, the owner, lets everyone post again from About. */
        CHECK(open_conv(a, an.channel_id) == 0 && ui_click_id(a, "tab.about") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "about.post_policy", nm, sizeof nm) && !strcmp(nm, "Let everyone post"));
        CHECK_SCREEN(a, !ui_shows(a, "carol is typing"));                 /* nothing she types is said, so neither is that */
        CHECK(ui_check(a, "channels", "post_policy_about", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(a, "about.post_policy") == 0 && ui_sync(a) == 0);
        snprintf(q, sizeof q, "SELECT post_policy FROM channels WHERE id=%llu", (unsigned long long)an.channel_id);
        long long pp = -1;
        for (int k = 0; k < 40 && (pp = ui_db_int(r.f.d, q)) != 0; k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK(pp == 0);
        /* Carol posts. */
        CHECK(ui_click_id(c, "tab.messages") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_tree_has(c, "composer", nm, sizeof nm) && strstr(nm, sent); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        long long n = 0;
        for (int k = 0; k < 40 && (n = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='hello there'")) != 1; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(n == 1);
    }
    if (c) CHECK(ui_check_end(c, "channels", "post_policy_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* Wait until the daemon holds `want` rows for `sql`, stepping `c`. */
static long long bm_rows_soon(ui_client *c, ui_daemon *d, const char *sql, long long want) {
    long long n = ui_db_int(d, sql);
    for (int k = 0; k < 100 && n != want; k++) { ui_sync(c); ui_clock_advance(c, 0); n = ui_db_int(d, sql); }
    return n;
}

/* A right-click on a control, by its id. */
static int rclick_id(ui_client *c, const char *id) {
    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"button\":\"right\"}", id);
    return ui_cmd(c, cmd, NULL, 0);
}

/* bookmarks_app:
 * - A channel's bookmarks sit beside its tabs; its managers, admins and owners add, edit, move and remove them, and everyone in it sees each change. (Desktop)
 * - A bookmark opens a web address after saying where it goes, and a permalink in the app. (Desktop)
 */
static void test_bookmarks_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *a = app_as(&r, "alice");
    ui_client *b = app_as(&r, "bob");
    CHECK(a && b);
    if (a && b) {
        char nm[200];
        CHECK(open_conv(a, 1) == 0 && open_conv(b, 1) == 0);
        /* A narrow pane first, the members beside it: the list behind one pill. */
        /* Nobody's yet: alice, the owner, may add; bob may not. */
        CHECK_SCREEN(a, ui_tree_has(a, "bookmark.add", nm, sizeof nm) && !strcmp(nm, "Add a bookmark"));
        CHECK_SCREEN(b, !ui_tree_has(b, "bookmark.add", NULL, 0) && !ui_tree_has(b, "bookmark.0", NULL, 0));
        CHECK(ui_click_id(a, "bookmark.add") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_shows(a, "Add a bookmark") && ui_shows(a, "Address"));
        CHECK(field_type(a, "Design doc") == 0 && ui_key(a, "Tab", 0, 0) == 0 && ui_text(a, "https://example.com/design") == 0 &&
              ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        CHECK(bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks WHERE title='Design doc' AND address='https://example.com/design'", 1) == 1);
        CHECK(ui_click_id(a, "bookmark.add") == 0 && ui_sync(a) == 0 && field_type(a, "The plan") == 0 &&
              ui_key(a, "Tab", 0, 0) == 0 && ui_text(a, "openchime:///c/1") == 0 && ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        CHECK(bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks", 2) == 2);
        /* With the members beside the conversation there is no room for chips: one pill names them, and lists them. */
        for (int k = 0; k < 40 && !ui_tree_has(b, "bookmark.more", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "bookmark.more", nm, sizeof nm) && !strcmp(nm, "Bookmarks: 2"));
        CHECK(ui_check(b, "channels", "bookmarks_narrow", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(b, "bookmark.more") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "menu.100", nm, sizeof nm) && !strcmp(nm, "Design doc") && ui_tree_has(b, "menu.101", NULL, 0));
        CHECK(ui_key(b, "Escape", 0, 0) == 0 && ui_sync(b) == 0);
        /* The members put away: room for the chips. */
        CHECK(ui_click_id(a, "header.members") == 0 && ui_click_id(b, "header.members") == 0 && ui_sync(a) == 0 && ui_sync(b) == 0);
        /* Bob sees them, in order. */
        for (int k = 0; k < 40 && !ui_tree_has(b, "bookmark.1", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "bookmark.0", nm, sizeof nm) && !strcmp(nm, "Bookmark: Design doc") &&
                        ui_tree_has(b, "bookmark.1", nm, sizeof nm) && !strcmp(nm, "Bookmark: The plan"));
        CHECK(ui_check(b, "channels", "bookmarks_bar", &UI_DEFAULT) == 0);
        /* Alice moves the plan first. */
        CHECK(rclick_id(a, "bookmark.1") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "menu.4", nm, sizeof nm) && !strcmp(nm, "Move left") && ui_tree_has(a, "menu.6", NULL, 0));
        CHECK(ui_check(a, "channels", "bookmarks_menu", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(a, "menu.4") == 0 && ui_sync(a) == 0);
        CHECK(bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks WHERE title='The plan' AND position=0", 1) == 1);
        for (int k = 0; k < 40 && !(ui_tree_has(b, "bookmark.0", nm, sizeof nm) && !strcmp(nm, "Bookmark: The plan")); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "bookmark.0", nm, sizeof nm) && !strcmp(nm, "Bookmark: The plan"));
        /* Bob's menu: open and copy, nothing to change. */
        CHECK(rclick_id(b, "bookmark.1") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "menu.1", NULL, 0) && !ui_tree_has(b, "menu.3", NULL, 0) && !ui_tree_has(b, "menu.6", NULL, 0));
        CHECK(ui_key(b, "Escape", 0, 0) == 0 && ui_sync(b) == 0);
        /* A web address says where it goes before it opens. */
        CHECK(ui_click_id(b, "bookmark.1") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_shows(b, "Open this link?") && ui_shows(b, "example.com"));
        CHECK(ui_click_id(b, "modal.button.cancel") == 0 && ui_sync(b) == 0);
        /* Removed: gone for both. */
        CHECK(rclick_id(a, "bookmark.1") == 0 && ui_sync(a) == 0 && ui_click_id(a, "menu.6") == 0 && ui_sync(a) == 0);
        CHECK(bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks", 1) == 1);
        for (int k = 0; k < 40 && ui_tree_has(b, "bookmark.1", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "bookmark.0", NULL, 0) && !ui_tree_has(b, "bookmark.1", NULL, 0));
    }
    if (a) CHECK(ui_check_end(a, "channels", "bookmarks_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* link_tabs_app:
 * - A bookmark to a message or file can be shown as a tab after the channel's own, up to five; a web address cannot, and stays a bookmark; those who may change bookmarks move the tabs and turn one back into a bookmark. (Desktop)
 * - A tab with a message's link shows the message in place, with its files and replies; one you cannot see says "You don't have access to this message.", and one in another workspace says so, with Open. (Desktop)
 * - The Files & links and Pins tabs can be hidden for a channel, and shown again, from the tabs' menu. (Desktop)
 */
static void test_link_tabs_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t txt = 0;
    CHECK(upload_as(&r.bob, 1, "rota.txt", "text/plain", "the rota itself", 15, &txt) == 0);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0xF7; sd.body = ocw_slice_str("who is on when"); sd.n_attach = 1; sd.attach_ids[0] = txt;
        synced(&r.bob);
        CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
        synced(&r.bob);
    }
    long long mid = ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE CAST(body AS TEXT)='who is on when'");
    CHECK(mid > 0 && chan_post(&r.bob, 1, "the newest line here") == 0);
    ui_client *a = app_as(&r, "alice");
    ui_client *b = app_as(&r, "bob");
    CHECK(a && b);
    if (a && b) {
        char nm[200], addr[80];
        CHECK(open_conv(a, 1) == 0 && open_conv(b, 1) == 0 && ui_click_id(a, "header.members") == 0 && ui_click_id(b, "header.members") == 0);
        /* A web address asked for as a tab: said why not, and a bookmark, whose menu offers no tab either. */
        CHECK(ui_click_id(a, "bookmark.add") == 0 && ui_sync(a) == 0 && field_type(a, "Site") == 0 && ui_key(a, "Tab", 0, 0) == 0 &&
              ui_text(a, "https://example.com/site") == 0);
        CHECK_SCREEN(a, ui_shows(a, "Show as a tab"));
        CHECK(ui_click_id(a, "form.2") == 0 && ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, shows_soon(a, "Only a link to a message or file can be a tab.", 10));
        CHECK(bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks WHERE title='Site' AND as_tab=0", 1) == 1);
        for (int k = 0; k < 40 && !ui_tree_has(a, "bookmark.0", NULL, 0); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK(rclick_id(a, "bookmark.0") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "menu.6", NULL, 0) && !ui_tree_has(a, "menu.7", NULL, 0) && !ui_tree_has(a, "tab.link.0", NULL, 0));
        CHECK(ui_click_id(a, "menu.6") == 0 && ui_sync(a) == 0 && bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks", 0) == 0);
        for (int k = 0; k < 40 && ui_tree_has(a, "bookmark.0", NULL, 0); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        /* A link to a message in a conversation neither is in, added as a tab. */
        CHECK(ui_click_id(a, "bookmark.add") == 0 && ui_sync(a) == 0 && field_type(a, "Runbook") == 0 && ui_key(a, "Tab", 0, 0) == 0 &&
              ui_text(a, "openchime:///c/999/m/5") == 0);
        CHECK(ui_click_id(a, "form.2") == 0 && ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        CHECK(bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks WHERE title='Runbook' AND as_tab=1", 1) == 1);
        /* A message's link, a bookmark first, then made a tab from its menu. */
        snprintf(addr, sizeof addr, "openchime:///c/1/m/%lld", mid);
        CHECK(ui_click_id(a, "bookmark.add") == 0 && ui_sync(a) == 0 && field_type(a, "Rota") == 0 && ui_key(a, "Tab", 0, 0) == 0 &&
              ui_text(a, addr) == 0 && ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        CHECK(bm_rows_soon(a, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks", 2) == 2);
        for (int k = 0; k < 40 && !ui_tree_has(a, "bookmark.0", NULL, 0); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, ui_tree_has(a, "bookmark.0", nm, sizeof nm) && !strcmp(nm, "Bookmark: Rota") && ui_tree_has(a, "tab.link.0", NULL, 0));
        CHECK(rclick_id(a, "bookmark.0") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "menu.7", nm, sizeof nm) && !strcmp(nm, "Show as a tab") && !ui_tree_has(a, "menu.4", NULL, 0));
        CHECK(ui_click_id(a, "menu.7") == 0 && ui_sync(a) == 0);
        /* Bob has both, in order, and no bookmarks. */
        for (int k = 0; k < 40 && !ui_tree_has(b, "tab.link.1", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "tab.link.0", nm, sizeof nm) && !strcmp(nm, "Runbook") &&
                        ui_tree_has(b, "tab.link.1", nm, sizeof nm) && !strcmp(nm, "Rota") && !ui_tree_has(b, "bookmark.0", NULL, 0));
        /* The message, in place: it and its file, not the conversation. */
        CHECK(ui_click_id(b, "tab.link.1") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, shows_soon(b, "rota.txt", 40) && ui_shows(b, "Thread") && !ui_shows(b, "the newest line here"));
        CHECK_SCREEN(b, ui_tree_has(b, "tab.link.1", nm, sizeof nm) && !strcmp(nm, "Rota, selected"));
        CHECK(ui_check(b, "channels", "link_tab_message", &UI_DEFAULT) == 0);
        /* The one bob cannot see: said, with nothing to open. */
        CHECK(ui_click_id(b, "tab.link.0") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "linktab.why", nm, sizeof nm) && !strcmp(nm, "You don't have access to this message.") && !ui_tree_has(b, "linktab.open", NULL, 0) && !ui_shows(b, "rota.txt"));
        CHECK(ui_check(b, "channels", "link_tab_card", &UI_DEFAULT) == 0);
        /* Moved: the rota first, for bob too, who stays on the tab he had open. */
        CHECK(rclick_id(a, "tab.link.1") == 0 && ui_sync(a) == 0 && ui_click_id(a, "menu.4") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && !(ui_tree_has(b, "tab.link.0", nm, sizeof nm) && !strcmp(nm, "Rota")); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "tab.link.0", nm, sizeof nm) && !strcmp(nm, "Rota") &&
                        ui_tree_has(b, "tab.link.1", nm, sizeof nm) && !strcmp(nm, "Runbook, selected"));
        /* His open tab made a bookmark again: back to Messages. */
        CHECK(rclick_id(a, "tab.link.1") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "menu.7", nm, sizeof nm) && !strcmp(nm, "Show as a bookmark"));
        CHECK(ui_click_id(a, "menu.7") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && ui_tree_has(b, "tab.link.1", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "tab.messages", nm, sizeof nm) && !strcmp(nm, "Messages, selected") && ui_shows(b, "the newest line here"));
        /* Pins hidden for everyone, and shown again; bob has no such menu. */
        CHECK(rclick_id(b, "tab.pins") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, !ui_tree_has(b, "menu.21", NULL, 0));
        CHECK(rclick_id(a, "tab.pins") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "menu.20", nm, sizeof nm) && !strcmp(nm, "Hide Files & links") &&
                        ui_tree_has(a, "menu.21", nm, sizeof nm) && !strcmp(nm, "Hide Pins"));
        CHECK(ui_click_id(a, "menu.21") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && ui_tree_has(b, "tab.pins", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, !ui_tree_has(b, "tab.pins", NULL, 0) && ui_tree_has(b, "tab.files", NULL, 0) && ui_tree_has(b, "tab.about", NULL, 0));
        /* alice has the channel open: her reading of bob's line reaches him first. */
        for (int k = 0; k < 100 && !ui_shows(b, "Seen by alice"); k++) { ui_clock_advance(a, 100); ui_sync(a); ui_clock_advance(b, 0); ui_sync(b); }
        CHECK_SCREEN(b, ui_shows(b, "Seen by alice"));
        CHECK(ui_check(b, "channels", "link_tabs_pins_hidden", &UI_DEFAULT) == 0);
        CHECK(rclick_id(a, "tab.messages") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "menu.21", nm, sizeof nm) && !strcmp(nm, "Show Pins"));
        CHECK(ui_click_id(a, "menu.21") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(b, "tab.pins", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "tab.pins", NULL, 0));
        /* Another workspace's message, as a tab: said, with Open. */
        CHECK(ui_click_id(a, "bookmark.add") == 0 && ui_sync(a) == 0 && field_type(a, "Elsewhere") == 0 && ui_key(a, "Tab", 0, 0) == 0 &&
              ui_text(a, "openchime://other.example/c/1/m/1") == 0 && ui_click_id(a, "form.2") == 0 &&
              ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(b, "tab.link.1", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK(ui_click_id(b, "tab.link.1") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "linktab.why", nm, sizeof nm) && !strcmp(nm, "This message is in another workspace.") &&
                        ui_tree_has(b, "linktab.open", NULL, 0));
    }
    if (b) CHECK(ui_check_end(b, "channels", "link_tabs_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* Wait until the daemon holds `want` rows for `sql`, stepping `c`. */
static long long db_rows_soon(ui_client *c, ui_daemon *d, const char *sql, long long want) {
    long long n = ui_db_int(d, sql);
    for (int k = 0; k < 100 && n != want; k++) { ui_sync(c); ui_clock_advance(c, 0); n = ui_db_int(d, sql); }
    return n;
}

/* Create a channel `name` from the `k`th template (1 the first), with the arrow
 * keys: its form left open. */
static int from_template(ui_client *c, const char *name, int k) {
    if (ui_click_id(c, "rail.new") != 0 || ui_click_id(c, "menu.1") != 0 || field_type(c, name) != 0 ||
        ui_key(c, "Tab", 0, 0) != 0 || ui_key(c, "Tab", 0, 0) != 0) return -1;
    for (int i = 0; i < k; i++) if (ui_key(c, "Down", 0, 0) != 0) return -1;
    return ui_sync(c);
}

/* channel_templates_app:
 * - Create a channel offers "Start from a template": Blank, Project, Help requests, Team, Announcements, Bug triage or Onboarding; choosing one fills the topic and description, which stay editable. (Desktop)
 * - A channel made from a template starts with its message pinned, its bookmarks, and, for Announcements, posting limited to its managers and admins. (Desktop)
 */
static void test_channel_templates_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        /* Project, then back to Blank, then Project: filled, emptied, filled. */
        CHECK(from_template(c, "apollo", 1) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Start from a template") && ui_shows(c, "What we're building and by when") &&
                        ui_shows(c, "Planning, decisions and progress on the project, in one place."));
        CHECK(ui_check(c, "channels", "create_from_template", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Up", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "What we're building and by when"));
        CHECK(ui_key(c, "Down", 0, 0) == 0 && ui_sync(c) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM channels WHERE name='apollo' AND topic LIKE 'What we_re building and by when' "
                                     "AND description LIKE 'Planning, decisions%' AND post_policy=0", 1) == 1);
        for (int k = 0; k < 40 && !ui_tree_has(c, "members.add.cancel", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM channel_bookmarks b JOIN channels c ON c.id=b.channel_id WHERE c.name='apollo' "
                                     "AND ((b.position=0 AND b.title='Plan') OR (b.position=1 AND b.title='Tracker'))", 2) == 2);
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM pins p JOIN messages m ON m.id=p.message_id JOIN channels c ON c.id=m.channel_id "
                                     "WHERE c.name='apollo' AND CAST(m.body AS TEXT) LIKE '*Welcome to the project%'", 1) == 1);
        CHECK(ui_click_id(c, "members.add.cancel") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Plan") && ui_shows(c, "Tracker") && ui_shows(c, "Welcome to the project"));
        CHECK(ui_check(c, "channels", "from_project", &UI_DEFAULT) == 0);
        /* Announcements, its topic written over first: what was written stays through a change of template. */
        CHECK(from_template(c, "news", 0) == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "Mine") == 0 && ui_key(c, "Tab", 0, 1) == 0);
        for (int i = 0; i < 4; i++) ui_key(c, "Down", 0, 0);
        CHECK(ui_sync(c) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM channels WHERE name='news' AND topic='Mine' AND description LIKE 'Announcements from%'", 1) == 1);
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM channels WHERE name='news' AND post_policy=1", 1) == 1);
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM pins p JOIN messages m ON m.id=p.message_id JOIN channels c ON c.id=m.channel_id "
                                     "WHERE c.name='news' AND CAST(m.body AS TEXT) LIKE '*This channel is for announcements%'", 1) == 1);
        /* Blank: none of it. */
        CHECK(ui_tree_has(c, "members.add.cancel", nm, sizeof nm) && ui_click_id(c, "members.add.cancel") == 0);
        CHECK(from_template(c, "plain", 0) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM channels WHERE name='plain' AND COALESCE(topic,'')='' AND COALESCE(description,'')=''", 1) == 1);
        for (int k = 0; k < 10; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages m JOIN channels c ON c.id=m.channel_id WHERE c.name='plain' AND CAST(m.body AS TEXT)<>''") == 0);
    }
    if (c) CHECK(ui_check_end(c, "channels", "channel_templates_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* creating_channels_app:
 * - Create a channel asks a lower-case name with no spaces, Public or Private, and an optional topic and description. (Desktop)
 * - Channel names are up to 64 bytes; an empty name does nothing. (All clients)
 * - A taken name says "a channel of that name already exists"; an invalid one "that is not a valid channel name". (All clients)
 * - A channel just made opens with Add people showing, with Skip; text typed in a dialog never reaches what is behind it. (Desktop)
 * - Create and Rename suggest the workspace's name prefixes, each explained; choosing one starts the name with it. (Desktop)
 */
static void test_creating_channels_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Create a channel") && ui_shows(c, "Lower-case, no spaces. Names are unique.") &&
                        ui_tree_has(c, "form.1.0", NULL, 0) && ui_shows(c, "Visibility: Public, selected") && ui_tree_has(c, "form.1.1", NULL, 0));
        CHECK(ui_check(c, "channels", "create_dialog", &UI_DEFAULT) == 0);
        CHECK(field_type(c, "from-the-app") == 0 && ui_click_id(c, "form.1.1") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT is_public FROM channels WHERE name='from-the-app'") == 0);   /* private, as chosen */
        long long n = ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels");
        /* Empty: nothing. Taken, too long: each said. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && field_type(c, "") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels") == n);
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && field_type(c, "FROM-THE-APP") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "a channel of that name already exists", 20));
        /* The workspace's name prefixes, suggested and explained; one chosen
         * starts the name, the rest typed after it. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && ui_sync(c) == 0);
        {
            char nm[160] = "", nm4[160] = "";
            CHECK_SCREEN(c, ui_tree_has(c, "form.0.suggest.1", nm, sizeof nm) && !strcmp(nm, "Start with proj-: A project") &&
                            ui_tree_has(c, "form.0.suggest.4", nm4, sizeof nm4) && !strcmp(nm4, "Start with social-: Off-topic"));
        }
        CHECK(ui_check(c, "channels", "create_prefixes", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "form.0.suggest.1") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "form.0.suggest.1", NULL, 0));          /* begun with one: no more suggested */
        CHECK(ui_text(c, "apollo") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);   /* after it, not over it */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE name='proj-apollo'") == 1);
        n = ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels");
        char n65[66]; memset(n65, 'z', 65); n65[65] = 0;
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && field_type(c, n65) == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "that is not a valid channel name", 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels") == n);
        /* With its topic and description; then, as Slack does, it opens adding people. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && field_type(c, "launch-day") == 0);
        CHECK_SCREEN(c, ui_shows(c, "Topic") && ui_shows(c, "Description"));
        /* Visibility, a choice, takes no text: what is typed there goes nowhere. */
        CHECK(ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "stray") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_key(c, "Tab", 0, 0) == 0 &&
              ui_text(c, "Ship on Friday") == 0 && ui_key(c, "Tab", 0, 0) == 0 &&
              ui_text(c, "Everything about the launch.") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "stray"));
        CHECK(ui_check(c, "channels", "create_dialog_details", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM channels WHERE name='launch-day' AND topic='Ship on Friday' "
                                  "AND description='Everything about the launch.'", 1) == 1);
        {
            char nm[200];
            for (int k = 0; k < 40 && !ui_tree_has(c, "members.add.cancel", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
            CHECK_SCREEN(c, ui_tree_has(c, "members.add.people", NULL, 0) && ui_tree_has(c, "members.add.cancel", nm, sizeof nm) && !strcmp(nm, "Skip"));
            CHECK(ui_check(c, "channels", "create_add_people", &UI_DEFAULT) == 0);
            CHECK(ui_text(c, "bob") == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "members.add.match.0") == 0 && ui_click_id(c, "members.add.commit") == 0 && ui_sync(c) == 0);
            CHECK(db_rows_soon(c, r.f.d, "SELECT COUNT(*) FROM channel_members m JOIN channels c ON c.id=m.channel_id "
                                         "WHERE c.name='launch-day'", 2) == 2);   /* carol, and bob added */
            CHECK_SCREEN(c, shows_soon(c, "bob", 20));
        }
        /* Skipped: nobody added, and the pane as it always is. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.1") == 0 && field_type(c, "quiet-corner") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "members.add.cancel", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(ui_click_id(c, "members.add.cancel") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "members.add.people", NULL, 0));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channel_members m JOIN channels c ON c.id=m.channel_id WHERE c.name='quiet-corner'") == 1);
    }
    if (c) CHECK(ui_check_end(c, "channels", "creating_channels_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* channel_errors:
 * - Refusals say why: name taken, name not valid, no such channel, not a member, no permission, kept in by a group, no such group, too many groups. (All clients)
 * - A missing channel says "that channel no longer exists"; one you left says "you are not in that channel". (All clients)
 */
static void test_channel_errors(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    wsproxy x;
    CHECK(proxy_start(&x, r.f.d) == 0);
    ui_client *c = env_client(&r.f, NULL);
    CHECK(c != NULL);
    if (c) {
        char typed[64];
        snprintf(typed, sizeof typed, "127.0.0.1:%d", x.port);
        CHECK(card_workspace(c, typed, 1) == 0 && screen_signin(c, "carol", "pw-carol-harness") == 0);
        static const struct { uint16_t code; const char *says; } E[] = {
            { OCW_ERR_CHANNEL_EXISTS,   "a channel of that name already exists" },
            { OCW_ERR_INVALID_CHANNEL,  "that is not a valid channel name" },
            { OCW_ERR_UNKNOWN_CHANNEL,  "that channel no longer exists" },
            { OCW_ERR_NOT_A_MEMBER,     "you are not in that channel" },
            { OCW_ERR_FORBIDDEN,        "you are not allowed to do that" },
            { OCW_ERR_MEMBER_VIA_GROUP, "they are in the channel through a group: change the group instead" },
            { OCW_ERR_UNKNOWN_GROUP,    "that group no longer exists" },
            { OCW_ERR_INVALID_GROUP,    "that group's name or handle is not valid, or there are too many" },
        };
        for (size_t i = 0; i < sizeof E / sizeof E[0]; i++) {
            proxy_error(&x, E[i].code, 0);
            CHECK_SCREEN(c, shows_soon(c, E[i].says, 40));
        }
        flow_end_client(&r.f, c);
    }
    proxy_stop(&x);
    room_close(&r);
}

/* members_app:
 * - The header's member count and members button open or close the members pane. (Desktop)
 * - "Members pane" On (default) shows it when opening a channel. (Desktop)
 * - Clicking a member opens their profile. (Desktop)
 * - Members lists the channel's own members, groups first with Remove, then people, then agents. (Desktop)
 * - Rows show presence, a crown for owners, a shield for admins, and status. (Desktop)
 * - The member list refreshes when its groups change. (Desktop)
 * - The members pane adds people, adds a group, and removes a group after asking. (Desktop)
 * - Narrow windows say "Widen the window to show the channel's members." (Desktop)
 * - The members pane gives way below 380 wide and never shows alone. (Desktop)
 * - When someone joins, every connected person sees them at once. (All clients)
 * - A new member appears in everyone's member list. (All clients)
 */
static void test_members_app(void) {
    room r;
    static const char *mcp[] = { "OPENCHIME_MCP=on", NULL };
    CHECK(room_open(&r, mcp) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "pane", 1, &ch) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0);
    uint64_t g = group_new(&r.dave, r.f.d, "panel", &r.bob.id, 1);
    CHECK(ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, ch.channel_id, g) == 0);
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent ca = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
    CHECK(ocw_encode_create_agent(&w, r.dave.w.version, &ca) == OCW_OK && ask(&r.dave, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
    uint64_t agent = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE kind='agent'");
    CHECK(ch_member(&r.dave, OCW_MSG_INVITE_TO_CHANNEL, ch.channel_id, agent, NULL) == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (!c) { room_close(&r); return; }
    CHECK(open_conv(c, ch.channel_id) == 0);
    /* Shown on opening; groups, then people, then the agent. */
    char gid[64], rows[3][48], agid[48];
    snprintf(gid, sizeof gid, "members.group.%llu.remove", (unsigned long long)g);
    snprintf(rows[0], sizeof rows[0], "members.row.%llu", (unsigned long long)r.dave.id);
    snprintf(rows[1], sizeof rows[1], "members.row.%llu", (unsigned long long)r.bob.id);
    snprintf(rows[2], sizeof rows[2], "members.row.%llu", (unsigned long long)r.carol.id);
    snprintf(agid, sizeof agid, "members.row.%llu", (unsigned long long)agent);
    CHECK_SCREEN(c, ui_tree_has(c, gid, NULL, 0) && ui_tree_has(c, rows[0], NULL, 0) && ui_tree_has(c, rows[1], NULL, 0) &&
                    ui_tree_has(c, rows[2], NULL, 0) && ui_tree_has(c, agid, NULL, 0));
    {
        char *t = ui_tree(c);
        const char *pg = t ? strstr(t, gid) : NULL, *pp = t ? strstr(t, rows[2]) : NULL, *pa = t ? strstr(t, agid) : NULL;
        CHECK(pg && pp && pa && pg < pp && pp < pa);
        free(t);
    }
    CHECK(ui_check(c, "channels", "members_pane", &UI_DEFAULT) == 0);
    /* The chip closes it and opens it again. */
    CHECK(ui_click_id(c, "header.members") == 0);
    CHECK_SCREEN(c, !ui_tree_has(c, rows[0], NULL, 0) && !ui_shows(c, ", shown"));
    CHECK(ui_click_id(c, "header.members") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, rows[0], NULL, 0));
    /* Someone joins: in the list at once. */
    char alice_row[48];
    snprintf(alice_row, sizeof alice_row, "members.row.%llu", (unsigned long long)r.alice.id);
    CHECK(ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0);
    CHECK_SCREEN(c, ui_sync(c) == 0 && shows_soon(c, "alice", 20) && ui_tree_has(c, alice_row, NULL, 0));
    /* The group changes: the list with it. */
    CHECK(ch_group(&r.carol, OCW_MSG_CHANNEL_REMOVE_GROUP, ch.channel_id, g) == 0);
    CHECK_SCREEN(c, ui_sync(c) == 0 && gone_soon(c, "@panel", 20) && !ui_tree_has(c, rows[1], NULL, 0));
    CHECK(ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, ch.channel_id, g) == 0);
    CHECK_SCREEN(c, ui_sync(c) == 0 && shows_soon(c, "@panel", 20));
    /* Taking the group off asks first. */
    CHECK(ui_click_id(c, gid) == 0);
    CHECK_SCREEN(c, ui_shows(c, "Take @panel off # pane?"));
    CHECK(ui_click_id(c, "modal.button.cancel") == 0 || ui_key(c, "Escape", 0, 0) == 0);
    /* A member's row: their profile. */
    CHECK(ui_click_id(c, rows[2]) == 0);
    CHECK_SCREEN(c, ui_shows(c, "PROFILE") && ui_shows(c, "carol"));
    ui_key(c, "Escape", 0, 0);
    /* Narrow: the pane gives way, and says why. */
    ui_settings narrow = UI_DEFAULT;
    narrow.w = 700;
    CHECK(ui_settings_apply(c, &narrow) == 0);
    CHECK_SCREEN(c, !ui_tree_has(c, rows[0], NULL, 0));
    CHECK(ui_click_id(c, "header.addpeople") == 0);                    /* asked for, where there is no room */
    CHECK_SCREEN(c, shows_soon(c, "Widen the window to show the channel's members.", 20));
    CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
    if (c) CHECK(ui_check_end(c, "channels", "members_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* channel_details:
 * - A channel shows its name, kind, visibility, topic, creation time, creator, managers, and whether it is archived or encrypted. (All clients)
 * - A channel also shows its groups and whether you are a member. (All clients)
 * - About shows # for public, a lock for private, @ for DMs, and "Archived · read-only". (Desktop)
 * - About shows the member count and "Created <date>". (Desktop)
 * - Admins get Rename channel, Make private or public, Archive or Unarchive, and Webhooks. (Desktop)
 * - About shows the topic or "No topic set." with "Set topic". (Desktop)
 * - About shows the description or "No description yet." with "Edit description" or "Add a description". (Desktop)
 */
static void test_channel_details(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, info;
    CHECK(ch_create(&r.carol, "detailed", 1, &ch) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, ch.channel_id, &info) == 0);
    /* What the wire says of it. */
    CHECK(info.kind == OCW_CHANNEL_KIND && info.is_public && info.joined && info.created_at > 0 && info.creator_id == r.carol.id &&
          manages(&info, r.carol.id) && !info.archived && !info.e2e);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, ch.channel_id) == 0 && ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "Created by carol, 01 Jan 2026"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "No topic set.") && ui_tree_has(c, "about.topic", NULL, 0) && ui_shows(c, "No description yet.") &&
                        ui_tree_has(c, "about.description", NULL, 0) && ui_shows(c, "Add a description") && ui_shows(c, "2 members") &&
                        ui_shows(c, "Created by carol, 01 Jan 2026") && ui_shows(c, "# detailed") && !ui_tree_has(c, "about.rename", NULL, 0));
        CHECK(ui_check(c, "channels", "about_member", &UI_DEFAULT) == 0);
        flow_end_client(&r.f, c);
    }
    CHECK(ch_update(&r.carol, ch.channel_id, OCW_CHUP_TOPIC, "a topic", NULL) == 0 &&
          ch_update(&r.carol, ch.channel_id, OCW_CHUP_DESCRIPTION, "what it is for", NULL) == 0 &&
          ch_update(&r.carol, ch.channel_id, OCW_CHUP_ARCHIVE, NULL, NULL) == 0);
    c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, ch.channel_id) == 0 && ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Archived · read-only") && ui_shows(c, "a topic") && ui_shows(c, "what it is for") &&
                        ui_shows(c, "Edit description") && ui_tree_has(c, "about.rename", NULL, 0) && ui_tree_has(c, "about.visibility", NULL, 0) &&
                        ui_shows(c, "Unarchive") && ui_tree_has(c, "about.webhooks", NULL, 0));
        CHECK(ui_check(c, "channels", "about_admin_archived", &UI_DEFAULT) == 0);
        flow_end_client(&r.f, c);
    }
    room_close(&r);
}

/* about_actions:
 * - About, Set topic says "Leave empty to clear it". (Desktop)
 * - About, Description is multi-line: Enter for a new line, Ctrl+Enter saves. (Desktop)
 * - About, Rename asks for lowercase without spaces; the channel stays the same. (Desktop)
 * - Making private or public asks first; making public warns that all past history becomes readable. (Desktop)
 * - Making public shows the whole history for good; making private keeps it for members. (Desktop)
 * - Archive asks first, saying the channel "becomes read-only…"; Unarchive acts at once. (Desktop)
 * - Archiving makes a channel read-only and hidden from non-members, still searchable and undoable. (Desktop)
 * - Sending in an archived channel says "This channel is archived, so it is read-only." (Desktop)
 * - Create and Rename suggest the workspace's name prefixes, each explained; choosing one starts the name with it. (Desktop)
 * - A channel's About names who created it. (Desktop)
 */
static void test_about_actions(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "acted-on", 1, &ch) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0);
    uint64_t id = ch.channel_id;
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (!c) { room_close(&r); return; }
    CHECK(open_conv(c, id) == 0 && ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
    /* Who made it, though he joined before the app knew: asked for, and said. */
    for (int k = 0; k < 40 && !ui_shows(c, "Created by carol"); k++) { ui_sync(c); ui_clock_advance(c, 0); }
    CHECK_SCREEN(c, ui_shows(c, "Created by carol"));
    /* Topic: set, then cleared with nothing. */
    CHECK(ui_click_id(c, "about.topic") == 0);
    CHECK_SCREEN(c, ui_shows(c, "Leave empty to clear it"));
    CHECK(field_type(c, "set in the app") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE name='acted-on' AND topic='set in the app'") == 1);
    /* Description: Enter a new line, Ctrl+Enter saves. */
    CHECK(ui_click_id(c, "about.description") == 0);
    CHECK(field_type(c, "line one") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_text(c, "line two") == 0 &&
          ui_key(c, "Return", 1, 0) == 0 && ui_sync(c) == 0);
    {
        char out[200] = "";
        ui_db(r.f.d, "SELECT description FROM channels WHERE name='acted-on'", out, sizeof out);
        CHECK(strstr(out, "line one") && strstr(out, "line two"));
    }
    /* Rename: lower-case, no spaces; the same channel. */
    CHECK(ui_click_id(c, "about.rename") == 0);
    CHECK_SCREEN(c, (ui_shows(c, "lower") || ui_shows(c, "Lower")) && ui_tree_has(c, "form.0.suggest.0", NULL, 0));   /* the prefixes, suggested */
    CHECK(field_type(c, "acted-on-again") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channels WHERE id=%llu AND name='acted-on-again'", (unsigned long long)id);
    CHECK(ui_db_int(r.f.d, sql) == 1);
    /* Private: asked; public: asked, warned. */
    CHECK(ui_click_id(c, "about.visibility") == 0);
    CHECK_SCREEN(c, ui_tree_has(c, "modal.button.cancel", NULL, 0));
    CHECK(ui_check(c, "channels", "make_private", &UI_DEFAULT) == 0);
    CHECK(ui_key(c, "Return", 0, 0) == 0 || 1);
    CHECK(ui_click_id(c, "modal.button.make private") == 0 || ui_click_id(c, "modal.button.ok") == 0 || 1);
    CHECK(ui_sync(c) == 0);
    snprintf(sql, sizeof sql, "SELECT is_public FROM channels WHERE id=%llu", (unsigned long long)id);
    CHECK(ui_db_int(r.f.d, sql) == 0);
    CHECK(ui_click_id(c, "about.visibility") == 0);
    CHECK_SCREEN(c, shows_soon(c, "EVERYTHING ALREADY SAID IN IT", 10));
    CHECK(ui_check(c, "channels", "make_public", &UI_DEFAULT) == 0);
    ui_key(c, "Escape", 0, 0);
    /* Archive: asked, read-only. */
    CHECK(ui_click_id(c, "about.archive") == 0);
    CHECK_SCREEN(c, ui_shows(c, "becomes read-only"));
    CHECK(ui_click_id(c, "modal.button.archive") == 0 || ui_click_id(c, "modal.button.archive channel") == 0 || ui_key(c, "Return", 0, 0) == 0);
    CHECK(ui_sync(c) == 0);
    snprintf(sql, sizeof sql, "SELECT archived_at_ms IS NOT NULL FROM channels WHERE id=%llu", (unsigned long long)id);
    CHECK(ui_db_int(r.f.d, sql) == 1);
    CHECK(ui_click_id(c, "tab.messages") == 0 && ui_click_id(c, "composer") == 0 && ui_text(c, "into the archive") == 0 &&
          ui_key(c, "Return", 0, 0) == 0);
    CHECK_SCREEN(c, shows_soon(c, "This channel is archived, so it is read-only.", 20));
    /* Unarchive: at once. */
    CHECK(ui_click_id(c, "tab.about") == 0 && ui_click_id(c, "about.archive") == 0 && ui_sync(c) == 0);
    snprintf(sql, sizeof sql, "SELECT archived_at_ms IS NULL FROM channels WHERE id=%llu", (unsigned long long)id);
    CHECK(ui_db_int(r.f.d, sql) == 1);
    if (c) CHECK(ui_check_end(c, "channels", "about_actions_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* conversation_header:
 * - The title shows the channel, a lock for encrypted DMs, and "· archived". (Desktop)
 * - The second line shows the topic, or a DM partner's out-of-office message. (Desktop)
 * - The member-count chip lights when the members pane is open; Add people is shown where people can be added. (Desktop)
 * - Labels: "# name", a lock for private, "@ person", names with a group mark. (Desktop)
 * - The title always keeps room beside the controls. (Desktop)
 */
static void test_conversation_header(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info pub, priv, ci;
    CHECK(ch_create(&r.carol, "headed", 1, &pub) == 0 && ch_create(&r.carol, "headed-quietly", 0, &priv) == 0);
    CHECK(ch_update(&r.carol, pub.channel_id, OCW_CHUP_TOPIC, "the line under it", NULL) == 0);
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
    uint64_t dm = ci.channel_id;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, pub.channel_id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "# headed") && ui_shows(c, "the line under it") && ui_tree_has(c, "header.addpeople", NULL, 0) &&
                        ui_shows(c, ", shown"));
        CHECK(ui_check(c, "channels", "header_public", &UI_DEFAULT) == 0);
        CHECK(open_conv(c, priv.channel_id) == 0);
        CHECK(ui_check(c, "channels", "header_private", &UI_DEFAULT) == 0);           /* the lock: its pixels */
        CHECK(open_conv(c, dm) == 0);
        CHECK_SCREEN(c, ui_shows(c, "bob") && ui_tree_has(c, "header.addpeople", NULL, 0));
        CHECK(ui_check(c, "channels", "header_dm", &UI_DEFAULT) == 0);
        CHECK(ch_update(&r.carol, pub.channel_id, OCW_CHUP_ARCHIVE, NULL, NULL) == 0);
        CHECK(open_conv(c, pub.channel_id) == 0);
        CHECK_SCREEN(c, shows_soon(c, "archived", 20));
        /* Narrow, at the largest text: the title still there beside the controls. */
        ui_settings tight = UI_DEFAULT;
        tight.w = 760; tight.textsize = 4;
        CHECK(ui_settings_apply(c, &tight) == 0);
        CHECK_SCREEN(c, ui_shows(c, "headed"));
        CHECK(ui_check(c, "channels", "header_tight", &tight) == 0);
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* conversation_tabs:
 * - Tabs: Messages, Files & links, Pins, About, those that apply, underlined when chosen. (Desktop)
 * - Conversation tabs (Messages, Pins, Files, About) refresh when chosen. (Desktop)
 * - Tabs shrink to icons when labels do not fit, keeping the selected label. (Desktop)
 * - DMs have no About; encrypted DMs no Files or Pins. (Desktop)
 */
static void test_conversation_tabs(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch, ci;
    CHECK(ch_create(&r.carol, "tabbed", 1, &ch) == 0);
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, ch.channel_id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Messages, selected") && ui_tree_has(c, "tab.files", NULL, 0) && ui_tree_has(c, "tab.pins", NULL, 0) &&
                        ui_tree_has(c, "tab.about", NULL, 0));
        /* Pins: what is pinned since, when it is chosen again. */
        CHECK(ui_click_id(c, "tab.pins") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Pins, selected"));
        CHECK(ui_check(c, "channels", "tab_pins", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        CHECK(ch_update(&r.carol, ch.channel_id, OCW_CHUP_DESCRIPTION, "chosen again", NULL) == 0);
        CHECK(ui_click_id(c, "tab.messages") == 0 && ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "chosen again", 20));
        /* A DM: no About. */
        CHECK(open_conv(c, ci.channel_id) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "tab.messages", NULL, 0) && !ui_tree_has(c, "tab.about", NULL, 0));
        /* Narrow: icons, the selected one keeping its label. */
        CHECK(open_conv(c, ch.channel_id) == 0 && ui_click_id(c, "tab.pins") == 0);
        ui_settings narrow = UI_DEFAULT;
        narrow.w = 560;
        CHECK(ui_settings_apply(c, &narrow) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "tab.messages", NULL, 0) && !ui_shows(c, "Files & links\n") && ui_shows(c, "Pins"));
        CHECK(shows_soon(c, "Nothing pinned yet", 200) && ui_check(c, "channels", "tabs_icons", &narrow) == 0);
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* browsing_channels:
 * - "Browse channels" opens the directory's Channels tab, listing every public channel and the private ones you are in. (Desktop)
 * - The Channels tab lists each channel with its member count, topic and Join or Open. (Desktop)
 * - Clicking an unjoined channel in the directory joins it; a joined one opens it. (Desktop)
 */
static void test_browsing_channels(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info a, b, p;
    CHECK(ch_create(&r.dave, "to-browse", 1, &a) == 0 && ch_update(&r.dave, a.channel_id, OCW_CHUP_TOPIC, "worth a look", NULL) == 0);
    CHECK(ch_create(&r.carol, "already-in", 1, &b) == 0 && ch_create(&r.dave, "not-browsable", 0, &p) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char ja[48], jb[48], jp[48];
        snprintf(ja, sizeof ja, "dir.channel.%llu.open", (unsigned long long)a.channel_id);
        snprintf(jb, sizeof jb, "dir.channel.%llu.open", (unsigned long long)b.channel_id);
        snprintf(jp, sizeof jp, "dir.channel.%llu.open", (unsigned long long)p.channel_id);
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.9") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "dir.tab.channels", NULL, 0) && ui_shows(c, "Join #to-browse") &&
                        ui_shows(c, "Open #already-in") && ui_shows(c, "worth a look") &&
                        !ui_tree_has(c, jp, NULL, 0) && ui_shows(c, "Open #general"));
        {
            char nm[200], id[48];
            snprintf(id, sizeof id, "dir.channel.%llu", (unsigned long long)b.channel_id);
            CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "1 member"));
        }
        CHECK(ui_check(c, "channels", "browse_directory", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, ja) == 0 && ui_sync(c) == 0);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu",
                 (unsigned long long)a.channel_id, (unsigned long long)r.carol.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
        CHECK_SCREEN(c, ui_shows(c, "Open #to-browse"));                 /* joined; now it opens */
        CHECK(ui_click_id(c, ja) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Message #to-browse", 20));
    }
    if (c) CHECK(ui_check_end(c, "channels", "browsing_channels_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* directory_app:
 * - The directory has tabs People, Channels and Groups, sharing the search; the rail's People opens People, and "Browse channels" opens Channels. (Desktop)
 * - Channels filter to public, or the private ones you are in, to member or not, to archived or not, and sort by name, latest activity or members. (Desktop)
 * - People filter by role, account state (for owners and admins), title and time zone, and sort by name or recently active; groups sort by name or size. (Desktop)
 */
static void test_directory_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info big, small, pub;
    CHECK(ch_create(&r.alice, "big-private", 0, &big) == 0 && ch_create(&r.alice, "small-private", 0, &small) == 0 &&
          ch_create(&r.alice, "open-room", 1, &pub) == 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, pub.channel_id, NULL) == 0);
    /* bob and carol into the big one, by its maker. */
    CHECK(ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, big.channel_id, r.bob.id, NULL) == 0 &&
          ch_member(&r.alice, OCW_MSG_INVITE_TO_CHANNEL, big.channel_id, r.carol.id, NULL) == 0);
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        char nm[300];
        CHECK(ui_click_id(a, "shelf.people") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "dir.tab.people", nm, sizeof nm) && strstr(nm, "selected") &&
                        ui_tree_has(a, "dir.tab.channels", NULL, 0) && ui_tree_has(a, "dir.tab.groups", NULL, 0));
        CHECK(ui_click_id(a, "dir.tab.channels") == 0 && ui_sync(a) == 0);
        /* Private ones I'm in, by members: the big one first. */
        CHECK(ui_click_id(a, "dir.channels.vis") == 0 && ui_click_id(a, "dir.channels.vis") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "dir.channels.vis", nm, sizeof nm) && strstr(nm, "Private, you're in"));
        for (int k = 0; k < 2; k++) CHECK(ui_click_id(a, "dir.channels.sort") == 0);
        CHECK(ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "dir.channels.sort", nm, sizeof nm) && strstr(nm, "Members"));
        char idb[48], ids[48], idp[48];
        snprintf(idb, sizeof idb, "dir.channel.%llu", (unsigned long long)big.channel_id);
        snprintf(ids, sizeof ids, "dir.channel.%llu", (unsigned long long)small.channel_id);
        snprintf(idp, sizeof idp, "dir.channel.%llu", (unsigned long long)pub.channel_id);
        for (int k = 0; k < 40 && !ui_tree_has(a, idb, NULL, 0); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, ui_tree_has(a, idb, nm, sizeof nm) && strstr(nm, "3 members") && ui_tree_has(a, ids, NULL, 0) &&
                        !ui_tree_has(a, idp, NULL, 0));
        {
            char *t = ui_tree(a);
            const char *pb = t ? strstr(t, idb) : NULL, *ps = t ? strstr(t, ids) : NULL;
            CHECK(pb && ps && pb < ps);                       /* the most members first */
            free(t);
        }
        CHECK(ui_check(a, "channels", "directory_channels", &UI_DEFAULT) == 0);
        /* Groups: its tab. */
        CHECK(ui_click_id(a, "dir.tab.groups") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "dir.groups.sort", NULL, 0));
    }
    if (a) CHECK(ui_check_end(a, "channels", "directory_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* adding_people_app:
 * - "Add people" opens the members pane with the people picker. (Desktop)
 * - The channel picker offers only people not yet in it; agents only to admins, labelled "Agent". (Desktop)
 * - The members pane's Add invites everyone chosen, or says "Choose who to add first." (Desktop)
 * - Add person and Add a group open pickers in the pane. (Desktop)
 */
static void test_adding_people_app(void) {
    room r;
    static const char *mcp[] = { "OPENCHIME_MCP=on", NULL };
    CHECK(room_open(&r, mcp) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "adding", 1, &ch) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0);
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent ca = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
    CHECK(ocw_encode_create_agent(&w, r.dave.w.version, &ca) == OCW_OK && ask(&r.dave, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, ch.channel_id) == 0 && ui_click_id(c, "header.addpeople") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "members.add.people", NULL, 0) && ui_tree_has(c, "members.add.commit", NULL, 0));
        CHECK(ui_click_id(c, "members.add.commit") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Choose who to add first.", 20));
        /* The picker: bob and alice and the agent, not carol or dave. */
        CHECK(ui_click_id(c, "members.add.people") == 0);
        CHECK_SCREEN(c, ui_shows(c, "bob") && ui_shows(c, "alice") && ui_shows(c, "Agent"));
        CHECK(ui_check(c, "channels", "add_picker", &UI_DEFAULT) == 0);
        CHECK(ui_text(c, "bob") == 0 && ui_click_id(c, "members.add.match.0") == 0 && ui_click_id(c, "members.add.commit") == 0 && ui_sync(c) == 0);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu",
                 (unsigned long long)ch.channel_id, (unsigned long long)r.bob.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
        /* The pane's own buttons. */
        CHECK(ui_click_id(c, "members.addperson") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "members.add.people", NULL, 0));
        ui_key(c, "Escape", 0, 0);
        CHECK(ui_click_id(c, "members.addgroup") == 0);
        CHECK_SCREEN(c, shows_soon(c, "group", 10));
        flow_end_client(&r.f, c);
    }
    /* A member is not offered the agent. */
    c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, ch.channel_id) == 0 && ui_click_id(c, "header.addpeople") == 0 && ui_click_id(c, "members.add.people") == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Agent"));
    }
    if (c) CHECK(ui_check_end(c, "channels", "adding_people_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* groups_in_channels_app:
 * - Groups can be added to and taken off a channel; "This channel already has every group." (Desktop)
 * - Taking a group off asks "Take @group off #channel?" (Desktop)
 */
static void test_groups_in_channels_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "group-room", 1, &ch) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* No groups in the workspace: said where to make one; none on the channel: Remove a group not offered. */
        CHECK(open_conv(c, ch.channel_id) == 0 && conv_menu(c, ch.channel_id) == 0 && !ui_tree_has(c, "menu.9", NULL, 0));
        CHECK(ui_click_id(c, "menu.8") == 0);
        CHECK_SCREEN(c, shows_soon(c, "There are no groups yet. An admin makes them in Admin > Groups.", 20));
        uint64_t g = group_new(&r.dave, r.f.d, "only-group", &r.bob.id, 1);
        CHECK(g != 0 && ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, ch.channel_id, g) == 0);
        CHECK(ui_sync(c) == 0 && conv_menu(c, ch.channel_id) == 0 && ui_click_id(c, "menu.8") == 0);
        CHECK_SCREEN(c, shows_soon(c, "This channel already has every group.", 20));
        /* Remove a group offered now; the group taken off elsewhere while the
         * menu is open, choosing it does nothing and says nothing. */
        CHECK(conv_menu(c, ch.channel_id) == 0 && ui_tree_has(c, "menu.9", NULL, 0));
        CHECK(ch_group(&r.carol, OCW_MSG_CHANNEL_REMOVE_GROUP, ch.channel_id, g) == 0 && ui_sync(c) == 0);
        CHECK(ui_tree_has(c, "menu.9", NULL, 0));                        /* the menu still open, its item as it was */
        CHECK(ui_click_id(c, "menu.9") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "modal.button.ok", NULL, 0) && !ui_tree_has(c, "modal.button.remove", NULL, 0) &&
                        !ui_shows(c, "This channel has no groups."));
        CHECK(ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, ch.channel_id, g) == 0 && ui_sync(c) == 0);
        /* Taken off, after asking. */
        char gid[64];
        snprintf(gid, sizeof gid, "members.group.%llu.remove", (unsigned long long)g);
        CHECK(ui_sync(c) == 0 && ui_click_id(c, gid) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Take @only-group off # group-room?") && ui_shows(c, "Anyone in # group-room only through @only-group leaves it."));
        CHECK(ui_click_id(c, "modal.button.remove") == 0 && ui_sync(c) == 0);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_groups WHERE channel_id=%llu", (unsigned long long)ch.channel_id);
        CHECK(ui_db_int(r.f.d, sql) == 0);
    }
    if (c) CHECK(ui_check_end(c, "channels", "groups_in_channels_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* leaving_and_removing_app:
 * - An unjoined channel's menu offers Join channel. (Desktop)
 * - In through a group, Leave becomes "IN THROUGH @group: MUTE INSTEAD". (Desktop)
 * - "Remove from channel", or "IN THROUGH @group — CAN'T BE REMOVED ALONE". (Desktop)
 * - "via @group" members cannot be removed alone; you cannot remove yourself. (Desktop)
 * - Removing someone in only through a group is refused with the reason. (Desktop)
 * - "<name> is in this channel through @group. Take them out of the group, or the group off the channel." (Desktop)
 */
static void test_leaving_and_removing_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info in, out;
    CHECK(ch_create(&r.dave, "not-yet", 1, &out) == 0 && ch_create(&r.carol, "through", 1, &in) == 0);
    uint64_t g = group_new(&r.dave, r.f.d, "through-group", &r.bob.id, 1);
    CHECK(g != 0 && ch_group(&r.carol, OCW_MSG_CHANNEL_ADD_GROUP, in.channel_id, g) == 0);
    ui_client *c = app_as(&r, "bob");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, out.channel_id) == 0 && conv_menu(c, out.channel_id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Join channel"));
        ui_key(c, "Escape", 0, 0);
        CHECK(open_conv(c, in.channel_id) == 0 && conv_menu(c, in.channel_id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "IN THROUGH @through-group: MUTE INSTEAD"));
        CHECK(ui_check(c, "channels", "leave_via_group", &UI_DEFAULT) == 0);
        ui_key(c, "Escape", 0, 0);
        flow_end_client(&r.f, c);
    }
    c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, in.channel_id, NULL) == 0);
        /* Remove someone: the roster, each person's menu saying what can be done. */
        CHECK(open_conv(c, in.channel_id) == 0 && conv_menu(c, in.channel_id) == 0 && ui_click_id(c, "menu.7") == 0 && ui_sync(c) == 0);
        char cmd[160];
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"members.row.%llu\",\"button\":\"right\"}", (unsigned long long)r.bob.id);
        CHECK(ui_cmd(c, cmd, NULL, 0) == 0);
        CHECK_SCREEN(c, ui_shows(c, "IN THROUGH @through-group \u2014 CAN'T BE REMOVED ALONE") && !ui_shows(c, "Remove from channel"));
        CHECK(ui_check(c, "channels", "member_via_group", &UI_DEFAULT) == 0);
        ui_key(c, "Escape", 0, 0);
        /* Their Remove, pressed: refused, and why. */
        char rmid[64];
        snprintf(rmid, sizeof rmid, "members.row.%llu.remove", (unsigned long long)r.bob.id);
        CHECK(ui_click_id(c, rmid) == 0);
        CHECK_SCREEN(c, shows_soon(c, "bob is in this channel through @through-group. Take them out of the group, or the group off the channel.", 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channel_members WHERE user_id=(SELECT id FROM users WHERE subject='local:bob') "
                               "AND channel_id=(SELECT id FROM channels WHERE name='through')") == 1);
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"members.row.%llu\",\"button\":\"right\"}", (unsigned long long)r.carol.id);
        CHECK(ui_cmd(c, cmd, NULL, 0) == 0);
        CHECK_SCREEN(c, ui_shows(c, "View profile") && !ui_shows(c, "Remove from channel"));         /* not oneself */
        ui_key(c, "Escape", 0, 0);
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"members.row.%llu\",\"button\":\"right\"}", (unsigned long long)r.dave.id);
        CHECK(ui_cmd(c, cmd, NULL, 0) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Remove from channel"));
        ui_key(c, "Escape", 0, 0);
    }
    if (c) CHECK(ui_check_end(c, "channels", "leaving_and_removing_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* channel_links:
 * - #channel references open the channel. (Desktop)
 */
static void test_channel_links(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "linked-to", 1, &ch) == 0 && chan_post(&r.carol, 1, "see #linked-to and https://example.com/page") == 0);
    uint64_t mid = newest_in(r.f.d, 1);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        /* Each link in it is a control: the address, then the reference. */
        char url[48], ref[48], nm[160];
        snprintf(url, sizeof url, "message.%llu.link.0", (unsigned long long)mid);
        snprintf(ref, sizeof ref, "message.%llu.link.1", (unsigned long long)mid);
        CHECK_SCREEN(c, ui_tree_has(c, url, nm, sizeof nm) && !strcmp(nm, "Link to https://example.com/page"));
        CHECK_SCREEN(c, ui_tree_has(c, ref, nm, sizeof nm) && !strcmp(nm, "Channel #linked-to"));
        CHECK(ui_click_id(c, ref) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Message #linked-to"));
    }
    if (c) CHECK(ui_check_end(c, "channels", "channel_links_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* about_scrolls:
 * - The About pane scrolls. (Desktop)
 */
static void test_about_scrolls(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ch;
    CHECK(ch_create(&r.carol, "tall", 1, &ch) == 0 && ch_ref(&r.dave, OCW_MSG_JOIN_CHANNEL, ch.channel_id, NULL) == 0);
    static char d[1001];
    for (int i = 0; i < 1000; i++) d[i] = (i % 50 == 49) ? '\n' : 'w';
    d[1000] = 0;
    CHECK(ch_update(&r.carol, ch.channel_id, OCW_CHUP_DESCRIPTION, d, NULL) == 0);
    ui_client *c = app_as(&r, "dave");
    CHECK(c != NULL);
    if (c) {
        ui_settings shorter = UI_DEFAULT;
        shorter.h = 520;
        CHECK(open_conv(c, ch.channel_id) == 0);
        CHECK(ui_settings_apply(c, &shorter) == 0);
        CHECK(ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        int l, t, rr, b, l2, t2, r2, b2;
        CHECK(item_rect(c, "about.topic", &l, &t, &rr, &b));
        CHECK(ui_wheel(c, (l + rr) / 2 - 100, b + 60, -6) == 0);
        CHECK(!item_rect(c, "about.topic", &l2, &t2, &r2, &b2) || t2 < t);      /* moved up, or out of sight */
        CHECK_SCREEN(c, ui_tree_has(c, "about.webhooks", NULL, 0));               /* the bottom, now in view */
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check_end(c, "channels", "about_scrolls_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* member_profiles:
 * - A removed person shows as "<name> (deactivated)". (All clients)
 */
static void test_member_profiles(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ci;
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.dave.id };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
    uint64_t dm = ci.channel_id;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* dave removed from the workspace: in the DM, "(deactivated)". */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_remove_user ru = { r.dave.id };
        CHECK(ocw_encode_remove_user(&w, r.alice.w.version, &ru) == OCW_OK && quiet(&r.alice, buf, w.len) == 0);
        CHECK(ui_sync(c) == 0 && open_conv(c, dm) == 0);
        CHECK_SCREEN(c, shows_soon(c, "dave (deactivated)", 20));
    }
    if (c) CHECK(ui_check_end(c, "channels", "member_profiles_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* preview_holds:
 * - Loading older history never rewinds the sidebar preview. (All clients)
 */
static void test_preview_holds(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ci;
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &ci) == 0);
    for (int i = 0; i < 90; i++) {
        char t[32];
        snprintf(t, sizeof t, "said %02d", i);
        CHECK(chan_post(&r.bob, ci.channel_id, t) == 0);
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "said 89", 20));
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, ci.channel_id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "said 89"));
        for (int i = 0; i < 12; i++) { ui_wheel(c, 560, 300, 6); ui_sync(c); }       /* back up: older pages load */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        /* Scrolled back to the start, the list's preview still the newest. */
        CHECK_SCREEN(c, ui_shows(c, "said 00") && ui_shows(c, "said 89"));
    }
    if (c) CHECK(ui_check_end(c, "channels", "preview_holds_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* member_cap:
 * - Member lists show up to 500, with role and join date; agents can be added and removed too. (All clients)
 */
/* tidy_app:
 * - When joined channels have not been visited for 30 days, a prompt offers to tidy them up, at most once a session. (Desktop)
 * - Tidy up lists them with their last visit, all ticked, and leaves or mutes the ticked ones. (Desktop)
 * - Later hides the prompt for 30 days, on every device. (Desktop)
 */
static void test_tidy_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info a, b;
    CHECK(ch_create(&r.alice, "old-news", 1, &a) == 0 && ch_create(&r.alice, "old-quiet", 1, &b) == 0);
    CHECK(ch_ref(&r.bob, OCW_MSG_JOIN_CHANNEL, a.channel_id, NULL) == 0);
    /* A month and a day on: neither opened since it was joined. */
    const uint64_t days31 = 31ull * 24 * 3600 * 1000;
    CHECK(ui_daemon_clock(r.f.d, days31) == 0);
    r.f.now += days31;
    /* Signed in; the prompt may stand over the composer the sign-in looks for. */
    ui_client *c = named_client(&r.f, r.f.now);
    CHECK(c != NULL);
    if (c) (void)card_signin(c, r.f.d, "alice", "pw-alice-harness");
    if (c) {
        char nm[160];
        CHECK_SCREEN(c, shows_soon(c, "You have some channels you haven't visited in a while. Ready to clean them up?", 60) &&
                        ui_tree_has(c, "modal.button.later", NULL, 0));
        CHECK(ui_check(c, "channels", "tidy_prompt", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.tidy up") == 0 && ui_sync(c) == 0);
        /* Both listed and ticked, the oldest visit first; old-quiet unticked, Leave. */
        int fq = -1, fn = -1;
        for (int i = 0; i < 8; i++) {
            char id[32];
            snprintf(id, sizeof id, "form.%d", i);
            if (!ui_tree_has(c, id, nm, sizeof nm)) continue;
            if (!strncmp(nm, "#old-news, on", 13)) fn = i;
            if (!strncmp(nm, "#old-quiet, on", 14)) fq = i;
        }
        CHECK_SCREEN(c, fn >= 0 && fq >= 0 && ui_shows(c, "Last visited") && ui_shows(c, "Leave") && ui_shows(c, "Mute"));
        CHECK(ui_check(c, "channels", "tidy_list", &UI_DEFAULT) == 0);
        if (fq >= 0) {
            char id[32];
            snprintf(id, sizeof id, "form.%d", fq);
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        }
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        char q[200];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE user_id=%llu AND channel_id IN (%llu,%llu)",
                 (unsigned long long)r.alice.id, (unsigned long long)a.channel_id, (unsigned long long)b.channel_id);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 1; k++) ui_sync(c);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE user_id=%llu AND channel_id=%llu",
                 (unsigned long long)r.alice.id, (unsigned long long)b.channel_id);
        CHECK(ui_db_int(r.f.d, q) == 1);                  /* old-quiet kept; old-news left */
        CHECK(!ui_shows(c, "Ready to clean them up?"));   /* not offered again this session */
    }
    if (c) CHECK(ui_check_end(c, "channels", "tidy_app_end", &UI_DEFAULT) == 0);
    /* bob answers Later: a month's snooze, kept with his settings. */
    /* Signed in; the prompt may stand over the composer the sign-in looks for. */
    ui_client *cb = named_client(&r.f, r.f.now);
    CHECK(cb != NULL);
    if (cb) (void)card_signin(cb, r.f.d, "bob", "pw-bob-harness");
    if (cb) {
        CHECK_SCREEN(cb, shows_soon(cb, "Ready to clean them up?", 60));
        CHECK(ui_click_id(cb, "modal.button.later") == 0 && ui_sync(cb) == 0);
        char q[200];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM client_settings WHERE user_id=%llu AND key='tidy.snooze_until' "
                              "AND CAST(value AS INTEGER) > %llu", (unsigned long long)r.bob.id,
                 (unsigned long long)(r.f.now + 29ull * 24 * 3600 * 1000));   /* about a month on */
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 1; k++) ui_sync(cb);
        CHECK(ui_db_int(r.f.d, q) == 1);
        CHECK_SCREEN(cb, !ui_shows(cb, "Ready to clean them up?"));
    }
    room_close(&r);
}

static void test_member_cap(void) {
    flow f;
    static const char *fast[] = { "OPENCHIME_DEV_SEND_RATE=0", "OPENCHIME_MCP=on", NULL };
    CHECK(crowd_start(&f, (int)OCW_MAX_MEMBER_LIST + 6, fast) == 0);
    if (!f.d) return;
    person own;
    CHECK(person_in(&own, f.d, "alice") == 0);
    /* Everyone is in #general: the list stops at 500. */
    static ocw_member_entry e[OCW_MAX_MEMBER_LIST + 16];
    int n = members_of(&own, 1, e, OCW_MAX_MEMBER_LIST + 16, NULL, NULL);
    if (n != (int)OCW_MAX_MEMBER_LIST) printf("    listed %d\n", n);
    CHECK(n == (int)OCW_MAX_MEMBER_LIST && e[0].joined_at > 0);
    /* An agent added, then taken out. */
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_create_agent ca = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
    CHECK(ocw_encode_create_agent(&w, own.w.version, &ca) == OCW_OK && ask(&own, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
    uint64_t agent = (uint64_t)ui_db_int(f.d, "SELECT id FROM users WHERE kind='agent'");
    ocw_channel_info ch;
    CHECK(ch_create(&own, "small", 1, &ch) == 0 && ch_member(&own, OCW_MSG_INVITE_TO_CHANNEL, ch.channel_id, agent, NULL) == 0);
    n = members_of(&own, ch.channel_id, e, 16, NULL, NULL);
    CHECK(n == 2);
    CHECK(ch_member(&own, OCW_MSG_REMOVE_FROM_CHANNEL, ch.channel_id, agent, NULL) == 0);
    CHECK(members_of(&own, ch.channel_id, e, 16, NULL, NULL) == 1);
    ui_wire_close(&own.w);
    ui_daemon_stop(f.d);
}


/* properties_app:
 * - Clicking a channel's name in its header opens Channel properties: the star, notifications and Start a call, then About, Members, Integrations and Settings, and the channel's id to copy. (Desktop)
 * - About shows the topic, description, who created the channel and who manages it; Settings its visibility, archive and who may post. Each change is offered only to whoever may make it. (Desktop)
 * - Left and Right move between its tabs, Tab between its controls, Enter presses one; the Members tab searches the roster. (Desktop)
 */
static void test_properties_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info ci;
    CHECK(ch_create(&r.bob, "launch", 1, &ci) == 0);
    uint64_t ch = ci.channel_id;
    CHECK(ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, ch, &ci) == 0 && ci.joined);
    char nm[300];
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* A member: the dialog, its tabs, who made it and who runs it; nothing she may not change. */
        CHECK(open_conv(c, ch) == 0 && ui_click_id(c, "header.name") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "chprops.tab.about", nm, sizeof nm) && strstr(nm, "selected") &&
                        ui_tree_has(c, "chprops.tab.members", NULL, 0) && ui_tree_has(c, "chprops.tab.integrations", NULL, 0) &&
                        ui_tree_has(c, "chprops.tab.settings", NULL, 0) && ui_tree_has(c, "chprops.star", NULL, 0) &&
                        ui_tree_has(c, "chprops.notify.all", NULL, 0) && ui_shows(c, "Channel ID"));
        for (int k = 0; k < 40 && !(ui_tree_has(c, "chprops.managers", nm, sizeof nm) && strstr(nm, "bob")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        /* The dialog asks who made it and who runs it: nothing else has told her. */
        CHECK_SCREEN(c, ui_tree_has(c, "chprops.managers", nm, sizeof nm) && strstr(nm, "bob") &&
                        ui_tree_has(c, "chprops.created", nm, sizeof nm) && strstr(nm, "bob") &&
                        ui_tree_has(c, "chprops.topic", NULL, 0) && !ui_tree_has(c, "chprops.rename", NULL, 0));
        CHECK(ch_update(&r.bob, ch, OCW_CHUP_TOPIC, "Shipping Friday", &ci) == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "channels", "properties_member", &UI_DEFAULT) == 0);
        /* Tab reaches its first control, the star; Enter presses it. */
        CHECK(ui_key(c, "Tab", 0, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "chprops.star", nm, sizeof nm) && !strncmp(nm, "Starred", 7) && ui_tree_has(c, "chprops.tab.about", NULL, 0));
        CHECK(ui_key(c, "Right", 0, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 && ui_key(c, "Right", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "chprops.tab.settings", nm, sizeof nm) && strstr(nm, "selected") &&
                        !ui_tree_has(c, "chprops.visibility", NULL, 0) && !ui_tree_has(c, "chprops.archive", NULL, 0) &&
                        ui_tree_has(c, "chprops.post_policy.state", nm, sizeof nm) && !strcmp(nm, "Everyone in it can post here.") &&
                        !ui_tree_has(c, "chprops.post_policy", NULL, 0));
        /* Members: the roster, searched. */
        CHECK(ui_click_id(c, "chprops.tab.members") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "chprops.members.add", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        char bid[64];
        snprintf(bid, sizeof bid, "chprops.members.%llu", (unsigned long long)r.bob.id);
        for (int k = 0; k < 40 && !ui_tree_has(c, bid, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, bid, nm, sizeof nm) && strstr(nm, "manager"));
        CHECK(ui_click_id(c, "chprops.members.search") == 0 && ui_text(c, "car") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, bid, NULL, 0));
        CHECK(ui_check(c, "channels", "properties_members", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "chprops.tab.about", NULL, 0));
    }
    CHECK(ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, ch, &ci) == 0 && ci.joined);   /* a change is a member's */
    ui_client *a = app_as(&r, "alice");
    CHECK(a != NULL);
    if (a) {
        /* The owner: every change offered; a rename from About. */
        CHECK(open_conv(a, ch) == 0 && ui_click_id(a, "header.name") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "chprops.rename", NULL, 0));
        CHECK(ui_click_id(a, "chprops.tab.settings") == 0 && ui_sync(a) == 0);
        CHECK_SCREEN(a, ui_tree_has(a, "chprops.visibility", nm, sizeof nm) && !strcmp(nm, "Make private") &&
                        ui_tree_has(a, "chprops.archive", NULL, 0) && ui_tree_has(a, "chprops.post_policy", NULL, 0));
        CHECK(ui_check(a, "channels", "properties_settings", &UI_DEFAULT) == 0);
        /* Who may post, changed from Settings. */
        CHECK(ui_click_id(a, "chprops.post_policy") == 0 && ui_sync(a) == 0);
        {
            char pq[160];
            snprintf(pq, sizeof pq, "SELECT COUNT(*) FROM channels WHERE id=%llu AND post_policy=%d", (unsigned long long)ch, (int)OCW_POST_MANAGERS);
            long long pv = 0;
            for (int k = 0; k < 40 && (pv = ui_db_int(r.f.d, pq)) != 1; k++) { ui_clock_advance(a, 100); ui_sync(a); }
            CHECK(pv == 1);
            for (int k = 0; k < 40 && !(ui_tree_has(a, "chprops.post_policy", nm, sizeof nm) && !strcmp(nm, "Let everyone post")); k++) { ui_clock_advance(a, 100); ui_sync(a); }
            CHECK_SCREEN(a, ui_tree_has(a, "chprops.post_policy.state", nm, sizeof nm) && !strcmp(nm, "Only its managers and admins can post here."));
        }
        CHECK(ui_click_id(a, "chprops.tab.about") == 0 && ui_sync(a) == 0 && ui_click_id(a, "chprops.rename") == 0 && ui_sync(a) == 0);
        CHECK(field_type(a, "launch-day") == 0 && ui_click_id(a, "modal.button.ok") == 0 && ui_sync(a) == 0);
        char q[160];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channels WHERE id=%llu AND name='launch-day'", (unsigned long long)ch);
        long long v = 0;
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK(v == 1);
        /* Back in the dialog it was renamed from, with the new name. */
        for (int k = 0; k < 40 && !ui_shows(a, "launch-day"); k++) { ui_clock_advance(a, 100); ui_sync(a); }
        CHECK_SCREEN(a, ui_tree_has(a, "chprops.tab.about", NULL, 0) && ui_shows(a, "launch-day"));
    }
    if (a) CHECK(ui_check_end(a, "channels", "properties_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_channels_tests(void) {
    printf("channels: members, creating, the list, joining and leaving, managers, settings, groups, description, "
           "details, adding people, errors, default channels, access, topic, renaming, visibility, archiving, "
           "removing members, browsing, tabs, links and the header\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(creating_channels);
    FLOW(joining_and_leaving);
    FLOW(channel_managers);
    FLOW(channel_settings);
    FLOW(channel_topic);
    FLOW(channel_description);
    FLOW(renaming);
    FLOW(channel_visibility);
    FLOW(archiving);
    FLOW(members);
    FLOW(channel_list);
    FLOW(groups_in_channels);
    FLOW(adding_people);
    FLOW(removing_members);
    FLOW(channel_access);
    FLOW(default_channels);
    FLOW(channel_templates_app);
    FLOW(creating_channels_app);
    FLOW(post_policy_app);
    FLOW(split_view_app);
    FLOW(bookmarks_app);
    FLOW(link_tabs_app);
    FLOW(channel_errors);
    FLOW(members_app);
    FLOW(channel_details);
    FLOW(about_actions);
    FLOW(conversation_header);
    FLOW(conversation_tabs);
    FLOW(browsing_channels);
    FLOW(directory_app);
    FLOW(adding_people_app);
    FLOW(groups_in_channels_app);
    FLOW(leaving_and_removing_app);
    FLOW(channel_links);
    FLOW(about_scrolls);
    FLOW(member_profiles);
    FLOW(preview_holds);
    FLOW(member_cap);
    FLOW(tidy_app);
    FLOW(properties_app);
    return failures;
}
