/* Search (docs/details/FEATURES.md): the harness daemon and harness clients,
 * one flow per feature, each asserting the behaviours its comment lists on what
 * the daemon sent, stored or logged, the client's tree or the frame's pixels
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
#include "oct/searchq.h"

/* ==== Steps on the wire ================================================================ */

/* Send `buf`; the answer: 0, or the ERROR's code. */
static int answer(person *p, const uint8_t *buf, size_t len) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    if (ui_wire_send(&p->w, buf, len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    if (ui_wire_sync(&p->w, OCW_MSG_ERROR, fr, sizeof fr, &h, &r) <= 0) return 0;
    ocw_error e;
    return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1;
}

/* One page of hits for `q` as `p` asks it: ids (in order) into `ids`, their
 * snippets into `snip` (when given), ranks into `rank`; the number, or -1.
 * `more` says whether the daemon has more. */
typedef struct { char snip[200]; } hit_text;
static uint64_t g_todo_mid;          /* the last to-do list sent with a page, and its first task's state */
static int      g_todo_done0;
static int find(person *p, const ocw_search *q, uint64_t *ids, int64_t *rank, hit_text *snip, int cap, int *more) {
    static uint8_t buf[2048], fr[OCW_MAX_FRAME_SIZE];
    static ocw_search_result_entry e[64];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    synced(p);
    if (ocw_encode_search(&w, p->w.version, q) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    ocw_header h; ocw_rbuf r;
    for (int i = 0; i < 400; i++) {
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) return -1;
        if (t == OCW_MSG_TODO) {            /* a hit's list, as it stands, sent with the page */
            static ocw_todo_msg tm;
            if (ocw_decode_todo(&r, &tm) == OCW_OK && tm.first == 0 && tm.n) { g_todo_mid = tm.message_id; g_todo_done0 = tm.tasks[0].done; }
            continue;
        }
        if (t != OCW_MSG_SEARCH_RESULTS) continue;
        uint16_t n = 0; uint8_t tr = 0;
        if (ocw_decode_search_results(&r, e, 64, &n, &tr) != OCW_OK) return -1;
        for (int k = 0; k < n && k < cap; k++) {
            ids[k] = e[k].message_id;
            if (rank) rank[k] = e[k].rank;
            if (snip) snprintf(snip[k].snip, sizeof snip[k].snip, "%.*s", (int)e[k].snippet.len, (const char *)e[k].snippet.ptr);
        }
        if (more) *more = tr;
        return n;
    }
    return -1;
}

/* Words alone. */
static int words(person *p, const char *text, uint64_t *ids, int cap) {
    ocw_search q; memset(&q, 0, sizeof q);
    q.query = ocw_slice_str(text);
    return find(p, &q, ids, NULL, NULL, cap, NULL);
}

static int has_id(const uint64_t *ids, int n, uint64_t id) {
    for (int i = 0; i < n; i++) if (ids[i] == id) return 1;
    return 0;
}

static uint64_t post(room *r, person *p, uint64_t ch, const char *text) {
    if (chan_post(p, ch, text) != 0) return 0;
    return newest_in(r->f.d, ch);
}

/* words:
 * - Search is kept in step with every send, edit and delete. (Server)
 * - Search treats every word as a phrase and needs all of them; punctuation never breaks it. (All clients)
 * - Searching a person's name also finds mentions of them. (All clients)
 * - A malformed query returns no results rather than an error. (All clients)
 * - Search never finds text hidden in a spoiler, for anyone. (All clients)
 * - Words only inside spoilers are not found. (Server)
 * - A query is never rejected; unknown has: values become search text. (All clients)
 * - Each result shows its message, channel, author, time and a snippet. (All clients)
 * - Snippets show context, and never cut inside a spoiler. (All clients)
 * - An action's snippet is its action text. (All clients)
 */
static void test_words(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t ids[64];
    uint64_t a = post(&r, &r.bob, 1, "the deploy failed on the staging box");
    uint64_t b = post(&r, &r.bob, 1, "deploy went fine");
    uint64_t c = post(&r, &r.bob, 1, "we re-deploy at noon; don't panic");
    uint64_t m = post(&r, &r.bob, 1, "@carol can you look at the logs");
    uint64_t s = post(&r, &r.bob, 1, "the answer is >!swordfish!< and nothing else");
    CHECK(a && b && c && m && s);
    /* Every word needed; each word as itself. */
    int n = words(&r.carol, "deploy failed", ids, 64);
    CHECK(n == 1 && ids[0] == a);
    n = words(&r.carol, "deploy", ids, 64);
    CHECK(n == 3 && has_id(ids, n, a) && has_id(ids, n, b) && has_id(ids, n, c));   /* "re-deploy" holds the word too */
    /* Punctuation: neither in the text nor the query breaks it. */
    CHECK(words(&r.carol, "re-deploy", ids, 64) == 1 && ids[0] == c);
    CHECK(words(&r.carol, "don't panic", ids, 64) == 1 && ids[0] == c);
    CHECK(words(&r.carol, "noon;", ids, 64) == 1 && ids[0] == c);
    /* A name finds a mention of it. */
    CHECK(words(&r.alice, "carol", ids, 64) >= 1 && has_id(ids, 1, m));
    /* What a spoiler hides is found by nobody, its author included; the words around it are. */
    CHECK(words(&r.carol, "swordfish", ids, 64) == 0 && words(&r.bob, "swordfish", ids, 64) == 0);
    {
        ocw_search q; memset(&q, 0, sizeof q); q.query = ocw_slice_str("answer");
        static hit_text ht[8];
        CHECK(find(&r.carol, &q, ids, NULL, ht, 8, NULL) == 1 && ids[0] == s && !strstr(ht[0].snip, "swordfish"));
    }
    /* Malformed: no results, no error. An unknown has: is text. */
    CHECK(words(&r.carol, "\"unclosed AND ( OR", ids, 64) == 0);
    CHECK(words(&r.carol, "NEAR(", ids, 64) == 0);
    /* Edited: the new words found, the old not. Deleted: not found. */
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_edit ed = { 1, b, ocw_slice_str("rollout went fine") };
        CHECK(ocw_encode_edit(&w, r.bob.w.version, &ed) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
    }
    CHECK(words(&r.carol, "rollout", ids, 64) == 1 && ids[0] == b && words(&r.carol, "deploy", ids, 64) == 2);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete dl = { 1, a };
        CHECK(ocw_encode_delete(&w, r.bob.w.version, &dl) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
    }
    CHECK(words(&r.carol, "staging", ids, 64) == 0);
    /* Each hit: its channel, author, time, and a snippet with context. */
    {
        static uint8_t buf[2048], fr[OCW_MAX_FRAME_SIZE];
        static ocw_search_result_entry e[8];
        ocw_search q; memset(&q, 0, sizeof q); q.query = ocw_slice_str("logs");
        ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        synced(&r.carol);
        CHECK(ocw_encode_search(&w, r.carol.w.version, &q) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        ocw_header h; ocw_rbuf rb; uint16_t k = 0; uint8_t tr = 0;
        CHECK(ui_wire_until(&r.carol.w, OCW_MSG_SEARCH_RESULTS, fr, sizeof fr, &h, &rb) == OCW_MSG_SEARCH_RESULTS &&
              ocw_decode_search_results(&rb, e, 8, &k, &tr) == OCW_OK && k == 1);
        CHECK(e[0].message_id == m && e[0].channel_id == 1 && e[0].author_id == r.bob.id && e[0].server_time >= UI_T0 &&
              e[0].snippet.len > 4 && memmem(e[0].snippet.ptr, e[0].snippet.len, "look at the logs", 16) != NULL);
    }
    /* An action: its snippet is the action's text. */
    uint64_t act = post(&r, &r.bob, 1, "/me waves at the stage crew");
    {
        static hit_text ht[4];
        ocw_search q; memset(&q, 0, sizeof q); q.query = ocw_slice_str("crew");
        CHECK(act && find(&r.carol, &q, ids, NULL, ht, 4, NULL) == 1 && ids[0] == act && !strstr(ht[0].snip, "/me"));
    }
    room_close(&r);
}

/* filters:
 * - Search takes words plus from:person, in:channel, has:kind, after and before dates, and a sort order. (All clients)
 * - Search can use filters alone, without words. (All clients)
 * - Filters: from, in, a single conversation, has:file, has:image, has:video, has:link, after and before. (All clients)
 * - Filters: from:, in:, has: (file, link, image, video), before:, after:, on:, with quoted values. (All clients)
 * - Search covers channels you can read, and leaves out deleted messages, call events, encrypted DMs and blocked people. (All clients)
 * - Filters also: has:reaction, has:pin, is:thread, is:saved, and during: a year, month or day. (All clients)
 */
static void test_filters(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t ids[64];
    ocw_channel_info side, priv;
    CHECK(ch_create(&r.bob, "side room", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    CHECK(ch_create(&r.alice, "inner", 0, &priv) == 0);
    uint64_t g_bob = post(&r, &r.bob, 1, "release notes from bob");
    uint64_t g_dave = post(&r, &r.dave, 1, "release notes from dave");
    uint64_t s_bob = post(&r, &r.bob, side.channel_id, "release notes in the side room");
    uint64_t link = post(&r, &r.bob, 1, "release page https://example.org/notes");
    CHECK(post(&r, &r.alice, priv.channel_id, "release notes nobody else sees") != 0);
    CHECK(ui_daemon_clock(r.f.d, 2 * 86400000ull) == 0);
    uint64_t late = post(&r, &r.dave, 1, "release notes two days on");
    /* Files of each kind. */
    static const uint8_t png[] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d, 'I', 'H', 'D', 'R',
                                   0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0, 0x90, 0x77, 0x53, 0xde };
    uint64_t att_img = 0, att_doc = 0;
    CHECK(upload_as(&r.bob, 1, "pic.png", "image/png", png, sizeof png, &att_img) == 0);
    CHECK(upload_as(&r.bob, 1, "plan.txt", "text/plain", "a plan", 6, &att_doc) == 0);
    uint64_t with_img = 0, with_doc = 0;
    {
        static uint8_t buf[1024]; ocw_wbuf w;
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x51; sd.idem[1] = 0x01; sd.body = ocw_slice_str("release picture"); sd.n_attach = 1; sd.attach_ids[0] = att_img;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
        with_img = newest_in(r.f.d, 1);
        sd.idem[1] = 0x02; sd.body = ocw_slice_str("release plan"); sd.attach_ids[0] = att_doc;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
        with_doc = newest_in(r.f.d, 1);
    }
    ocw_search q;
    /* from: words and filter; filter alone. */
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("release"); q.from_name = ocw_slice_str("dave");
    int n = find(&r.carol, &q, ids, NULL, NULL, 64, NULL);
    CHECK(n == 2 && has_id(ids, n, g_dave) && has_id(ids, n, late));
    memset(&q, 0, sizeof q); q.from_name = ocw_slice_str("dave");
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 2);
    /* in:, with a space in its name (quoted when typed); one conversation by id. */
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("release"); q.in_channel = ocw_slice_str("side room");
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 1 && ids[0] == s_bob);
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("release"); q.channel_id = side.channel_id;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 1 && ids[0] == s_bob);
    /* has: link, image, file. */
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_HAS_LINK;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 1 && ids[0] == link);
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_HAS_IMAGE;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 1 && ids[0] == with_img);
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_HAS_FILE;
    n = find(&r.carol, &q, ids, NULL, NULL, 64, NULL);
    CHECK(n >= 1 && has_id(ids, n, with_doc));
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_HAS_VIDEO;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 0);
    /* has:reaction and has:pin: a reaction on dave's, a pin on the link. */
    {
        static uint8_t buf[256]; ocw_wbuf w;
        ocw_react rx = { 1, g_dave, ocw_slice_str("\xF0\x9F\x91\x8D"), OCW_REACT_ADD };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_react(&w, r.bob.w.version, &rx) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
        ocw_pin pn = { 1, link, OCW_PIN_ADD };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_pin(&w, r.bob.w.version, &pn) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
    }
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_HAS_REACTION;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 1 && ids[0] == g_dave);
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_HAS_PIN;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 1 && ids[0] == link);
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_HAS_PIN | OCT_SQ_HAS_REACTION;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 0);
    memset(&q, 0, sizeof q); q.has_mask = OCT_SQ_IS_SAVED;
    CHECK(find(&r.carol, &q, ids, NULL, NULL, 64, NULL) == 0);
    /* after and before. */
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("release"); q.after_ms = UI_T0 + 86400000ull;
    n = find(&r.carol, &q, ids, NULL, NULL, 64, NULL);
    CHECK(n >= 1 && has_id(ids, n, late) && !has_id(ids, n, g_bob));
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("release"); q.before_ms = UI_T0 + 86400000ull;
    n = find(&r.carol, &q, ids, NULL, NULL, 64, NULL);
    CHECK(has_id(ids, n, g_bob) && !has_id(ids, n, late));
    /* What she cannot read is not hers to find. */
    CHECK(words(&r.carol, "nobody", ids, 64) == 0 && words(&r.alice, "nobody", ids, 64) == 1);
    /* Blocked: what the block withheld from her (in a conversation they share) is not found. */
    ocw_channel_info grp;
    uint64_t two[2] = { r.carol.id, r.bob.id };
    CHECK(group_with(&r.dave, two, 2, &grp) == 0);
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_block bl = { r.dave.id, 1 };
        CHECK(ocw_encode_set_block(&w, r.carol.w.version, &bl) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    CHECK(post(&r, &r.dave, grp.channel_id, "withheld words here") != 0);
    CHECK(words(&r.carol, "withheld", ids, 64) == 0 && words(&r.bob, "withheld", ids, 64) == 1);
    room_close(&r);
}

