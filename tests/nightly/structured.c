/* Structured messages: polls, to-do lists, snippets, the poll composer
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

static long long qs(ui_daemon *d, const char *fmt, unsigned long long a, unsigned long long b) {
    char sql[600];
    snprintf(sql, sizeof sql, fmt, a, b);
    return ui_db_int(d, sql);
}

/* Send `buf` and wait for the answer: 0, or the ERROR's code, its reason into `why`. */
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

/* A poll posted by `p`: its message id (0 on refusal, the code into `err`). */
static uint64_t poll_post(person *p, ui_daemon *d, uint64_t ch, uint64_t parent, const char *q, uint8_t flags, uint64_t close_at,
                          int n, const char *const *opts, int *err) {
    static unsigned tag = 0;
    static uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_post_poll pp; memset(&pp, 0, sizeof pp);
    pp.channel_id = ch; pp.parent_id = parent; pp.question = ocw_slice_str(q); pp.flags = flags; pp.close_at_ms = close_at;
    tag++; pp.idem[0] = (uint8_t)tag; pp.idem[1] = (uint8_t)(tag >> 8); pp.idem[2] = 0x9a;
    pp.n_options = (uint8_t)n;
    for (int i = 0; i < n && i < OCW_POLL_MAX_OPTIONS; i++) pp.options[i] = ocw_slice_str(opts[i]);
    if (ocw_encode_post_poll(&w, p->w.version, &pp) != OCW_OK) { if (err) *err = -1; return 0; }
    int rc = answer(p, buf, w.len, NULL, 0);
    if (err) *err = rc;
    if (rc) return 0;
    return (uint64_t)qs(d, "SELECT MAX(message_id) FROM polls WHERE %llu>0 AND %llu>0", 1, 1);
}

static int vote(person *p, uint64_t ch, uint64_t mid, int n, const uint8_t *picks, char *why, size_t cap) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_vote v; memset(&v, 0, sizeof v);
    v.channel_id = ch; v.message_id = mid; v.count = (uint8_t)n;
    for (int i = 0; i < n; i++) v.picks[i] = picks[i];
    return ocw_encode_vote(&w, p->w.version, &v) == OCW_OK ? answer(p, buf, w.len, why, cap) : -1;
}

/* The last POLL `p` was sent for `mid` since it last looked, into `pm`. */
static int poll_seen(person *p, uint64_t mid, ocw_poll_msg *pm) {
    static uint64_t token = 11ull << 48;
    static uint8_t tmp[OCW_MAX_FRAME_SIZE], keep[OCW_MAX_FRAME_SIZE];
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return 0;
    int got = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int k = ui_wire_frame(&p->w, tmp, sizeof tmp);
        if (k < 0 || ocw_parse_frame(tmp, (size_t)k, &h, &r) != OCW_OK) return got;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return got; continue; }
        if (h.msg_type == OCW_MSG_POLL) {
            memcpy(keep, tmp, (size_t)k);
            ocw_header h2; ocw_rbuf r2;
            ocw_parse_frame(keep, (size_t)k, &h2, &r2);
            ocw_poll_msg t;
            if (ocw_decode_poll(&r2, &t) == OCW_OK && t.message_id == mid) { *pm = t; got = 1; }
        }
    }
}

/* Who voted for what in `mid`, as `p` is told: their number, or the ERROR's code negated. */
static int voters_of(person *p, uint64_t ch, uint64_t mid, ocw_poll_voter *v, int cap) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_list_poll_voters lv = { ch, mid };
    synced(p);
    if (ocw_encode_list_poll_voters(&w, p->w.version, &lv) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -9999;
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -9999;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? -(int)e.code : -9999; }
        if (t == OCW_MSG_POLL_VOTERS) {
            uint16_t n = 0; uint64_t m = 0;
            return ocw_decode_poll_voters(&r, v, (uint16_t)cap, &n, &m) == OCW_OK && m == mid ? n : -9999;
        }
    }
    return -9999;
}

static int poll_edit(person *p, uint64_t ch, uint64_t mid, uint8_t flags, uint64_t close_at, int n, const char *const *opts, char *why, size_t cap) {
    static uint8_t buf[4096]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_edit_poll e; memset(&e, 0, sizeof e);
    e.channel_id = ch; e.message_id = mid; e.flags = flags; e.close_at_ms = close_at; e.n_options = (uint8_t)n;
    for (int i = 0; i < n; i++) e.options[i] = ocw_slice_str(opts[i]);
    return ocw_encode_edit_poll(&w, p->w.version, &e) == OCW_OK ? answer(p, buf, w.len, why, cap) : -1;
}

/* Frames that reached `p` since it last looked: how many were of `type`, and
 * how many were anything else (a SYNC's barrier aside), into `others`. */
static int frames_of(person *p, uint16_t type, int *others) {
    static uint64_t token = 13ull << 48;
    static uint8_t tmp[OCW_MAX_FRAME_SIZE];
    uint8_t sb[64]; ocw_wbuf w; ocw_wbuf_init(&w, sb, sizeof sb);
    ocw_sync sy = { ++token };
    if (others) *others = 0;
    if (ocw_encode_sync(&w, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, sb, w.len) != 0) return -1;
    int n = 0;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int k = ui_wire_frame(&p->w, tmp, sizeof tmp);
        if (k < 0 || ocw_parse_frame(tmp, (size_t)k, &h, &r) != OCW_OK) return -1;
        if (h.msg_type == OCW_MSG_SYNC_DONE) { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return n; continue; }
        if (h.msg_type == type) n++;
        else if (others) (*others)++;
    }
}

/* polls:
 * - A person can post a poll in a channel or a thread. (All clients)
 * - A person can post a poll in a channel or thread; options are up to 100 bytes; bad input is refused before sending. (All clients)
 * - A poll has a question, 2 to 10 named options, no files, and an optional future closing time. (All clients)
 * - A poll with no options is refused. (Server)
 * - A poll can allow several choices, be anonymous, and close at a set time. (All clients)
 * - A person can vote in a poll. (All clients)
 * - A vote replaces your whole selection; an empty one withdraws it. (All clients)
 * - Votes are refused after closing, with too many picks, or unknown or repeated options. (All clients)
 * - Votes notify nobody. (Server)
 * - Votes notify nobody; the new tally reaches the conversation. (All clients)
 * - Everyone sees a poll's tally; each person sees only their own choices. (All clients)
 * - A poll can allow several choices and be anonymous; everyone sees the tally, voter count and their own choice. (All clients)
 * - A person's own choices show on all their devices. (All clients)
 * - A person can list a poll's voters. (All clients)
 * - Readers can see who voted for what, except in anonymous polls. (All clients)
 * - Up to 4,096 voters are listed for a poll. (All clients)
 * - Votes share the reaction limit; extra votes are refused with "vote rate exceeded". (All clients)
 * - A past deadline closes a poll. (All clients)
 * - Errors read invalid poll, "the poll has closed", or the poll already has votes. (All clients)
 */