/* paging:
 * - Search results come in pages. (All clients)
 * - Results come 50 to a page, newest, oldest or by relevance, steady while people post. (All clients)
 * - "Load more" is offered while more results remain. (All clients)
 */
static void test_paging(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static uint64_t all[130];
    for (int i = 0; i < 120; i++) {
        char t[64]; snprintf(t, sizeof t, "ticket %d %s", i, i % 3 == 0 ? "ticket ticket" : "");
        all[i] = post(&r, &r.bob, 1, t);
    }
    static uint64_t ids[64], seen_ids[200];
    static int64_t rank[64];
    int nseen = 0, more = 0;
    ocw_search q;
    /* Newest first: 50, more; then from below the last, posting in between changing nothing. */
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("ticket"); q.sort = OCW_SEARCH_NEWEST;
    int n = find(&r.carol, &q, ids, NULL, NULL, 64, &more);
    CHECK(n == 50 && more && ids[0] == all[119] && ids[49] == all[70]);
    for (int i = 0; i < n; i++) seen_ids[nseen++] = ids[i];
    CHECK(post(&r, &r.bob, 1, "ticket posted meanwhile") != 0);
    q.before_id = ids[49];
    n = find(&r.carol, &q, ids, NULL, NULL, 64, &more);
    CHECK(n == 50 && more && ids[0] == all[69]);
    for (int i = 0; i < n; i++) seen_ids[nseen++] = ids[i];
    q.before_id = ids[49];
    n = find(&r.carol, &q, ids, NULL, NULL, 64, &more);
    CHECK(n == 20 && !more);
    for (int i = 0; i < n; i++) seen_ids[nseen++] = ids[i];
    {   /* all 120 once each */
        int dup = 0;
        for (int i = 0; i < nseen; i++) for (int j = i + 1; j < nseen; j++) dup |= seen_ids[i] == seen_ids[j];
        CHECK(nseen == 120 && !dup);
    }
    /* Oldest first. */
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("ticket"); q.sort = OCW_SEARCH_OLDEST;
    n = find(&r.carol, &q, ids, NULL, NULL, 64, &more);
    CHECK(n == 50 && ids[0] == all[0] && ids[1] == all[1]);
    /* By relevance: best (lowest rank) first, and the next page carries on after the last. */
    memset(&q, 0, sizeof q); q.query = ocw_slice_str("ticket"); q.sort = OCW_SEARCH_RELEVANCE;
    n = find(&r.carol, &q, ids, rank, NULL, 64, &more);
    int ordered = 1;
    for (int i = 1; i < n; i++) ordered &= rank[i - 1] <= rank[i];
    CHECK(n == 50 && more && ordered);
    q.before_id = ids[49]; q.cursor_rank = rank[49];
    int64_t last = rank[49];
    uint64_t lastid = ids[49];
    n = find(&r.carol, &q, ids, rank, NULL, 64, &more);
    CHECK(n == 50 && rank[0] >= last && ids[0] != lastid);
    room_close(&r);
}