static void test_polls(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static const char *two[] = { "tea", "coffee" };
    static const char *three[] = { "red", "green", "blue" };
    char big[102]; memset(big, 'o', 101); big[101] = 0;
    const char *toolong[] = { "fine", big };
    int err = 0;
    char why[96];
    /* Refused: no options, one, eleven, an option over 100 bytes, a deadline already past. */
    CHECK(!poll_post(&r.carol, r.f.d, 1, 0, "nothing to pick?", 0, 0, 0, NULL, &err) && err == OCW_ERR_INVALID_POLL);
    CHECK(!poll_post(&r.carol, r.f.d, 1, 0, "one?", 0, 0, 1, two, &err) && err == OCW_ERR_INVALID_POLL);
    CHECK(!poll_post(&r.carol, r.f.d, 1, 0, "long?", 0, 0, 2, toolong, &err) && err == OCW_ERR_INVALID_POLL);
    CHECK(!poll_post(&r.carol, r.f.d, 1, 0, "past?", 0, UI_T0 - 1000, 2, two, &err) && err == OCW_ERR_INVALID_POLL);
    CHECK(!strcmp(ocw_error_text(OCW_ERR_INVALID_POLL), "a poll needs a question and two to ten options, and a vote only options it has"));
    /* Posted: everyone given it, the tally at nothing. */
    ocw_poll_msg pm;
    poll_seen(&r.dave, 0, &pm);
    uint64_t p1 = poll_post(&r.carol, r.f.d, 1, 0, "tea or coffee?", 0, 0, 2, two, &err);
    CHECK(p1 && poll_seen(&r.dave, p1, &pm) && pm.n_options == 2 && pm.voters == 0 && pm.options[0].count == 0);
    /* In a thread too. */
    CHECK(chan_post(&r.bob, 1, "a root for a poll") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    uint64_t pt = poll_post(&r.carol, r.f.d, 1, root, "in the thread?", 0, 0, 2, two, &err);
    CHECK(pt && qs(r.f.d, "SELECT parent_id=%llu FROM messages WHERE id=%llu", root, pt) == 1);
    /* Votes: replace, withdraw; the tally to all, each one's own to them alone; nobody notified. */
    uint8_t a0[1] = { 0 }, a1[1] = { 1 };
    int others = 0;
    frames_of(&r.alice, OCW_MSG_POLL, NULL);
    CHECK(vote(&r.bob, 1, p1, 1, a0, why, sizeof why) == 0);
    CHECK(frames_of(&r.alice, OCW_MSG_POLL, &others) == 1 && others == 0);       /* the tally, and nothing else: no notice */
    CHECK(poll_seen(&r.dave, p1, &pm) && pm.voters == 1 && pm.options[0].count == 1 && !(pm.flags & OCW_POLL_HAS_MINE));
    person b2;
    CHECK(person_in(&b2, r.f.d, "bob") == 0);
    poll_seen(&b2, 0, &pm);
    CHECK(vote(&r.bob, 1, p1, 1, a1, why, sizeof why) == 0);
    CHECK(poll_seen(&b2, p1, &pm) && (pm.flags & OCW_POLL_HAS_MINE) && pm.mine == 2 && pm.options[0].count == 0 && pm.options[1].count == 1);
    ui_wire_close(&b2.w);
    CHECK(vote(&r.bob, 1, p1, 0, NULL, why, sizeof why) == 0 && poll_seen(&r.dave, p1, &pm) && pm.voters == 0);
    /* Refused votes: two picks on a single-choice poll, an unknown option, one twice. */
    uint8_t both[2] = { 0, 1 }, nine[1] = { 9 }, twice[2] = { 0, 0 };
    CHECK(vote(&r.bob, 1, p1, 2, both, why, sizeof why) == OCW_ERR_INVALID_POLL);
    CHECK(vote(&r.bob, 1, p1, 1, nine, why, sizeof why) == OCW_ERR_INVALID_POLL);
    /* Multiple choice, anonymous, closing in a minute. */
    uint64_t pa = poll_post(&r.carol, r.f.d, 1, 0, "which colours?", OCW_POLL_MULTI | OCW_POLL_ANONYMOUS, UI_T0 + 60000, 3, three, &err);
    person watch;
    CHECK(pa && person_in(&watch, r.f.d, "alice") == 0);
    poll_seen(&watch, 0, &pm);
    CHECK(vote(&r.bob, 1, pa, 2, both, why, sizeof why) == 0 && vote(&r.dave, 1, pa, 1, a0, why, sizeof why) == 0);
    CHECK(vote(&r.alice, 1, pa, 2, twice, why, sizeof why) == OCW_ERR_INVALID_POLL);
    CHECK(poll_seen(&watch, pa, &pm) && pm.voters == 2 && pm.options[0].count == 2 && pm.options[1].count == 1);
    ui_wire_close(&watch.w);
    ocw_poll_voter pv[16];
    CHECK(voters_of(&r.alice, 1, pa, pv, 16) < 0);                                /* anonymous: never told */
    /* Not anonymous: who chose what. */
    CHECK(vote(&r.dave, 1, p1, 1, a1, why, sizeof why) == 0 && vote(&r.alice, 1, p1, 1, a0, why, sizeof why) == 0);
    int nv = voters_of(&r.bob, 1, p1, pv, 16);
    CHECK(nv == 2);
    /* Past its deadline: closed. */
    CHECK(ui_daemon_clock(r.f.d, 61000) == 0);
    CHECK(vote(&r.alice, 1, pa, 1, a0, why, sizeof why) == OCW_ERR_POLL_CLOSED);
    CHECK(!strcmp(ocw_error_text(OCW_ERR_POLL_CLOSED), "the poll has closed"));
    /* Votes share the reaction limit (30 in ten seconds), then "vote rate exceeded". */
    CHECK(flow_advance(&r.f, 11000, 1000) == 0);
    int refused = 0;
    for (int i = 0; i < 31; i++) {
        int rc = vote(&r.dave, 1, p1, 1, (i & 1) ? a0 : a1, why, sizeof why);
        if (i < 30) CHECK(rc == 0);
        else refused = rc > 0 && !strcmp(why, "vote rate exceeded");
    }
    CHECK(refused);
    /* 4,096 voters listed at most (rows as the daemon keeps them). */
    uint64_t pb = poll_post(&r.carol, r.f.d, 1, 0, "very popular?", 0, 0, 2, two, &err);
    CHECK(pb != 0);
    char sql[500];
    snprintf(sql, sizeof sql,
             "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<4200) "
             "INSERT INTO poll_votes(message_id, user_id, idx, voted_at_ms) SELECT %llu, 100000+i, 0, %llu FROM n",
             (unsigned long long)pb, (unsigned long long)UI_T0);
    CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    static ocw_poll_voter many[5000];
    CHECK(voters_of(&r.bob, 1, pb, many, 5000) == 4096);
    room_close(&r);
}

/* poll_edits:
 * - A poll's author can edit its options, settings and closing time. (All clients)
 * - When a poll's author edits it, everyone sees the new poll and keeps their own choices. (All clients)
 * - The author can edit a poll until someone votes; after that, only its closing time. (All clients)
 * - Close poll now sets the deadline to now. (All clients)
 */
static void test_poll_edits(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static const char *two[] = { "tea", "coffee" };
    static const char *threeo[] = { "tea", "coffee", "water" };
    int err = 0;
    char why[96];
    ocw_poll_msg pm;
    uint64_t p = poll_post(&r.carol, r.f.d, 1, 0, "drinks?", 0, 0, 2, two, &err);
    CHECK(p != 0);
    /* Before any vote: another option, multiple choice; everyone told. Not by bob. */
    CHECK(poll_edit(&r.bob, 1, p, 0, 0, 3, threeo, why, sizeof why) == OCW_ERR_FORBIDDEN);
    poll_seen(&r.dave, p, &pm);
    CHECK(poll_edit(&r.carol, 1, p, OCW_POLL_MULTI, 0, 3, threeo, why, sizeof why) == 0);
    CHECK(poll_seen(&r.dave, p, &pm) && pm.n_options == 3 && (pm.flags & OCW_POLL_MULTI));
    /* Once voted: the options and settings stay; the deadline may move; voters keep their choices. */
    uint8_t w2[1] = { 2 };
    CHECK(vote(&r.dave, 1, p, 1, w2, why, sizeof why) == 0);
    CHECK(poll_edit(&r.carol, 1, p, OCW_POLL_MULTI, 0, 2, two, why, sizeof why) == OCW_ERR_POLL_HAS_VOTES);
    CHECK(!strcmp(ocw_error_text(OCW_ERR_POLL_HAS_VOTES), "people have voted, so the options and settings can no longer change"));
    CHECK(poll_edit(&r.carol, 1, p, OCW_POLL_MULTI, UI_T0 + 3600000, 3, threeo, why, sizeof why) == 0);
    CHECK(poll_seen(&r.dave, p, &pm) && pm.close_at_ms == UI_T0 + 3600000);
    CHECK(qs(r.f.d, "SELECT COUNT(*) FROM poll_votes WHERE message_id=%llu AND user_id=%llu", p, r.dave.id) == 1);
    /* Closed now: the deadline is now, and no more votes. */
    CHECK(poll_edit(&r.carol, 1, p, OCW_POLL_MULTI, UI_T0, 3, threeo, why, sizeof why) == 0);
    CHECK(vote(&r.bob, 1, p, 1, w2, why, sizeof why) == OCW_ERR_POLL_CLOSED);
    room_close(&r);
}

/* todos:
 * - "/todo <title>" makes a list: each following line a task, "- " or "* " ignored, text after ": " the description. (All clients)
 * - A message in list form becomes a to-do list with a title and tasks; duplicate or malformed tasks are refused. (All clients)
 * - Lists are refused without a title, over the limits, or with a task named twice. (All clients)
 * - A to-do list shows each task's name, description, whether it is done, and who did it when. (All clients)
 * - A person can add a task to a to-do list. (All clients)
 * - A task needs a unique name within length limits; a full list refuses more. (All clients)
 * - Tasks have names up to 250 bytes and descriptions up to 1000; a list holds 200, and tasks are only appended. (All clients)
 * - A person can mark a task done or not done. (All clients)
 * - Marking a task sets its state and records who and when; simultaneous marks agree. (All clients)
 * - Each task shows whether it is done, by whom and when, up to a task limit. (All clients)
 * - Each task shows who completed it and when. (All clients)
 * - A person can rename a to-do list. (All clients)
 * - Anyone who can read a list can add tasks and mark them done; only its author renames it; archived channels are read-only. (All clients)
 * - A change to a to-do list updates it for everyone in the conversation. (All clients)
 * - Every list change reaches the conversation. (All clients)
 * - Errors include "the list already has 200 tasks", a duplicate task, an invalid list, and lists that cannot be edited. (All clients)
 */
static void test_todos(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char why[96];
    /* Made from /todo: bullets dropped, ": " a description. */
    CHECK(chan_post(&r.carol, 1, "/todo Launch\n- write the notes: the short version\n* check the build\nship it") == 0);
    uint64_t t = newest_in(r.f.d, 1);
    CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_lists WHERE message_id=%llu AND title='Launch' AND %llu>0", t, 1) == 1);
    CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu AND %llu>0", t, 1) == 3);
    CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu AND name='write the notes' AND description='the short version' AND %llu>0", t, 1) == 1);
    /* Refused: no title, a task twice, a task over 250 bytes. */
    CHECK(chan_post(&r.carol, 1, "/todo\n- a task") == OCW_ERR_TODO_INVALID);
    CHECK(chan_post(&r.carol, 1, "/todo Twice\n- same\n- same") == OCW_ERR_TODO_DUPLICATE);
    {
        static char longt[400];
        snprintf(longt, sizeof longt, "/todo Long\n- ");
        size_t o = strlen(longt);
        memset(longt + o, 't', 251); longt[o + 251] = 0;
        CHECK(chan_post(&r.carol, 1, longt) == OCW_ERR_TODO_INVALID);
    }
    /* Not a list in an encrypted DM: its body is not the daemon's to read (the direct suite covers sealing). */
    /* Added by anyone who can read it, at the end; everyone told. */
    uint8_t buf[2048]; ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_todo_add ta = { 1, t, ocw_slice_str("tell the press"), ocw_slice_str("") };
    CHECK(ocw_encode_todo_add(&w, r.bob.w.version, &ta) == OCW_OK && answer(&r.bob, buf, w.len, why, sizeof why) == 0);
    CHECK(qs(r.f.d, "SELECT idx FROM todo_tasks WHERE message_id=%llu AND name='tell the press' AND %llu>0", t, 1) == 3);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_add(&w, r.bob.w.version, &ta) == OCW_OK && answer(&r.bob, buf, w.len, why, sizeof why) == OCW_ERR_TODO_DUPLICATE &&
          !strcmp(why, "to-do change refused"));
    {
        static char d1001[1002]; memset(d1001, 'd', 1001); d1001[1001] = 0;
        ocw_todo_add tb = { 1, t, ocw_slice_str("too much said"), ocw_slice_str(d1001) };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_todo_add(&w, r.bob.w.version, &tb) == OCW_OK && answer(&r.bob, buf, w.len, why, sizeof why) == OCW_ERR_TODO_INVALID);
    }
    /* Marked done by dave: who and when; marked again by two at once, the same state. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_todo_mark tm = { 1, t, 1, 1 };
    CHECK(ocw_encode_todo_mark(&w, r.dave.w.version, &tm) == OCW_OK && answer(&r.dave, buf, w.len, why, sizeof why) == 0);
    CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu AND idx=1 AND done=1 AND done_by=%llu AND done_at_ms>0", t, r.dave.id) == 1);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_mark(&w, r.bob.w.version, &tm) == OCW_OK && answer(&r.bob, buf, w.len, why, sizeof why) == 0);
    CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu AND idx=1 AND done=1 AND %llu>0", t, 1) == 1);
    /* Renamed by its author only. */
    ocw_todo_rename rn = { 1, t, ocw_slice_str("Launch day") };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_rename(&w, r.bob.w.version, &rn) == OCW_OK && answer(&r.bob, buf, w.len, why, sizeof why) == OCW_ERR_FORBIDDEN);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_rename(&w, r.carol.w.version, &rn) == OCW_OK && answer(&r.carol, buf, w.len, why, sizeof why) == 0);
    CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_lists WHERE message_id=%llu AND title='Launch day' AND %llu>0", t, 1) == 1);
    /* Each change reaches the conversation: alice counts the TODO frames. */
    {
        static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf rb;
        frames_of(&r.alice, OCW_MSG_TODO, NULL);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_todo_mark um = { 1, t, 1, 0 };
        CHECK(ocw_encode_todo_mark(&w, r.dave.w.version, &um) == OCW_OK && answer(&r.dave, buf, w.len, why, sizeof why) == 0);
        (void)fr; (void)h; (void)rb;
        CHECK(frames_of(&r.alice, OCW_MSG_TODO, NULL) >= 1);
    }
    /* Not edited as a message. */
    {
        uint8_t eb[256]; ocw_wbuf ew; ocw_wbuf_init(&ew, eb, sizeof eb);
        ocw_edit ed = { 1, t, ocw_slice_str("/todo Changed\n- other") };
        CHECK(ocw_encode_edit(&ew, r.carol.w.version, &ed) == OCW_OK && answer(&r.carol, eb, ew.len, why, sizeof why) == OCW_ERR_TODO_NO_EDIT);
    }
    /* 200 tasks and no more. */
    {
        char sql[500];
        snprintf(sql, sizeof sql,
                 "WITH RECURSIVE n(i) AS (SELECT 4 UNION ALL SELECT i+1 FROM n WHERE i<199) "
                 "INSERT INTO todo_tasks(message_id, idx, name, description, done) SELECT %llu, i, 'task '||i, '', 0 FROM n",
                 (unsigned long long)t);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
        ocw_todo_add tc = { 1, t, ocw_slice_str("one too many"), ocw_slice_str("") };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_todo_add(&w, r.bob.w.version, &tc) == OCW_OK && answer(&r.bob, buf, w.len, why, sizeof why) == OCW_ERR_TODO_FULL);
        CHECK(!strcmp(ocw_error_text(OCW_ERR_TODO_FULL), "the list already has 200 tasks"));
    }
    /* An archived channel's list is read-only. */
    ocw_channel_info old;
    CHECK(ch_create(&r.carol, "dusty", 1, &old) == 0 && chan_post(&r.carol, old.channel_id, "/todo Old\n- a") == 0);
    uint64_t ot = newest_in(r.f.d, old.channel_id);
    CHECK(ch_update(&r.carol, old.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0);
    ocw_todo_mark om = { old.channel_id, ot, 0, 1 };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_todo_mark(&w, r.carol.w.version, &om) == OCW_OK && answer(&r.carol, buf, w.len, why, sizeof why) == OCW_ERR_CHANNEL_ARCHIVED);
    /* With a poll it is a poll, not a list. */
    {
        static const char *two[] = { "yes", "no" };
        int err = 0;
        uint64_t pq = poll_post(&r.carol, r.f.d, 1, 0, "/todo Not a list\n- a", 0, 0, 2, two, &err);
        CHECK(pq && qs(r.f.d, "SELECT COUNT(*) FROM todo_lists WHERE message_id=%llu AND %llu>0", pq, 1) == 0);
    }
    room_close(&r);
}