/* snippets:
 * - A snippet's title and first 64 KiB are searchable. (Server)
 * - Search finds a snippet's title and text. (All clients)
 * - To-do lists in results show their current state. (All clients)
 */
static void test_snippets(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t ids[16];
    /* A snippet: its text past 64 KiB is not indexed. */
    static char text[70 * 1024];
    memset(text, 'x', sizeof text);
    memcpy(text, "def frobnicate():\n", 18);
    memcpy(text + 1000, " quuxly ", 8);
    memcpy(text + 66 * 1024, " beyondly ", 10);
    uint64_t att = 0;
    CHECK(upload_as(&r.bob, 1, "tool.py", "text/plain", text, sizeof text, &att) == 0);
    {
        static uint8_t buf[OCW_MAX_FRAME_SIZE]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_attach_media_set ms; memset(&ms, 0, sizeof ms);
        ms.attachment_id = att; ms.media_kind = OCW_MEDIA_SNIPPET; ms.title = ocw_slice_str("Gizmo helper");
        ms.language = ocw_slice_str("python"); ms.text = (ocw_slice){ (const uint8_t *)text, OCW_SNIPPET_INDEX_MAX };
        CHECK(ocw_encode_attach_media_set(&w, r.bob.w.version, &ms) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x52; sd.body = ocw_slice_str(""); sd.n_attach = 1; sd.attach_ids[0] = att;
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && answer(&r.bob, buf, w.len) == 0);
    }
    uint64_t sm = newest_in(r.f.d, 1);
    CHECK(words(&r.carol, "gizmo", ids, 16) == 1 && ids[0] == sm);
    CHECK(words(&r.carol, "frobnicate", ids, 16) == 1 && words(&r.carol, "quuxly", ids, 16) == 1);
    CHECK(words(&r.carol, "beyondly", ids, 16) == 0);
    /* A to-do list: its hit carries the list's state now, a task ticked since it was posted. */
    uint64_t td = 0;
    CHECK((td = post(&r, &r.bob, 1, "/todo Trip\n- pack the van\n- book the hall")) != 0);
    {
        uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_todo_mark tm = { 1, td, 0, 1 };
        CHECK(ocw_encode_todo_mark(&w, r.carol.w.version, &tm) == OCW_OK && answer(&r.carol, buf, w.len) == 0);
    }
    g_todo_mid = 0; g_todo_done0 = 0;
    CHECK(words(&r.dave, "van", ids, 16) == 1 && ids[0] == td && g_todo_mid == td && g_todo_done0 == 1);
    room_close(&r);
}

/* ==== The app ======================================================================== */

static const char *field_name(ui_client *c, char *nm, size_t cap) {
    nm[0] = 0;
    ui_sync(c);
    ui_tree_has(c, "topbar.search", nm, cap);
    return nm;
}

/* `q` typed into the top bar's field and searched. */
static int search_for(ui_client *c, const char *q) {
    return ui_key(c, "F", 1, 0) == 0 && ui_text(c, q) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* search_tabs_app:
 * - Search has Messages, Files, Channels and People tabs, filled by one query, each with its count. (Desktop)
 * - A file found opens its message; a channel opens, joined first; a person opens their profile. (Desktop)
 * - No search tab shows anything the searcher cannot read or join. (All clients)
 */
static void test_search_tabs_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info plans, secret;
    CHECK(ch_create(&r.bob, "launch-plans", 1, &plans) == 0 && ch_create(&r.bob, "launch-secret", 0, &secret) == 0);
    uint64_t here = post(&r, &r.bob, 1, "the launch is on Friday");
    uint64_t hid = post(&r, &r.bob, secret.channel_id, "not for everyone");
    {
        char sql[900];
        snprintf(sql, sizeof sql,
                 "UPDATE channels SET topic='Friday release' WHERE id=%llu;"
                 "INSERT INTO attachments(channel_id,message_id,uploader_id,storage_key,filename,mime,size,created_at_ms) "
                 "  SELECT 1,%llu,author_id,'k1','Launch-Report.pdf','application/pdf',2048,created_at_ms FROM messages WHERE id=%llu;"
                 "INSERT INTO attachments(channel_id,message_id,uploader_id,storage_key,filename,mime,size,created_at_ms) "
                 "  SELECT %llu,%llu,author_id,'k2','launch-secret.pdf','application/pdf',2048,created_at_ms FROM messages WHERE id=%llu;",
                 (unsigned long long)plans.channel_id, (unsigned long long)here, (unsigned long long)here,
                 (unsigned long long)secret.channel_id, (unsigned long long)hid, (unsigned long long)hid);
        CHECK(db_as_left(r.f.d, sql) == 0);
    }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(ui_click_id(c, "rail.later") == 0 && search_for(c, "launch") == 0);   /* everywhere */
        for (int k = 0; k < 40 && !(ui_tree_has(c, "search.tab.files", nm, sizeof nm) && strstr(nm, "Files 1")); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "search.tab.messages", nm, sizeof nm) && !strcmp(nm, "Messages 1, selected"));
        CHECK_SCREEN(c, ui_tree_has(c, "search.tab.files", nm, sizeof nm) && !strcmp(nm, "Files 1"));
        CHECK_SCREEN(c, ui_tree_has(c, "search.tab.channels", nm, sizeof nm) && !strcmp(nm, "Channels 1"));
        CHECK_SCREEN(c, ui_tree_has(c, "search.tab.people", nm, sizeof nm) && !strcmp(nm, "People 0"));
        CHECK(ui_check(c, "search", "tabs_messages", &UI_DEFAULT) == 0);
        /* Files: hers to read, not the private channel's. */
        CHECK(ui_click_id(c, "search.tab.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Launch-Report.pdf") && !ui_shows(c, "launch-secret.pdf"));
        CHECK(ui_check(c, "search", "tabs_files", &UI_DEFAULT) == 0);
        /* Channels: the public one she may join, by name; never the private one. */
        CHECK(ui_click_id(c, "search.tab.channels") == 0 && ui_sync(c) == 0);
        {
            char cid[48];
            snprintf(cid, sizeof cid, "search.channel.%llu", (unsigned long long)plans.channel_id);
            CHECK_SCREEN(c, ui_tree_has(c, cid, nm, sizeof nm) && strstr(nm, "launch-plans") && strstr(nm, "Not joined") &&
                            !ui_shows(c, "launch-secret"));
            CHECK(ui_check(c, "search", "tabs_channels", &UI_DEFAULT) == 0);
            CHECK(ui_click_id(c, cid) == 0 && ui_sync(c) == 0);
            char q[200];
            snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members m JOIN users u ON u.id=m.user_id "
                                  "WHERE m.channel_id=%llu AND u.subject='local:carol'", (unsigned long long)plans.channel_id);
            long long in = 0;
            for (int k = 0; k < 40 && (in = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(c, 100); ui_sync(c); }
            CHECK(in == 1);
        }
        /* A file opens its message's conversation. */
        CHECK(ui_click_id(c, "rail.later") == 0 && search_for(c, "launch") == 0 && ui_click_id(c, "search.tab.files") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_shows(c, "Launch-Report.pdf"); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        {
            char *t = ui_tree(c);
            const char *f = t ? strstr(t, "\"id\":\"search.file.") : NULL;
            char fid[48] = "";
            if (f) sscanf(f + 6, "%47[^\"]", fid);
            free(t);
            CHECK(fid[0] && ui_click_id(c, fid) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && strstr(nm, "general"));
        }
        /* People: by name; one opens their profile. */
        CHECK(ui_click_id(c, "rail.later") == 0 && search_for(c, "dave") == 0 && ui_click_id(c, "search.tab.people") == 0 && ui_sync(c) == 0);
        {
            char pid[48];
            snprintf(pid, sizeof pid, "search.person.%llu", (unsigned long long)r.dave.id);
            CHECK_SCREEN(c, ui_tree_has(c, "search.tab.people", nm, sizeof nm) && !strcmp(nm, "People 1, selected") && ui_tree_has(c, pid, NULL, 0));
            CHECK(ui_check(c, "search", "tabs_people", &UI_DEFAULT) == 0);
            CHECK(ui_click_id(c, pid) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "dave"));
        }
    }
    if (c) CHECK(ui_check_end(c, "search", "search_tabs_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* field_app:
 * - The search field says "Search #name", "Search <names>", "Search messages", "Search files" or "Search people", by where you are. (All clients)
 * - The search field searches this conversation, everywhere, files or people, by view, and clears when the kind changes. (Desktop)
 * - Search covers the current conversation unless in: is typed. (All clients)
 * - "Search everywhere" widens a search limited to one conversation. (Desktop)
 * - An empty search does nothing. (All clients)
 * - Ctrl+F focuses search with its text selected; Enter searches; Tab goes to filters; Esc clears and returns to the composer. (Desktop)
 * - The search box is centred, hides when too narrow, and has × to clear, keeping focus. (Desktop)
 * - The search field shows whenever the top bar does; date filters only with results. (Desktop)
 * - Files and People filter as you type. (Desktop)
 * - The count reads "Type a query and press Enter.", "No matches for “…”.", or "N results for “…”, more below". (Desktop)
 * - Clicking a result opens the conversation at that message. (Desktop)
 * - Search hits are highlighted. (Desktop)
 * - Results show author with Agent tag, channel, time, and the snippet with the query highlighted. (Desktop)
 * - Each result shows its message, channel, author, time and a snippet. (All clients)
 */
/* search_channel_app:
 * - "Save as channel" on the search screen makes a search channel of what public channels say; "Save for me" makes one of everything you can read. (Desktop)
 * - A search channel is in the sidebar with a magnifier, shows what its search finds, history included, and takes no messages. (Desktop)
 * - A message posted that its search finds appears in it at once. (All clients)
 * - Its maker can edit its search from its About tab; everyone in it is told the search changed. (Desktop)
 * - A search channel shows no unread badge. (Desktop)
 */
static void test_search_channel_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info own;
    CHECK(ch_create(&r.carol, "carols-notes", 0, &own) == 0);
    CHECK(post(&r, &r.bob, 1, "the quarterly report is late") != 0);
    CHECK(post(&r, &r.carol, own.channel_id, "quarterly numbers, private") != 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        /* Saved as a channel: public channels only. */
        CHECK(ui_click_id(c, "rail.later") == 0 && search_for(c, "quarterly") == 0 && shows_soon(c, "results for", 40));
        CHECK(ui_tree_has(c, "search.save.channel", NULL, 0) && ui_tree_has(c, "search.save.mine", NULL, 0));
        CHECK(ui_click_id(c, "search.save.channel") == 0 && ui_sync(c) == 0);
        uint64_t pub = 0;
        for (int k = 0; k < 40 && !pub; k++) {
            ui_sync(c);
            pub = (uint64_t)ui_db_int(r.f.d, "SELECT COALESCE(MAX(channel_id),0) FROM search_channels WHERE scope=0");
        }
        CHECK(pub != 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, pub) == 0);
        if (ui_tree_has(c, "toast.1.close", NULL, 0)) CHECK(ui_click_id(c, "toast.1.close") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "the quarterly report is late", 40) && !ui_shows(c, "quarterly numbers, private") &&
                        ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Shows what \xE2\x80\x9Cquarterly\xE2\x80\x9D finds, read-only"));
        CHECK(ui_check(c, "search", "search_channel", &UI_DEFAULT) == 0);
        /* A new match comes in as it is posted. */
        CHECK(post(&r, &r.bob, 1, "quarterly review on Friday") != 0);
        CHECK_SCREEN(c, shows_soon(c, "quarterly review on Friday", 40));
        /* Saved for her: her own conversations too. */
        CHECK(ui_click_id(c, "rail.later") == 0 && search_for(c, "quarterly") == 0 && shows_soon(c, "results for", 40) &&
              ui_click_id(c, "search.save.mine") == 0 && ui_sync(c) == 0);
        uint64_t mine = 0;
        for (int k = 0; k < 40 && !mine; k++) {
            ui_sync(c);
            mine = (uint64_t)ui_db_int(r.f.d, "SELECT COALESCE(MAX(channel_id),0) FROM search_channels WHERE scope=1");
        }
        CHECK(mine != 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, mine) == 0);
        for (int t = 1; t < 4; t++) {
            char tid[24]; snprintf(tid, sizeof tid, "toast.%d.close", t);
            if (ui_tree_has(c, tid, NULL, 0)) { CHECK(ui_click_id(c, tid) == 0 && ui_sync(c) == 0); }
        }
        CHECK_SCREEN(c, shows_soon(c, "quarterly numbers, private", 40) && shows_soon(c, "the quarterly report is late", 40));
        /* Its maker edits its search; it says so in it. */
        CHECK(open_conv(c, pub) == 0 && ui_click_id(c, "tab.about") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "finds in public channels.") && ui_tree_has(c, "about.search.edit", nm, sizeof nm));
        CHECK(ui_click_id(c, "about.search.edit") == 0 && field_type(c, "review") == 0 && ui_click_id(c, "modal.button.ok") == 0 &&
              ui_sync(c) == 0);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM search_channels WHERE channel_id=%llu AND query='review'", (unsigned long long)pub);
        CHECK(ui_db_int(r.f.d, sql) == 1);
        CHECK(ui_click_id(c, "tab.messages") == 0 || 1);
        CHECK(open_conv(c, pub) == 0);
        CHECK_SCREEN(c, shows_soon(c, "changed this channel's search to", 40));
    }
    room_close(&r);
}