/* ==== The app ======================================================================== */

static const char *nm_of(ui_client *c, const char *id, char *out, size_t cap) {
    if (!ui_tree_has(c, id, out, cap)) out[0] = 0;
    return out;
}

/* poll_card_app:
 * - Polls show tallies, voter count and your picks, including after reload. (All clients)
 * - A poll card shows each option's marker, count, percentage and bar, filled for your vote. (Desktop)
 * - A poll's footer reads "N votes · Multiple choice · Anonymous · Closes <when>" or "· Closed". (Desktop)
 * - Clicking an option votes, or withdraws the vote. (Desktop)
 * - Voting: a single-choice vote moves or is taken back; multiple choice toggles; closed polls take no votes. (All clients)
 * - "See who voted" appears on non-anonymous polls with votes; "Edit" on your own. (Desktop)
 * - "See who voted" shows the voters; the edit button reopens the poll composer. (Desktop)
 * - Poll voters open in the side pane. (Desktop)
 * - Poll voters list each option "label · N" with who chose it, or "Nobody yet"; a gone poll says "This poll is no longer here." (Desktop)
 * - "Close poll now" closes a poll at once. (Desktop)
 */
static void test_poll_card_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static const char *three[] = { "red", "green", "blue" };
    int err = 0;
    uint64_t one = poll_post(&r.carol, r.f.d, 1, 0, "one colour?", 0, 0, 3, three, &err);
    uint64_t many = poll_post(&r.bob, r.f.d, 1, 0, "any colours?", OCW_POLL_MULTI | OCW_POLL_ANONYMOUS, UI_T0 + 3600000, 3, three, &err);
    CHECK(one && many);
    uint8_t g[1] = { 1 };
    CHECK(vote(&r.dave, 1, one, 1, g, NULL, 0) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[200];
        CHECK(open_conv(c, 1) == 0 && lands_soon(c, many, 40));
        /* Single choice: a vote, moved, taken back. */
        snprintf(id, sizeof id, "poll.%llu.0", (unsigned long long)one);
        CHECK_SCREEN(c, !strcmp(nm_of(c, id, nm, sizeof nm), "red, 0 votes"));
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, !strcmp(nm_of(c, id, nm, sizeof nm), "red, 1 vote, your choice"));
        CHECK(ui_check(c, "structured", "poll_voted", &UI_DEFAULT) == 0);       /* markers, counts, percentages, bars; footer */
        snprintf(id, sizeof id, "poll.%llu.2", (unsigned long long)one);
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        CHECK(qs(r.f.d, "SELECT idx FROM poll_votes WHERE message_id=%llu AND user_id=%llu", one, r.carol.id) == 2);
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        CHECK(qs(r.f.d, "SELECT COUNT(*) FROM poll_votes WHERE message_id=%llu AND user_id=%llu", one, r.carol.id) == 0);
        /* Multiple choice toggles each. */
        snprintf(id, sizeof id, "poll.%llu.0", (unsigned long long)many);
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        snprintf(id, sizeof id, "poll.%llu.1", (unsigned long long)many);
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        CHECK(qs(r.f.d, "SELECT COUNT(*) FROM poll_votes WHERE message_id=%llu AND user_id=%llu", many, r.carol.id) == 2);
        /* After a restart of the app: her picks still marked. */
        CHECK(ui_client_restart(c, &UI_DEFAULT, UI_T0 + 1000) == 0 && ui_sync(c) == 0 && open_conv(c, 1) == 0 && lands_soon(c, many, 40));
        CHECK_SCREEN(c, strstr(nm_of(c, id, nm, sizeof nm), ", your choice") != NULL);
        /* See who voted: on hers (not anonymous) with a vote; none on bob's anonymous one; Edit only on hers. */
        snprintf(id, sizeof id, "poll.%llu.voters", (unsigned long long)one);
        CHECK(ui_tree_has(c, id, NULL, 0));
        snprintf(id, sizeof id, "poll.%llu.voters", (unsigned long long)many);
        CHECK(!ui_tree_has(c, id, NULL, 0));
        snprintf(id, sizeof id, "poll.%llu.edit", (unsigned long long)many);
        CHECK(!ui_tree_has(c, id, NULL, 0));
        snprintf(id, sizeof id, "poll.%llu.voters", (unsigned long long)one);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "green \xC2\xB7 1") && ui_shows(c, "dave") && ui_shows(c, "Nobody yet"));
        CHECK(ui_check(c, "structured", "poll_voters", &UI_DEFAULT) == 0);       /* in the side pane */
        /* Gone while open: said so. */
        {
            uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_delete dl = { 1, one };
            CHECK(ocw_encode_delete(&w, r.carol.w.version, &dl) == OCW_OK && answer(&r.carol, buf, w.len, NULL, 0) == 0);
        }
        CHECK_SCREEN(c, shows_soon(c, "This poll is no longer here.", 40));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Hers, a new one: Edit reopens the composer; Close poll now closes it. */
        uint64_t mine = poll_post(&r.carol, r.f.d, 1, 0, "closing soon?", 0, 0, 3, three, &err);
        snprintf(id, sizeof id, "poll.%llu.edit", (unsigned long long)mine);
        CHECK(lands_soon(c, mine, 40) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "pollc.question", NULL, 0) && ui_tree_has(c, "modal.button.close poll now", NULL, 0));
        CHECK(ui_click_id(c, "modal.button.close poll now") == 0 && synced_soon(c, 20));
        CHECK(qs(r.f.d, "SELECT close_at_ms>0 AND close_at_ms<=%llu FROM polls WHERE message_id=%llu", UI_T0 + 86400000ull, mine) == 1);
        CHECK(lands_soon(c, mine, 40) && ui_check(c, "structured", "poll_closed", &UI_DEFAULT) == 0);   /* "· Closed" */
        snprintf(id, sizeof id, "poll.%llu.0", (unsigned long long)mine);
        CHECK(!ui_tree_has(c, id, NULL, 0));                                      /* closed: its options are no buttons */
        CHECK(qs(r.f.d, "SELECT COUNT(*) FROM poll_votes WHERE message_id=%llu AND user_id=%llu", mine, r.carol.id) == 0);
    }
    room_close(&r);
}