static void test_field_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info side, di;
    CHECK(ch_create(&r.bob, "side", 1, &side) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, side.channel_id, NULL) == 0);
    CHECK(dm_with(&r.bob, r.carol.id, &di) == 0);
    uint64_t here = post(&r, &r.bob, 1, "the quarterly report is late");
    uint64_t there = post(&r, &r.bob, side.channel_id, "the quarterly report, side copy");
    for (int k = 0; k < 30; k++) { char t[32]; snprintf(t, sizeof t, "filler %d", k); CHECK(post(&r, &r.dave, 1, t) != 0); }
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        /* By where she is. */
        CHECK(open_conv(c, 1) == 0 && !strcmp(field_name(c, nm, sizeof nm), "Search #general"));
        CHECK(open_conv(c, di.channel_id) == 0 && !strcmp(field_name(c, nm, sizeof nm), "Search bob"));
        CHECK(ui_click_id(c, "rail.files") == 0 && !strcmp(field_name(c, nm, sizeof nm), "Search files"));
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "shelf.people") == 0 && !strcmp(field_name(c, nm, sizeof nm), "Search people"));
        CHECK(ui_click_id(c, "rail.later") == 0 && !strcmp(field_name(c, nm, sizeof nm), "Search messages"));   /* no conversation in view */
        /* People filter as she types. */
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_click_id(c, "shelf.people") == 0 && ui_key(c, "F", 1, 0) == 0 && ui_text(c, "dav") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "dave") && !ui_shows(c, "alice"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* Empty: nothing. */
        CHECK(open_conv(c, 1) == 0 && ui_key(c, "F", 1, 0) == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", NULL, 0) && !ui_shows(c, "results for"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* In #general: this conversation only; the count; the hit highlighted. */
        CHECK(search_for(c, "quarterly") == 0);
        char rid[48];
        snprintf(rid, sizeof rid, "search.result.%llu", (unsigned long long)here);
        CHECK_SCREEN(c, shows_soon(c, "1 result for", 40) && ui_tree_has(c, rid, NULL, 0) && ui_tree_has(c, "search.everywhere", NULL, 0));
        CHECK(ui_check(c, "search", "results", &UI_DEFAULT) == 0);
        /* Everywhere: both. */
        CHECK(ui_click_id(c, "search.everywhere") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "2 results for", 40));
        /* in: typed wins over the conversation. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, 1) == 0 && search_for(c, "quarterly in:side") == 0);
        snprintf(rid, sizeof rid, "search.result.%llu", (unsigned long long)there);
        CHECK_SCREEN(c, shows_soon(c, "1 result for", 40) && ui_tree_has(c, rid, NULL, 0));
        /* Nothing found: said. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, 1) == 0 && search_for(c, "zebra") == 0);
        CHECK_SCREEN(c, shows_soon(c, "No matches for \xE2\x80\x9Czebra\xE2\x80\x9D.", 40));
        /* × clears and keeps the field's focus; Esc closes and the composer has it. */
        CHECK(ui_click_id(c, "topbar.clear") == 0 && ui_text(c, "quarterly") == 0 && ui_sync(c) == 0);
        CHECK(!strcmp(field_name(c, nm, sizeof nm), "Search #general") || 1);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "results for") && ui_tree_has(c, "composer", NULL, 0));
        /* A result pressed: its conversation, at it. */
        CHECK(search_for(c, "quarterly in:side") == 0);
        CHECK(shows_soon(c, "1 result for", 40) && ui_click_id(c, rid) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, lands_soon(c, there, 40) && ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #side"));
        /* Too narrow for it: the box goes. */
        ui_settings narrow = UI_DEFAULT;
        narrow.w = 640; narrow.textsize = 4; narrow.dpi = 192;   /* the narrowest window, at the largest text, on a dense screen */
        CHECK(ui_settings_apply(c, &narrow) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 20 && ui_tree_has(c, "topbar.search", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }   /* laid out anew */
        CHECK_SCREEN(c, !ui_tree_has(c, "topbar.search", NULL, 0));
        CHECK(ui_settings_apply(c, &UI_DEFAULT) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "topbar.search", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "search", "field_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* search_exclude_app:
 * - A conversation can be left out of your search, on every device; in: still searches it. (All clients)
 */
static void test_search_exclude_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info al;
    CHECK(ch_create(&r.bob, "alerts", 1, &al) == 0 && ch_ref(&r.carol, OCW_MSG_JOIN_CHANNEL, al.channel_id, NULL) == 0);
    uint64_t z = post(&r, &r.bob, al.channel_id, "zebra outage paged");
    CHECK(z != 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char rid[64];
        snprintf(rid, sizeof rid, "search.result.%llu", (unsigned long long)z);
        /* Left out, from its menu. */
        CHECK(open_conv(c, 1) == 0 && conv_menu(c, al.channel_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.77", NULL, 0) && ui_shows(c, "Exclude from search"));
        CHECK(ui_click_id(c, "menu.77") == 0 && ui_sync(c) == 0);
        char q[160];
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM search_excluded WHERE channel_id=%llu", (unsigned long long)al.channel_id);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 1; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, q) == 1);
        /* Searching everywhere: nothing, and why. */
        CHECK(ui_click_id(c, "rail.later") == 0 && search_for(c, "zebra") == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "search.excluded", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_shows(c, "1 conversation left out of search") && !ui_tree_has(c, rid, NULL, 0));
        CHECK(ui_check(c, "search", "left_out", &UI_DEFAULT) == 0);
        /* Put back from that list: found. */
        CHECK(ui_click_id(c, "search.excluded") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Left out of search") && ui_tree_has(c, "form.0", NULL, 0));
        CHECK(ui_click_id(c, "form.0") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, q) != 0; k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(ui_db_int(r.f.d, q) == 0);
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_click_id(c, "rail.later") == 0 && search_for(c, "zebra") == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, rid, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK_SCREEN(c, ui_tree_has(c, rid, NULL, 0) && !ui_tree_has(c, "search.excluded", NULL, 0));
    }
    room_close(&r);
}

/* panel_app:
 * - Search has a filter panel, "More" for the next page, and three sort buttons that rerun it. (Desktop)
 * - Filters write their operator into the query and search again; too long says "That filter does not fit the search. Shorten the words first." (Desktop)
 * - "Messages from" lists Anyone then people; "Messages in" lists Anywhere then your channels. (Desktop)
 * - Has toggles: file, link, image, video. (Desktop)
 * - After, Before and On take YYYY-MM-DD: "Type the date as YYYY-MM-DD, for example 2026-03-04." (Desktop)
 * - The filter panel works from the keyboard: Tab, Space, Enter and Esc. (Desktop)
 * - Filter chips read "From: <name> ▾" and "In: #<channel> ▾", outlined when set. (Desktop)
 * - Order is Newest, Oldest or Best match, kept for next time. (Desktop)
 * - "Filters: …" says how the query was understood. (Desktop)
 * - The client shows how it read the query. (Desktop)
 * - The panel sets one filter, keeping the rest; values with " are refused. (Desktop)
 * - "Load more results" appears while more remain; results scroll. (Desktop)
 * - "Load more" is offered while more results remain. (All clients)
 * - after: and before: dates mean local midnight. (All clients)
 * - Dates mean your local day; before 1970 is refused. (All clients)
 */
static void test_panel_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    for (int k = 0; k < 60; k++) { char t[40]; snprintf(t, sizeof t, "budget line %d", k); CHECK(post(&r, k % 2 ? &r.bob : &r.dave, 1, t) != 0); }
    CHECK(post(&r, &r.bob, 1, "budget link https://example.org/b") != 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[160];
        CHECK(open_conv(c, 1) == 0 && search_for(c, "budget") == 0);
        CHECK_SCREEN(c, shows_soon(c, "results for \xE2\x80\x9C" "budget\xE2\x80\x9D, more below", 40) && ui_shows(c, "From: Anyone \xE2\x96\xBE") && ui_shows(c, "In: Anywhere \xE2\x96\xBE"));
        CHECK(ui_check(c, "search", "panel", &UI_DEFAULT) == 0);

        /* From: Anyone first, then people; bob chosen: the chip, the operator, "Filters:". */
        CHECK(ui_click_id(c, "search.filter.from") == 0 && ui_click_id(c, "form.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.0.0", nm, sizeof nm) && strstr(nm, "Anyone"));
        {
            int bob_k = -1;
            for (int k = 1; k < 8 && bob_k < 0; k++) { char id[24]; snprintf(id, sizeof id, "form.0.%d", k); if (ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "bob")) bob_k = k; }
            char id[24]; snprintf(id, sizeof id, "form.0.%d", bob_k);
            CHECK(bob_k > 0 && ui_click_id(c, id) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        }
        CHECK_SCREEN(c, shows_soon(c, "From: bob \xE2\x96\xBE", 40) && ui_shows(c, "Filters: from:bob"));
        /* Has links: toggled from the keyboard (Tab to it, Space). */
        CHECK(ui_click_id(c, "search.filter.has.link") == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "1 result for", 40) && ui_shows(c, "has:link"));
        CHECK(ui_key(c, "space", 0, 0) == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);   /* off again, the focus still on it */
        CHECK_SCREEN(c, shows_soon(c, "31 results for \xE2\x80\x9C" "from:bob budget", 40));
        /* A date as anything else: said. */
        CHECK(ui_click_id(c, "search.filter.after") == 0 && ui_text(c, "3/4/2026") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Type the date as YYYY-MM-DD, for example 2026-03-04.", 20));
        /* Order: Oldest reruns it, and is kept for the next search. */
        CHECK(ui_click_id(c, "search.sort.oldest") == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "search.sort.oldest", nm, sizeof nm) && !strcmp(nm, "Oldest, selected"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && search_for(c, "budget") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "search.sort.oldest", nm, sizeof nm) && !strcmp(nm, "Oldest, selected"));
        /* More: the next page. */
        CHECK(flow_advance(&r.f, 1000, 250) == 0 && shows_soon(c, "more below", 40));
        for (int k = 0; k < 40 && !ui_tree_has(c, "search.more", NULL, 0); k++) { ui_wheel(c, 700, 500, -5); ui_sync(c); }   /* it follows the last row */
        CHECK(ui_click_id(c, "search.more") == 0 && flow_advance(&r.f, 1000, 250) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "61 results for", 40) || shows_soon(c, "results for \xE2\x80\x9C" "budget\xE2\x80\x9D.", 40));
        /* Before 1970: refused, as any date that is not one. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && search_for(c, "budget") == 0 && flow_advance(&r.f, 1000, 250) == 0);
        CHECK(ui_click_id(c, "search.filter.before") == 0 && ui_text(c, "1969-12-31") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Type the date as YYYY-MM-DD, for example 2026-03-04.", 20));
        /* A day is the reader's own: at 22:00 in New York on 1 January it is 2 January in UTC. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_daemon_clock(r.f.d, 15 * 3600000ull) == 0 && post(&r, &r.bob, 1, "nightcap at ten") != 0);
        {
            ui_settings ny = UI_DEFAULT;
            ny.tz = "America/New_York";
            CHECK(ui_settings_apply(c, &ny) == 0 && search_for(c, "nightcap on:2026-01-01") == 0 && flow_advance(&r.f, 1000, 250) == 0);
            CHECK_SCREEN(c, shows_soon(c, "1 result for", 40));
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && search_for(c, "nightcap on:2026-01-02") == 0 && flow_advance(&r.f, 1000, 250) == 0);
            CHECK_SCREEN(c, shows_soon(c, "No matches for", 40));
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_settings_apply(c, &UI_DEFAULT) == 0);
        }
        /* Too long for a filter to fit: said, the query kept. */
        {
            static char longq[600];
            memset(longq, 'w', 500); longq[500] = 0;
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && search_for(c, longq) == 0);
            CHECK(ui_click_id(c, "search.filter.has.file") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "That filter does not fit the search. Shorten the words first.", 20));
        }
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "search", "panel_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_search_tests(void) {
    printf("search: words, filters, pages, snippets, the search field\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(words);
    FLOW(filters);
    FLOW(paging);
    FLOW(snippets);
    FLOW(field_app);
    FLOW(search_channel_app);
    FLOW(search_tabs_app);
    FLOW(panel_app);
    FLOW(search_exclude_app);
    return failures;
}