/* todo_card_app:
 * - A to-do message shows as its card, not its /todo text. (Desktop)
 * - A to-do card shows its title, Rename for its author, task checkboxes and descriptions, "done by <name>", "Add a task" and "N of M done". (Desktop)
 * - Clicking a task's box marks it done or not done. (Desktop)
 * - "Add a task" asks for a unique task name and an optional description. (Desktop)
 * - Rename opens "Rename list" with the current title. (Desktop)
 * - New to-do list takes a title and tasks one per line, "- " bullets and "name: description"; at most 200, no duplicates. (Desktop)
 */
static void test_todo_card_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[64], nm[200];
        CHECK(open_conv(c, 1) == 0);
        /* New to-do list, from the New menu: a title, tasks one per line. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.97") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New to-do list"));
        CHECK(ui_text(c, "Party") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "- balloons: red ones") == 0 && ui_key(c, "Return", 0, 0) == 0 &&
              ui_text(c, "cake") == 0 && ui_click_id(c, "modal.button.ok") == 0 && synced_soon(c, 20));
        uint64_t t = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(message_id) FROM todo_lists");
        CHECK(t && qs(r.f.d, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu AND name='balloons' AND description='red ones' AND %llu>0", t, 1) == 1);
        /* The card, not the text. */
        CHECK(lands_soon(c, t, 40));
        snprintf(id, sizeof id, "todo.%llu.task.0", (unsigned long long)t);
        CHECK_SCREEN(c, !strcmp(nm_of(c, id, nm, sizeof nm), "balloons, not done") && ui_shows(c, "0 of 2 done"));
        CHECK(ui_check(c, "structured", "todo_card", &UI_DEFAULT) == 0);
        /* Its box: done, by her. */
        CHECK(ui_click_id(c, id) == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "1 of 2 done", 20) && !strcmp(nm_of(c, id, nm, sizeof nm), "balloons, done by carol"));
        /* Add a task: a name and a description; a name already there refused. */
        snprintf(id, sizeof id, "todo.%llu.add", (unsigned long long)t);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && ui_text(c, "candles") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "twelve") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && synced_soon(c, 20));
        CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_tasks WHERE message_id=%llu AND name='candles' AND description='twelve' AND %llu>0", t, 1) == 1);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && ui_text(c, "cake") == 0 && ui_click_id(c, "modal.button.ok") == 0 && synced_soon(c, 20));
        CHECK_SCREEN(c, shows_soon(c, "the list already has a task with that name", 20));
        /* Rename: "Rename list", with the title in it. */
        snprintf(id, sizeof id, "todo.%llu.rename", (unsigned long long)t);
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Rename list") && ui_shows(c, "Title") && ui_shows(c, "Party"));
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_text(c, "Big party") == 0 && ui_click_id(c, "modal.button.ok") == 0 && synced_soon(c, 20));
        CHECK(qs(r.f.d, "SELECT COUNT(*) FROM todo_lists WHERE message_id=%llu AND title='Big party' AND %llu>0", t, 1) == 1);
    }
    if (c) CHECK(ui_check_end(c, "structured", "todo_card_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* The newest snippet in #general, once `c` shows it: its attachment, with its
 * control's name in `id`. */
static uint64_t snippet_shown(room *r, ui_client *c, uint64_t after, char *id, size_t cap) {
    uint64_t aid = 0;
    for (int k = 0; k < 60; k++) {
        aid = (uint64_t)ui_db_int(r->f.d, "SELECT COALESCE(MAX(a.id),0) FROM attachments a JOIN attachment_media m ON m.attachment_id=a.id "
                                          "WHERE m.kind=2 AND a.message_id IS NOT NULL");
        snprintf(id, cap, "snippet.%llu", (unsigned long long)aid);
        if (aid > after && ui_tree_has(c, id, NULL, 0)) return aid;
        ui_sync(c); ui_clock_advance(c, 100); ui_sync(c);
    }
    return 0;
}

/* Carol's paste of `text`, made a snippet titled `title`. */
static int snippet_make(ui_client *c, const char *text, const char *title) {
    return ui_click_id(c, "composer") == 0 && ui_platform_set(c, "clipboard_text", text) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0 &&
           (ui_tree_has(c, "modal.button.ok", NULL, 0) || !ui_shows(c, "Make it a snippet?") || ui_click_id(c, "modal.button.make a snippet") == 0) &&
           (ui_shows(c, "Create snippet") || (ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.96") == 0)) && ui_sync(c) == 0 &&
           ui_key(c, "a", 1, 0) == 0 && ui_text(c, title) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* snippet_edit_app:
 * - Its uploader can edit a snippet, from its card or the viewer, while they could edit a message; everyone then sees the new text and "(edited)", and no one else is offered Edit. (Desktop)
 * - A snippet of up to 2,000 characters is edited in a dialog, its title, language and text; a longer one's text is replaced by the clipboard's, whose size is shown, and an empty clipboard is refused: "The clipboard has no text: copy the new text first." (Desktop)
 */
static void test_snippet_edit_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_EDIT_WINDOW=3600", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol"), *b = app_as(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        char sid[48], eid[64], nm[300], clip[300];
        CHECK(open_conv(c, 1) == 0 && open_conv(b, 1) == 0);
        CHECK(snippet_make(c, "def greet(name):\n    return 'helo ' + name", "Greeter") == 0);
        uint64_t a1 = snippet_shown(&r, c, 0, sid, sizeof sid);
        CHECK(a1 != 0);
        snprintf(eid, sizeof eid, "%s.edit", sid);
        /* Hers has Edit, on the card and in the viewer; bob's has neither. */
        for (int k = 0; k < 40 && !ui_tree_has(b, sid, NULL, 0); k++) { ui_sync(b); ui_clock_advance(b, 100); }
        CHECK_SCREEN(c, ui_tree_has(c, eid, nm, sizeof nm) && !strcmp(nm, "Edit the snippet"));
        CHECK_SCREEN(b, ui_tree_has(b, sid, NULL, 0) && !ui_tree_has(b, eid, NULL, 0));
        CHECK(ui_click_id(b, sid) == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, ui_tree_has(b, "modal.button.copy", NULL, 0) && !ui_tree_has(b, "modal.button.edit", NULL, 0));
        CHECK(ui_key(b, "Escape", 0, 0) == 0 && ui_sync(b) == 0);
        /* From the card: its title, language and text, filled in; saved. */
        CHECK(flow_advance(&r.f, 1000, 500) == 0 && ui_click_id(c, eid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Edit snippet") && ui_shows(c, "Greeter") && ui_shows(c, "return 'helo ' + name"));
        CHECK(ui_check(c, "structured", "snippet_edit", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "form.1.2") == 0 && ui_click_id(c, "form.2") == 0 && ui_key(c, "a", 1, 0) == 0 &&
              ui_text(c, "return 'hello ' + name") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        uint64_t a2 = snippet_shown(&r, c, a1, sid, sizeof sid);
        CHECK(a2 > a1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media m JOIN attachments a ON a.id=m.attachment_id WHERE a.message_id IS NOT NULL AND "
                               "m.title='Greeter' AND m.language='python' AND m.edited_at_ms>0") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=1 AND kind=0") == 1);       /* the same message */
        CHECK_SCREEN(c, shows_soon(c, "(edited)", 20));
        /* bob sees it too: the new text, marked edited. */
        for (int k = 0; k < 40 && !ui_tree_has(b, sid, NULL, 0); k++) { ui_sync(b); ui_clock_advance(b, 100); }
        CHECK(ui_click_id(b, sid) == 0 && ui_sync(b) == 0);
        for (int k = 0; k < 40 && ui_shows(b, "Loading"); k++) { ui_sync(b); ui_clock_advance(b, 100); }
        CHECK(ui_click_id(b, "modal.button.copy") == 0 && ui_sync(b) == 0 && !strcmp(copied(b, clip, sizeof clip), "return 'hello ' + name"));
        CHECK_SCREEN(b, ui_shows(b, "Python (edited)"));
        CHECK(ui_check(b, "structured", "snippet_edited_seen", &UI_DEFAULT) == 0 && ui_key(b, "Escape", 0, 0) == 0);
        /* A long one, from the viewer: not typed into, replaced by the clipboard. */
        static char longt[4000];
        size_t lo = 0;
        for (int k = 0; k < 300; k++) lo += (size_t)snprintf(longt + lo, sizeof longt - lo, "line %d\n", k);
        CHECK(flow_advance(&r.f, 5000, 1000) == 0 && snippet_make(c, longt, "Long one") == 0);
        uint64_t a3 = snippet_shown(&r, c, a2, sid, sizeof sid);
        CHECK(a3 > a2);
        CHECK(ui_platform_set(c, "clipboard_text", "") == 0 && ui_click_id(c, sid) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_shows(c, "Loading"); k++) { ui_sync(c); ui_clock_advance(c, 100); }
        CHECK(ui_click_id(c, "modal.button.edit") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Edit snippet") && ui_shows(c, "Long one") && ui_shows(c, "The clipboard has no text"));
        CHECK(ui_click_id(c, "form.2") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "The clipboard has no text: copy the new text first.", 20));
        snprintf(eid, sizeof eid, "%s.edit", sid);
        CHECK(ui_platform_set(c, "clipboard_text", "SELECT 1;") == 0 && ui_click_id(c, eid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Replace the text with the clipboard's") && ui_shows(c, "The clipboard has 9 B of text."));
        CHECK(ui_check(c, "structured", "snippet_edit_long", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        uint64_t a4 = snippet_shown(&r, c, a3, sid, sizeof sid);
        CHECK(a4 > a3);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT a.size FROM attachments a JOIN attachment_media m ON m.attachment_id=a.id WHERE a.id=%llu AND m.title='Long one'", (unsigned long long)a4);
        CHECK(ui_db_int(r.f.d, sql) == 9);
        /* The hour for edits runs out while the dialog is up: refused, and the snippet as it was. */
        snprintf(eid, sizeof eid, "%s.edit", sid);
        CHECK(flow_advance(&r.f, 5000, 1000) == 0 && ui_click_id(c, eid) == 0 && ui_sync(c) == 0 && ui_shows(c, "Edit snippet"));
        CHECK(flow_advance(&r.f, 3700000, 0) == 0 && ui_click_id(c, "form.2") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_text(c, "too late") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0);
        for (int k = 0; k < 20; k++) { ui_sync(c); ui_clock_advance(c, 100); }
        CHECK(ui_db_int(r.f.d, sql) == 9);
        CHECK_SCREEN(c, !ui_tree_has(c, eid, NULL, 0));                        /* and Edit is no longer offered */
    }
    if (c) CHECK(ui_check_end(c, "structured", "snippet_edit_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* snippets_app:
 * - New snippet turns the message box's text into a snippet: "Open a conversation first." or "Write or paste the snippet's text in the message box first." (Desktop)
 * - A person can post text as a snippet with a title, default "Snippet", up to 120, and a language, up to 1 MiB; it says "snippet posted" (the desktop: "Posting the snippet…"). (All clients)
 * - Create snippet takes a title and a language: Plain text, C, Python, JavaScript, Shell, JSON, YAML, SQL or Go; it says "A snippet can be at most 1 MB." (Desktop)
 * - A snippet carries a title, a language and its text, up to a size limit. (All clients)
 * - A snippet is your own text upload with a title and language. (All clients)
 * - A long paste, over 40 lines or 4096 bytes, is offered as a snippet. (All clients)
 * - A long paste offers to become a snippet: "Make it a snippet?"; declining pastes normally. (Desktop)
 * - A snippet card shows its first lines, fetched only when on screen. (Desktop)
 * - A snippet card shows title · language and 5 coloured lines, or "loading…" or "preview unavailable"; clicking opens it. (Desktop)
 * - Snippets are syntax-coloured, tabs as four spaces. (Desktop)
 * - Clicking a snippet card opens the whole snippet in a viewer. (Desktop)
 * - The snippet viewer shows title, language, line numbers and highlighting, or "This snippet could not be loaded." (Desktop)
 * - The snippet viewer has Copy, Download and Close. (Desktop)
 * - Copy a snippet ("Snippet copied." or "The snippet has not loaded yet."), copy source ("Source copied."), or save as a file. (Desktop)
 * - Snippets and message source use Consolas. (Desktop)
 */
static void test_snippets_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        /* Nothing in the box: said so. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.96") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Write or paste the snippet's text in the message box first.", 20));
        /* A Python snippet: the dialog's languages and size note; posted, its card. */
        CHECK(flow_advance(&r.f, 10000, 1000) == 0 && ui_click_id(c, "composer") == 0 &&
              ui_platform_set(c, "clipboard_text", "def greet(name):\n\treturn 'hi ' + name\n# a comment") == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.96") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Create snippet") && ui_shows(c, "Language: Python") && ui_shows(c, "Language: SQL"));
        CHECK(ui_key(c, "a", 1, 0) == 0 && ui_text(c, "Greeter") == 0 && ui_click_id(c, "form.1.2") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Posting the snippet\xE2\x80\xA6"));
        for (int k = 0; k < 40 && !ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media WHERE kind=2"); k++) { ui_sync(c); ui_clock_advance(c, 100); ui_sync(c); }
        uint64_t mid = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM messages WHERE channel_id=1");
        uint64_t aid = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM attachments");
        CHECK(mid && aid && lands_soon(c, mid, 40) && flow_advance(&r.f, 2000, 500) == 0);
        char sid[48];
        snprintf(sid, sizeof sid, "snippet.%llu", (unsigned long long)aid);
        CHECK_SCREEN(c, ui_tree_has(c, sid, NULL, 0) && ui_shows(c, "Greeter"));
        CHECK(ui_check(c, "structured", "snippet_card", &UI_DEFAULT) == 0);      /* title · Python, coloured, a tab as four spaces */
        /* Opened: the viewer, with Copy, Download and Close; Copy copies it. */
        CHECK(ui_click_id(c, sid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "modal.button.copy", NULL, 0) && ui_tree_has(c, "modal.button.download", NULL, 0) && ui_tree_has(c, "modal.button.close", NULL, 0));
        CHECK(ui_check(c, "structured", "snippet_viewer", &UI_DEFAULT) == 0);    /* title, language, line numbers */
        CHECK(ui_click_id(c, "modal.button.copy") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Snippet copied.", 20) && strstr(copied(c, nm, sizeof nm), "def greet(name):"));
        /* Download: saved as a file where she chose. */
        {
            char path[600];
            snprintf(path, sizeof path, "%s/oc-snippet-%d.py", getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
            unlink(path);
            CHECK(ui_platform_set(c, "pick_save", path) == 0 && ui_click_id(c, "modal.button.download") == 0 && ui_sync(c) == 0);
            FILE *f = NULL;
            for (int k = 0; k < 40 && !(f = fopen(path, "rb")); k++) { ui_sync(c); ui_clock_advance(c, 50); ui_sync(c); }
            char got[200] = "";
            if (f) { size_t n = fread(got, 1, sizeof got - 1, f); got[n] = 0; fclose(f); }
            CHECK(strstr(got, "def greet(name):") != NULL);
            unlink(path);
        }
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* Its message's source, copied: "Source copied." */
        CHECK(msg_menu(c, mid) == 0 && ui_click_id(c, "menu.123") == 0 && ui_sync(c) == 0 && ui_click_id(c, "modal.button.copy") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Source copied.", 20));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* A long paste: offered as a snippet; declined, pasted as it is. */
        {
            static char longp[3000];
            size_t lo = 0;
            for (int k = 0; k < 45; k++) lo += (size_t)snprintf(longp + lo, sizeof longp - lo, "row %d\n", k);
            CHECK(ui_click_id(c, "composer") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 &&
                  ui_platform_set(c, "clipboard_text", longp) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Make it a snippet?"));
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0 && ui_composer_has(c, "row 44"));
        }
    }
    if (c) CHECK(ui_check_end(c, "structured", "snippets_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* poll_composer_app:
 * - One card creates or edits a poll: question, options added one at a time, multiple choice, anonymous, and a deadline. (Desktop)
 * - The card opens with the question selected. (Desktop)
 * - Placeholders read "What do you want to ask?" and "Option 1" to "Option 10". (Desktop)
 * - Adding an option focuses it, up to 10; removing shifts rows up, never below two. (Desktop)
 * - Tab cycles through question, options and time; Enter moves down, adding an option at the last; Escape cancels. (Desktop)
 * - "Let people choose more than one" and "Anonymous: nobody can see who voted" are checkboxes. (Desktop)
 * - Deadline chips "No deadline" and "Closes at"; Closes at focuses the time. (Desktop)
 * - The suggested deadline is this time tomorrow, rounded up to the half hour. (Desktop)
 * - Deadline times accept "15:45", "3:45 PM", "3:45pm", "3 pm" and "1545". (Desktop)
 * - Typing a time turns the deadline on; errors clear when their field changes. (Desktop)
 * - The time shows its zone: "Local time, UTC+H". (Desktop)
 * - Deadline times show in the 12- or 24-hour format. (Desktop)
 * - The deadline calendar disables past days and keeps six weeks so it does not jump. (Desktop)
 * - The deadline reads "No deadline: open until you close it.", "Closes <when>", "Closed <when>", or an error for a bad or past time. (Desktop)
 * - Errors: "A poll needs a question.", "An option can be at most 100 characters.", "A poll needs at least two options.", "Type a time of day, such as 15:45.", "<when> has passed. Pick a time in the future." (Desktop)
 * - Too-long options are flagged at their row, not cut. (Desktop)
 * - Empty options are ignored. (Desktop)
 * - Fields turn red for their error, accent when focused, flat when locked. (Desktop)
 * - Every poll control has an accessible name. (Desktop)
 * - Buttons: Close poll now, Cancel, Post poll or Save. (Desktop)
 * - After a vote, options and settings lock: "People have voted, so only the question and the deadline can change." (Desktop)
 * - Saving only the question leaves the deadline as it was. (Desktop)
 * - Only the author edits a poll; deleted polls cannot be edited. (Desktop)
 * - A poll question goes through the broadcast check. (Desktop)
 * - Editing a poll that is gone says "That poll is no longer here." (Desktop)
 */
static void test_poll_composer_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_BROADCAST_MENTIONS=everyone", "OPENCHIME_BROADCAST_LARGE=3", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.new") == 0 && ui_tree_has(c, "menu.90", nm, sizeof nm) && ui_click_id(c, "menu.90") == 0 && ui_sync(c) == 0);
        /* The card: question first and selected, two options, each control named; Post poll and Cancel. */
        CHECK_SCREEN(c, ui_shows(c, "What do you want to ask?") && ui_shows(c, "Option 1") && ui_shows(c, "Option 2") &&
                        ui_tree_has(c, "pollc.question", NULL, 0) && ui_tree_has(c, "pollc.option.1", NULL, 0) && !ui_tree_has(c, "pollc.option.2", NULL, 0) &&
                        ui_tree_has(c, "pollc.multi", nm, sizeof nm) && strstr(nm, "Let people choose more than one") &&
                        ui_tree_has(c, "pollc.anon", nm, sizeof nm) && strstr(nm, "Anonymous: nobody can see who voted") &&
                        ui_tree_has(c, "pollc.nodeadline", NULL, 0) && ui_tree_has(c, "pollc.closesat", NULL, 0) &&
                        ui_tree_has(c, "modal.button.post poll", NULL, 0) && ui_tree_has(c, "modal.button.cancel", NULL, 0) &&
                        ui_shows(c, "No deadline: open until you close it."));
        CHECK(ui_check(c, "structured", "poll_composer", &UI_DEFAULT) == 0);
        /* Nothing asked: "A poll needs a question." */
        CHECK(ui_click_id(c, "modal.button.post poll") == 0 && ui_sync(c) == 0 && ui_shows(c, "A poll needs a question."));
        CHECK(ui_check(c, "structured", "poll_composer_error", &UI_DEFAULT) == 0);   /* the field red */
        /* Typed: the error goes; Tab to option 1, Enter down, Enter at the last adds one (up to ten). */
        CHECK(ui_click_id(c, "pollc.question") == 0 && ui_text(c, "Lunch?") == 0 && ui_sync(c) == 0 && !ui_shows(c, "A poll needs a question."));
        CHECK(ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "soup") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_text(c, "salad") == 0 &&
              ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "pollc.option.2", NULL, 0));
        for (int k = 0; k < 9; k++) ui_click_id(c, "pollc.add");
        CHECK(ui_sync(c) == 0 && ui_tree_has(c, "pollc.option.9", NULL, 0) && !ui_tree_has(c, "pollc.option.10", NULL, 0));
        /* Removed down to two, and no fewer. */
        for (int k = 9; k >= 0; k--) { char rid[32]; snprintf(rid, sizeof rid, "pollc.remove.%d", k); ui_click_id(c, rid); }
        CHECK(ui_sync(c) == 0 && ui_tree_has(c, "pollc.option.1", NULL, 0) && !ui_tree_has(c, "pollc.option.2", NULL, 0));
        /* An option over 100: flagged at its row, kept whole. */
        {
            char big[120]; memset(big, 'x', 101); big[101] = 0;
            CHECK(ui_click_id(c, "pollc.option.0") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_text(c, big) == 0 && ui_click_id(c, "modal.button.post poll") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "An option can be at most 100 characters."));
            CHECK(ui_click_id(c, "pollc.option.0") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_text(c, "soup") == 0);
        }
        /* One option and an empty one: the empty ignored, then too few. */
        CHECK(ui_click_id(c, "pollc.option.1") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_key(c, "Backspace", 0, 0) == 0 && ui_click_id(c, "modal.button.post poll") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "A poll needs at least two options."));
        CHECK(ui_click_id(c, "pollc.option.1") == 0 && ui_text(c, "salad") == 0);
        /* Closes at: the time focused, its zone said; a time typed in each form; a bad one and a past one refused. */
        CHECK(ui_click_id(c, "pollc.closesat") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Local time, UTC") && ui_shows(c, "Closes Friday, January 2 at 12:00"));   /* this time tomorrow */
        CHECK(ui_check(c, "structured", "poll_deadline", &UI_DEFAULT) == 0);       /* tomorrow at the next half hour; the calendar */
        static const char *forms[] = { "15:45", "3:45 PM", "3:45pm", "3 pm", "1545" };
        for (size_t k = 0; k < sizeof forms / sizeof forms[0]; k++) {
            CHECK(ui_click_id(c, "pollc.time") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_text(c, forms[k]) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, !ui_shows(c, "Type a time of day, such as 15:45."));
        }
        CHECK(ui_click_id(c, "pollc.time") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_text(c, "teatime") == 0 && ui_click_id(c, "modal.button.post poll") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Type a time of day, such as 15:45."));
        /* Today, an hour ago: passed, said so. */
        CHECK(ui_click_id(c, "pollc.day.20260101") == 0 && ui_click_id(c, "pollc.time") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_text(c, "11:00") == 0 &&
              ui_click_id(c, "modal.button.post poll") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "has passed. Pick a time in the future."));
        CHECK(ui_click_id(c, "pollc.day.20260102") == 0 && ui_click_id(c, "pollc.time") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_text(c, "15:00") == 0 && ui_sync(c) == 0);
        /* Posted. */
        CHECK(ui_click_id(c, "modal.button.post poll") == 0 && synced_soon(c, 20));
        uint64_t p = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(message_id) FROM polls");
        CHECK(p && qs(r.f.d, "SELECT COUNT(*) FROM poll_options WHERE message_id=%llu AND %llu>0", p, 1) == 2 &&
              qs(r.f.d, "SELECT close_at_ms>%llu FROM polls WHERE message_id=%llu", UI_T0, p) == 1);
        /* bob votes; carol's Edit: options and settings locked, said so; the question saved, the deadline as it was. */
        uint8_t z[1] = { 0 };
        CHECK(vote(&r.bob, 1, p, 1, z, NULL, 0) == 0);
        long long before = qs(r.f.d, "SELECT close_at_ms FROM polls WHERE message_id=%llu AND %llu>0", p, 1);
        char eid[48];
        snprintf(eid, sizeof eid, "poll.%llu.edit", (unsigned long long)p);
        CHECK(lands_soon(c, p, 40) && ui_click_id(c, eid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "People have voted, so only the question and the deadline can change.") && ui_tree_has(c, "modal.button.save", NULL, 0));
        CHECK(ui_check(c, "structured", "poll_locked", &UI_DEFAULT) == 0);         /* locked fields flat */
        CHECK(ui_click_id(c, "pollc.question") == 0 && ui_key(c, "End", 0, 0) == 0 && ui_text(c, " today") == 0 && ui_click_id(c, "modal.button.save") == 0 && synced_soon(c, 20));
        CHECK(said(r.f.d, 1, "Lunch? today") == 1 && qs(r.f.d, "SELECT close_at_ms FROM polls WHERE message_id=%llu AND %llu>0", p, 1) == before);
        /* Her Edit open while the poll is deleted under it: Save says it is gone. */
        CHECK(lands_soon(c, p, 40) && ui_click_id(c, eid) == 0 && ui_sync(c) == 0);
        {
            uint8_t db[64]; ocw_wbuf dw; ocw_wbuf_init(&dw, db, sizeof db);
            ocw_delete dl = { 1, p };
            CHECK(ocw_encode_delete(&dw, r.alice.w.version, &dl) == OCW_OK && answer(&r.alice, db, dw.len, NULL, 0) == 0);
        }
        {
            char mid_id[48], mn[120] = "";
            snprintf(mid_id, sizeof mid_id, "message.%llu", (unsigned long long)p);
            for (int k = 0; k < 40 && !strstr(nm_of(c, mid_id, mn, sizeof mn), "message deleted"); k++) { ui_sync(c); ui_clock_advance(c, 50); ui_sync(c); }
        }
        CHECK(ui_click_id(c, "modal.button.save") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "That poll is no longer here.", 20));
        /* A question with @channel: the broadcast check asks first; Escape cancels the card. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.90") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "@channel vote now") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "a") == 0 && ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "b") == 0 &&
              ui_click_id(c, "modal.button.post poll") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Notify 4 people?", 40));
        CHECK(ui_click_id(c, "modal.button.cancel") == 0 && ui_sync(c) == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(!ui_tree_has(c, "pollc.question", NULL, 0) && said(r.f.d, 1, "vote now") == 0);
        /* bob's poll: no Edit for carol. */
        static const char *two[] = { "x", "y" };
        int err = 0;
        uint64_t bp = poll_post(&r.bob, r.f.d, 1, 0, "bob asks", 0, 0, 2, two, &err);
        snprintf(eid, sizeof eid, "poll.%llu.edit", (unsigned long long)bp);
        CHECK(bp && lands_soon(c, bp, 40) && !ui_tree_has(c, eid, NULL, 0));
        /* In an encrypted DM, no New poll. (Its card is the direct suite's; here only the menu.) */
    }
    if (c) CHECK(ui_check_end(c, "structured", "poll_composer_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* encrypted_app:
 * - "Create a poll" is offered only where polls exist and the conversation is not encrypted. (Desktop)
 * - A message starting /todo becomes a to-do list, except in encrypted DMs or with a poll. (All clients)
 */
static void test_encrypted_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol"), *b = app_as(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        /* #general offers New poll and New to-do list. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.new") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "menu.90", NULL, 0) && ui_tree_has(c, "menu.97", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* An encrypted DM, opened. */
        CHECK(newmsg_to(c, "bob") == 0 && ui_click_id(c, "newmsg.e2e") == 0 && ui_click_id(c, "newmsg.message") == 0 &&
              ui_text(c, "sealed") == 0 && ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK(shows_soon(b, "carol asks for an end-to-end encrypted conversation", 40));
        char *t = ui_tree(b), acc[48] = "";
        const char *k = t ? strstr(t, "\"id\":\"pdm.accept.") : NULL;
        if (k) { k += 6; const char *e = strchr(k, '"'); if (e) snprintf(acc, sizeof acc, "%.*s", (int)(e - k), k); }
        free(t);
        CHECK(acc[0] && ui_click_id(b, acc) == 0 && ui_sync(b) == 0 && shows_soon_with(b, c, "sealed", 40));
        uint64_t id = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM channels WHERE e2e=1");
        /* There, no New poll, no New to-do list. */
        CHECK(id && open_conv(c, id) == 0 && ui_click_id(c, "rail.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "menu.90", NULL, 0) && !ui_tree_has(c, "menu.97", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* A /todo typed there is sent as text, and read as text: no list. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "/todo Secret plans") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(b, shows_soon_with(b, c, "/todo Secret plans", 40));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM todo_lists") == 0);
    }
    if (c) CHECK(ui_check_end(c, "structured", "encrypted_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_structured_tests(void) {
    printf("structured: polls, to-do lists, snippets, the poll composer\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(polls);
    FLOW(poll_edits);
    FLOW(todos);
    FLOW(poll_card_app);
    FLOW(todo_card_app);
    FLOW(snippet_edit_app);
    FLOW(snippets_app);
    FLOW(poll_composer_app);
    FLOW(encrypted_app);
    return failures;
}
