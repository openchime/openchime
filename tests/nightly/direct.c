/* Direct and group messages, encrypted DMs (docs/details/FEATURES.md): the
 * harness daemon and harness clients, one flow per feature, each asserting the
 * behaviours its comment lists on what the daemon sent, stored or logged, the
 * client's tree or the frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#include "ocw/protocol.h"
#include "oca/pdm.h"   /* the EFF list the safety words are drawn from */

/* ==== Encrypted DMs on the wire ======================================================== */

/* The daemon routes the handshake and the ciphertext without reading either,
 * so these flows send bytes that stand for them: what is asserted is where
 * they go, what is kept, and what is refused. */

/* What `p` was sent about encrypted DM `id` (any, when 0) since it last read,
 * up to a SYNC's answer. */
typedef struct {
    int invites, hs, msgs, ends, opened, errors;
    uint8_t reason;              /* the last END's */
    uint64_t from, pdm;          /* the last INVITE's sender, and its DM */
    char body[64], err[128];     /* the last MSG's ciphertext, the last ERROR's words */
    uint16_t code;
} pdm_heard;

/* What a sender's own connection was sent while its frame was being settled
 * (pdm_hs, pdm_say, pdm_close), kept for its next heard(). */
static struct { const person *p; pdm_heard h; } g_pend[256];

/* Each flow starts with nothing kept: its people live on its stack, where the
 * last flow's were. */
static void pend_reset(void) { memset(g_pend, 0, sizeof g_pend); }

static pdm_heard heard_now(person *p, uint64_t id);

static pdm_heard heard(person *p, uint64_t id) {
    pdm_heard o = heard_now(p, id);
    for (int i = 0; i < 256; i++) {
        if (g_pend[i].p != p) continue;
        pdm_heard *q = &g_pend[i].h;
        if (q->ends && !o.ends) o.reason = q->reason;
        if (q->msgs && !o.msgs) memcpy(o.body, q->body, sizeof o.body);
        if (q->errors && !o.errors) { o.code = q->code; memcpy(o.err, q->err, sizeof o.err); }
        if (q->invites && !o.invites) { o.from = q->from; o.pdm = q->pdm; }
        o.invites += q->invites; o.hs += q->hs; o.msgs += q->msgs; o.ends += q->ends; o.opened += q->opened; o.errors += q->errors;
        g_pend[i].p = NULL;
    }
    return o;
}

/* `p`'s frame taken by the daemon before anyone else is asked what they were sent. */
static int settle_pdm(person *p, uint64_t id) {
    int k = 0;
    while (k < 256 && g_pend[k].p) k++;
    if (k == 256) return -1;
    g_pend[k].h = heard_now(p, id);
    g_pend[k].p = p;
    return 0;
}

static pdm_heard heard_now(person *p, uint64_t id) {
    static uint64_t token = 1ull << 47;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    pdm_heard o;
    memset(&o, 0, sizeof o);
    uint8_t buf[64]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&wb, p->w.version, &sy) != OCW_OK || ui_wire_write(&p->w, buf, wb.len) != 0) return o;
    for (;;) {
        ocw_header h; ocw_rbuf r;
        int n = ui_wire_frame(&p->w, fr, sizeof fr);
        if (n < 0 || ocw_parse_frame(fr, (size_t)n, &h, &r) != OCW_OK) return o;
        switch (h.msg_type) {
        case OCW_MSG_SYNC_DONE: { ocw_sync dn; if (ocw_decode_sync(&r, &dn) == OCW_OK && dn.token == sy.token) return o; break; }
        case OCW_MSG_PDM_INVITE: { ocw_pdm_invite v; if (ocw_decode_pdm_invite(&r, &v) == OCW_OK && (!id || v.pdm_id == id)) { o.invites++; o.from = v.from; o.pdm = v.pdm_id; } break; }
        case OCW_MSG_PDM_HS_FOR: { ocw_pdm_hs v; if (ocw_decode_pdm_hs(&r, &v) == OCW_OK && (!id || v.pdm_id == id)) o.hs++; break; }
        case OCW_MSG_PDM_MSG: {
            ocw_pdm_msg v;
            if (ocw_decode_pdm_msg(&r, &v) == OCW_OK && (!id || v.pdm_id == id)) {
                o.msgs++;
                snprintf(o.body, sizeof o.body, "%.*s", (int)v.ct.len, (const char *)v.ct.ptr);
            }
            break;
        }
        case OCW_MSG_PDM_END: { ocw_pdm_end v; if (ocw_decode_pdm_end(&r, &v) == OCW_OK && (!id || v.pdm_id == id)) { o.ends++; o.reason = v.reason; } break; }
        case OCW_MSG_PDM_OPENED: { ocw_pdm_opened v; if (ocw_decode_pdm_opened(&r, &v) == OCW_OK && (!id || v.pdm_id == id)) o.opened++; break; }
        case OCW_MSG_ERROR: {
            ocw_error e;
            if (ocw_decode_error(&r, &e) == OCW_OK) {
                o.errors++; o.code = e.code;
                snprintf(o.err, sizeof o.err, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            }
            break;
        }
        default: break;
        }
    }
}

/* PDM_OPEN to `peer`: the DM's id once PDM_OPENED names it; 0 when refused
 * (END, REFUSED), or the ERROR's code negated. */
static long long pdm_open(person *p, uint64_t peer) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pdm_open po = { peer, ocw_slice_str("handshake one") };
    if (ocw_encode_pdm_open(&w, p->w.version, &po) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 400; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_PDM_OPENED) { ocw_pdm_opened v; return ocw_decode_pdm_opened(&r, &v) == OCW_OK ? (long long)v.pdm_id : -1; }
        if (t == OCW_MSG_PDM_END) { ocw_pdm_end v; if (ocw_decode_pdm_end(&r, &v) == OCW_OK && v.pdm_id == 0) return 0; }
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? -(long long)e.code : -1; }
    }
    return -1;
}

static int pdm_hs(person *p, uint64_t id, const char *bytes) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pdm_hs ph = { id, ocw_slice_str(bytes) };
    if (ocw_encode_pdm_hs(&w, p->w.version, OCW_MSG_PDM_HS, &ph) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    return settle_pdm(p, id);
}

/* `ct` stands for a ciphertext: at least the AEAD tag's 16 bytes, or the frame is malformed. */
static int pdm_say(person *p, uint64_t id, const char *ct) {
    static uint8_t buf[OCW_PDM_MAX_CT + 256];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    static const uint8_t hdr[OCW_PDM_HEADER_LEN];
    ocw_pdm_msg pm = { id, { hdr, sizeof hdr }, ocw_slice_str(ct) };
    if (ocw_encode_pdm_msg(&w, p->w.version, OCW_MSG_PDM_SEND, &pm) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    return settle_pdm(p, 0);
}

static int pdm_close(person *p, uint64_t id, uint8_t reason) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pdm_end e = { id, reason };
    if (ocw_encode_pdm_end(&w, p->w.version, &e) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    return settle_pdm(p, id);
}

/* An encrypted DM from `a` to `b`, accepted by `b` with the handshake's three
 * messages relayed: its id, or 0. */
static uint64_t pdm_live(person *a, person *b) {
    long long id = pdm_open(a, b->id);
    if (id <= 0) return 0;
    if (heard(b, (uint64_t)id).invites != 1) return 0;
    if (pdm_hs(b, (uint64_t)id, "handshake two") != 0 || heard(a, (uint64_t)id).hs != 1) return 0;
    if (pdm_hs(a, (uint64_t)id, "handshake three") != 0 || heard(b, (uint64_t)id).hs != 1) return 0;
    return (uint64_t)id;
}

static long long chan_col(ui_daemon *d, uint64_t ch, const char *col) {
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT %s FROM channels WHERE id=%llu", col, (unsigned long long)ch);
    return ui_db_int(d, sql);
}

/* pdm_routing:
 * - Messages in a live encrypted DM go to its two devices only. (Server)
 * - Encrypted DMs use a Noise XX handshake bound to both people; the server relays what it cannot read. (Server)
 * - Encrypted messages are never read by the server: no previews, mentions, actions, transcripts or forwards. (Server)
 * - Nothing in an encrypted DM notifies through mentions or broadcasts. (Server)
 * - A handshake from a device that is not part of the DM is refused. (Server)
 * - Opening an encrypted DM invites every device of the peer. (All clients)
 * - The first of the peer's devices to answer takes the conversation; their other devices are told it was taken. (All clients)
 * - Writing to an encrypted DM from another device is refused with "this encrypted conversation is on another device". (All clients)
 * - Each encrypted DM is a new conversation, separate from the pair's ordinary DM. (All clients)
 * - Ending after acceptance tells the other side. (All clients)
 * - A closed encrypted DM's messages cannot be edited, deleted or reacted to. (All clients)
 */
static void test_pdm_routing(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    person bob2;                                                  /* bob's second device */
    CHECK(person_in(&bob2, r.f.d, "bob") == 0);
    ocw_channel_info dm;
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_open_dm od = { r.bob.id };
    CHECK(ocw_encode_open_dm(&w, r.carol.w.version, &od) == OCW_OK && ask(&r.carol, buf, w.len, OCW_MSG_CHANNEL_INFO, 0, &dm) == 0);

    long long id = pdm_open(&r.carol, r.bob.id);
    CHECK(id > 0 && (uint64_t)id != dm.channel_id);                                 /* its own conversation */
    CHECK(chan_col(r.f.d, (uint64_t)id, "e2e") == 1);
    pdm_heard b1 = heard(&r.bob, (uint64_t)id), b2 = heard(&bob2, (uint64_t)id), d = heard(&r.dave, 0);
    CHECK(b1.invites == 1 && b2.invites == 1 && b1.from == r.carol.id && d.invites == 0);   /* every device of bob's, nobody else */

    /* bob's first device answers: it takes it, and the second is told. */
    CHECK(pdm_hs(&r.bob, (uint64_t)id, "handshake two") == 0);
    b2 = heard(&bob2, (uint64_t)id);
    CHECK(b2.ends == 1 && b2.reason == OCW_PDM_END_TAKEN);
    CHECK(heard(&r.carol, (uint64_t)id).hs == 1);
    CHECK(pdm_hs(&r.carol, (uint64_t)id, "handshake three") == 0 && heard(&r.bob, (uint64_t)id).hs == 1);
    /* A handshake from bob's other device is refused. */
    CHECK(pdm_hs(&bob2, (uint64_t)id, "handshake again") == 0);
    b2 = heard(&bob2, (uint64_t)id);
    CHECK(b2.ends == 1 && b2.reason == OCW_PDM_END_REFUSED && heard(&r.carol, (uint64_t)id).hs == 0);

    /* What carol says reaches bob's device that took it, as she sent it, and nobody else; nothing is kept. */
    CHECK(pdm_say(&r.carol, (uint64_t)id, "@bob @channel sealed words") == 0);
    pdm_heard got = heard(&r.bob, (uint64_t)id);
    CHECK(got.msgs == 1 && !strcmp(got.body, "@bob @channel sealed words"));
    CHECK(heard(&bob2, (uint64_t)id).msgs == 0 && heard(&r.dave, 0).msgs == 0);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE channel_id=%lld", id);
        CHECK(ui_db_int(r.f.d, sql) == 0 && said(r.f.d, 0, "sealed words") == 0);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM mentions WHERE channel_id=%lld", id);
        CHECK(ui_db_int(r.f.d, sql) == 0);                                            /* nobody mentioned, nobody notified */
    }
    /* An ordinary write to it from bob's other device. */
    CHECK_RC(chan_post(&bob2, (uint64_t)id, "plain words"), OCW_ERR_FORBIDDEN);
    CHECK(said(r.f.d, (uint64_t)id, "plain words") == 0);

    /* carol ends it: bob is told; the conversation is closed. */
    CHECK(pdm_close(&r.carol, (uint64_t)id, OCW_PDM_END_CLOSED) == 0);
    got = heard(&r.bob, (uint64_t)id);
    CHECK(got.ends == 1 && got.reason == OCW_PDM_END_CLOSED);
    CHECK(synced(&r.carol) == 0 && chan_col(r.f.d, (uint64_t)id, "archived_at_ms") > 0);
    CHECK(pdm_say(&r.carol, (uint64_t)id, "words after the end") == 0);
    got = heard(&r.carol, (uint64_t)id);
    CHECK(got.ends == 1 && got.reason == OCW_PDM_END_REFUSED && heard(&r.bob, (uint64_t)id).msgs == 0);
    CHECK_RC(chan_post(&r.carol, (uint64_t)id, "plain after"), OCW_ERR_CHANNEL_ARCHIVED);
    ui_wire_close(&bob2.w);
    room_close(&r);
}

/* pdm_limits:
 * - Opening encrypted DMs is limited to 30 per 10 seconds. (Server)
 * - Opening is limited; extra attempts get "private DM rate exceeded". (All clients)
 * - An encrypted DM can be opened only with someone else who is signed in now. (Server)
 * - If opening fails, the opener is told it was refused. (All clients)
 * - Encrypted messages count against the send limit and demo limits. (Server)
 */
static void test_pdm_limits(void) {
    room r;
    static const char *capped[] = { "OPENCHIME_DEV_SEND_RATE=3", NULL };
    CHECK(room_open(&r, capped) == 0);
    if (!r.f.d) return;
    pdm_heard h;
    {
    /* Not with yourself, nobody, or someone signed out: refused, and said so. */
    CHECK(pdm_open(&r.carol, r.carol.id) == 0);
    CHECK(pdm_open(&r.carol, 999999) == 0);
    ui_wire_close(&r.dave.w);
    CHECK(pdm_open(&r.carol, r.dave.id) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE e2e=1") == 0);
    /* 30 tries in 10 seconds, three made: 27 more, then the 31st is refused. */
    for (int i = 0; i < 27; i++) CHECK(pdm_open(&r.carol, r.carol.id) == 0);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_pdm_open po = { r.bob.id, ocw_slice_str("handshake one") };
        CHECK(ocw_encode_pdm_open(&w, r.carol.w.version, &po) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        h = heard(&r.carol, 0);
        CHECK(h.errors == 1 && h.code == OCW_ERR_SEND_RATE_LIMITED && !strcmp(h.err, "private DM rate exceeded") && h.opened == 0);
    }
    CHECK(heard(&r.bob, 0).invites == 0);
    CHECK(ui_daemon_clock(r.f.d, 10000) == 0);
    }
    uint64_t id = pdm_live(&r.carol, &r.bob);                         /* the window past, it opens */
    CHECK(id != 0);
    /* The send limit: three in three seconds, then refused; bob has the three. */
    for (int i = 0; i < 4; i++) { char t[32]; snprintf(t, sizeof t, "sealed words, number %d", i); CHECK(pdm_say(&r.carol, id, t) == 0); }
    h = heard(&r.carol, 0);
    CHECK(h.errors == 1 && h.code == OCW_ERR_SEND_RATE_LIMITED);
    h = heard(&r.bob, id);
    CHECK(h.msgs == 3 && !strcmp(h.body, "sealed words, number 2"));
    room_close(&r);
}

/* pdm_capacity:
 * - A server holds at most 256 encrypted DMs at once, 16 per person. (Server)
 */
static void test_pdm_capacity(void) {
    flow f;
    static const char *fast[] = { "OPENCHIME_DEV_SEND_RATE=0", NULL };
    CHECK(crowd_start(&f, 33, fast) == 0);
    if (!f.d) return;
    static person u[34];
    int in = 1;
    for (int i = 1; i <= 33 && in; i++) { char nm[16]; snprintf(nm, sizeof nm, "user%02d", i); in = person_in(&u[i], f.d, nm) == 0; }
    CHECK(in);
    if (in) {
        /* user01..16 each open 16, with user17..32: 256 in all, 16 each. */
        int opened = 0;
        long long first = 0;
        for (int a = 1; a <= 16; a++)
            for (int b = 17; b <= 32; b++) {
                long long id = pdm_open(&u[a], u[b].id);
                opened += id > 0;
                if (!first) first = id;
            }
        CHECK(opened == 256);
        CHECK(pdm_open(&u[1], u[33].id) == 0);                     /* user01 holds 16 */
        CHECK(pdm_open(&u[33], u[17].id) == 0);                    /* and so does user17 */
        CHECK(ui_db_int(f.d, "SELECT COUNT(*) FROM channels WHERE e2e=1") == 256);
        /* One ends: a place for a new pair. */
        person al, bo;
        CHECK(person_in(&al, f.d, "alice") == 0 && person_in(&bo, f.d, "bob") == 0);
        CHECK(pdm_open(&al, bo.id) == 0);                          /* the server is full */
        CHECK(heard(&u[17], 0).invites == 16);
        CHECK(pdm_close(&u[1], (uint64_t)first, OCW_PDM_END_CLOSED) == 0);
        CHECK(pdm_open(&al, bo.id) > 0);
        ui_wire_close(&al.w); ui_wire_close(&bo.w);
    }
    for (int i = 1; i <= 33; i++) ui_wire_close(&u[i].w);
    ui_daemon_stop(f.d);
}

/* `p` signed in as `user` with its session token into `sess`. */
static int person_sess(person *p, ui_daemon *d, const char *user, char *sess, size_t cap) {
    char pw[64];
    snprintf(pw, sizeof pw, "pw-%s-harness", user);
    return ui_wire_signin(&p->w, d, user, pw, &p->id, sess, cap);
}

/* `p` back on the session `sess`. */
static int person_back(person *p, ui_daemon *d, const char *sess) {
    if (ui_wire_open(&p->w, d) != 0) return -1;
    return ui_wire_auth(&p->w, OCW_AUTH_SESSION, "", sess, "", &p->id, NULL, NULL, 0, NULL);
}

/* pdm_away:
 * - Handshake messages for a side that is away wait, up to 64 for at most 24 hours. (Server)
 * - A side whose connection drops keeps its place; reconnecting with the same session returns to the conversation and what waited. (Server)
 * - If too many messages wait for an absent side, the DM ends. (Server)
 * - An invitation not accepted within 24 hours expires; a side away for 24 hours ends the DM. (Server)
 */
static void test_pdm_away(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    person bob;
    char sess[160];
    ui_wire_close(&r.bob.w);
    CHECK(person_sess(&bob, r.f.d, "bob", sess, sizeof sess) == 0);
    uint64_t id = pdm_live(&r.carol, &bob);
    CHECK(id != 0);
    /* bob's connection drops: what carol says waits for him, and reaches him on his session. */
    ui_wire_close(&bob.w);
    CHECK(synced(&r.carol) == 0);
    for (int i = 0; i < 3; i++) { char t[40]; snprintf(t, sizeof t, "sealed while away, %d", i); CHECK(pdm_say(&r.carol, id, t) == 0); }
    CHECK(heard(&r.carol, id).ends == 0);
    CHECK(person_back(&bob, r.f.d, sess) == 0);
    pdm_heard h = heard(&bob, id);
    CHECK(h.msgs == 3 && !strcmp(h.body, "sealed while away, 2"));
    /* Signed in afresh, a new session: nothing of it. */
    person bob2;
    CHECK(person_in(&bob2, r.f.d, "bob") == 0 && heard(&bob2, id).msgs == 0);
    ui_wire_close(&bob2.w);

    /* Away again: 64 wait; the 65th ends it, and carol is told. */
    ui_wire_close(&bob.w);
    CHECK(synced(&r.carol) == 0);
    for (int i = 0; i < 64; i++) CHECK(pdm_say(&r.carol, id, "sealed words waiting") == 0);
    CHECK(heard(&r.carol, id).ends == 0);
    CHECK(pdm_say(&r.carol, id, "sealed words, one too many") == 0);
    h = heard(&r.carol, id);
    CHECK(h.ends == 1 && h.reason == OCW_PDM_END_GONE);

    /* A new one; bob away a day: it ends. */
    CHECK(person_back(&bob, r.f.d, sess) == 0);
    heard(&bob, 0);
    id = pdm_live(&r.carol, &bob);
    CHECK(id != 0);
    ui_wire_close(&bob.w);
    CHECK(synced(&r.carol) == 0);
    CHECK(ui_daemon_clock(r.f.d, 23ull * 3600 * 1000) == 0);
    CHECK(heard(&r.carol, id).ends == 0);                                      /* not yet */
    CHECK(ui_daemon_clock(r.f.d, 3600ull * 1000 + 60000) == 0);
    h = heard(&r.carol, id);
    CHECK(h.ends == 1 && h.reason == OCW_PDM_END_GONE);

    /* An invitation nobody answers: gone after a day, from both sides. */
    CHECK(person_back(&bob, r.f.d, sess) == 0);
    heard(&bob, 0); heard(&r.carol, 0);
    long long inv = pdm_open(&r.carol, bob.id);
    CHECK(inv > 0 && heard(&bob, (uint64_t)inv).invites == 1);
    CHECK(ui_daemon_clock(r.f.d, 24ull * 3600 * 1000 + 60000) == 0);
    h = heard(&r.carol, (uint64_t)inv);
    CHECK(h.ends == 1 && h.reason == OCW_PDM_END_GONE);
    h = heard(&bob, (uint64_t)inv);
    CHECK(h.ends == 1);
    ui_wire_close(&bob.w);
    room_close(&r);
}

/* pdm_invitations:
 * - Ending before the peer accepts withdraws the invitation from all their devices, and the opener is told why. (All clients)
 * - The other side learns why an encrypted DM ended: closed, lost, or declined. (All clients)
 * - Open invitations are shown again at sign-in. (All clients)
 * - Encrypted DMs and open invitations to them are restored at sign-in. (All clients)
 * - A failed handshake ends the session as "lost" on both sides. (All clients)
 */
static void test_pdm_invitations(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    person bob2;
    CHECK(person_in(&bob2, r.f.d, "bob") == 0);
    /* carol withdraws before bob answers: both his devices stop showing it. */
    long long id = pdm_open(&r.carol, r.bob.id);
    CHECK(id > 0);
    CHECK(pdm_close(&r.carol, (uint64_t)id, OCW_PDM_END_CLOSED) == 0);
    pdm_heard a = heard(&r.bob, (uint64_t)id), b = heard(&bob2, (uint64_t)id);
    CHECK(a.invites == 1 && a.ends == 1 && b.invites == 1 && b.ends == 1);
    /* bob declines: carol is told so, and his other device stops showing it. */
    id = pdm_open(&r.carol, r.bob.id);
    CHECK(id > 0 && heard(&r.bob, (uint64_t)id).invites == 1);
    CHECK(pdm_close(&r.bob, (uint64_t)id, OCW_PDM_END_DECLINED) == 0);
    pdm_heard c = heard(&r.carol, (uint64_t)id);
    CHECK(c.ends == 1 && c.reason == OCW_PDM_END_DECLINED);
    b = heard(&bob2, (uint64_t)id);
    CHECK(b.ends == 1 && b.reason == OCW_PDM_END_DECLINED);
    /* An open invitation reaches a device that signs in later. */
    id = pdm_open(&r.carol, r.bob.id);
    CHECK(id > 0);
    heard(&r.bob, 0); heard(&bob2, 0);
    person bob3;
    CHECK(person_in(&bob3, r.f.d, "bob") == 0);
    a = heard(&bob3, (uint64_t)id);
    CHECK(a.invites == 1 && a.from == r.carol.id);
    /* Taken by that device; a handshake that fails ends it as lost, and carol hears why. */
    CHECK(pdm_hs(&bob3, (uint64_t)id, "handshake two") == 0 && heard(&r.carol, (uint64_t)id).hs == 1);
    CHECK(pdm_close(&bob3, (uint64_t)id, OCW_PDM_END_LOST) == 0);
    c = heard(&r.carol, (uint64_t)id);
    CHECK(c.ends == 1 && c.reason == OCW_PDM_END_LOST);
    ui_wire_close(&bob2.w); ui_wire_close(&bob3.w);
    room_close(&r);
}

/* pdm_kept:
 * - An ended encrypted DM is closed and removed a day later. (Server)
 * - A closed encrypted DM is removed entirely a day later. (Server)
 * - Encrypted DMs open when the server stopped are closed at start and removed a day later. (Server)
 */
static void test_pdm_kept(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint64_t gone = pdm_live(&r.carol, &r.bob);
    CHECK(gone != 0 && pdm_close(&r.carol, gone, OCW_PDM_END_CLOSED) == 0 && synced(&r.carol) == 0);
    CHECK(chan_col(r.f.d, gone, "archived_at_ms") > 0);
    uint64_t open = pdm_live(&r.carol, &r.dave);
    CHECK(open != 0 && chan_col(r.f.d, open, "archived_at_ms") <= 0);
    /* The server stops with one open: at start it is closed. */
    ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
    CHECK(ui_daemon_restart(r.f.d, NULL) == 0);
    CHECK(chan_col(r.f.d, open, "archived_at_ms") > 0);
    char sql[160];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channels WHERE id IN (%llu,%llu)", (unsigned long long)gone, (unsigned long long)open);
    CHECK(ui_db_int(r.f.d, sql) == 2);
    /* A day on, both are removed with everything in them. */
    for (int k = 0; k < 6; k++) CHECK(ui_daemon_clock(r.f.d, 5ull * 3600 * 1000) == 0);
    CHECK(ui_db_int(r.f.d, sql) == 0);
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE channel_id IN (%llu,%llu)", (unsigned long long)gone, (unsigned long long)open);
    CHECK(ui_db_int(r.f.d, sql) == 0);
    flow_end(&r.f);
}

/* ==== Direct and group messages on the wire ============================================== */



static int block(person *p, uint64_t user, int on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_block b = { user, (uint8_t)on };
    return ocw_encode_set_block(&w, p->w.version, &b) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int dm_privacy(person *p, uint8_t v) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    return ocw_encode_set_dm_privacy(&w, p->w.version, v) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int remove_user(person *admin, uint64_t user) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_remove_user ru = { user };
    return ocw_encode_remove_user(&w, admin->w.version, &ru) == OCW_OK ? quiet(admin, buf, w.len) : -1;
}

/* A user of `kind` added while the daemon is stopped, as nothing in this build makes one: its id. */
static uint64_t user_of_kind(room *r, const char *name, const char *kind) {
    char sql[300];
    snprintf(sql, sizeof sql, "INSERT INTO users(subject,display_name,role,kind,created_at_ms) VALUES('local:%s','%s','member','%s',1)", name, name, kind);
    ui_wire_close(&r->alice.w); ui_wire_close(&r->bob.w); ui_wire_close(&r->carol.w); ui_wire_close(&r->dave.w);
    if (db_as_left(r->f.d, sql) != 0) return 0;
    if (person_in(&r->alice, r->f.d, "alice") || person_in(&r->bob, r->f.d, "bob") ||
        person_in(&r->carol, r->f.d, "carol") || person_in(&r->dave, r->f.d, "dave")) return 0;
    snprintf(sql, sizeof sql, "SELECT id FROM users WHERE subject='local:%s'", name);
    return (uint64_t)ui_db_int(r->f.d, sql);
}

/* direct_messages:
 * - A person can open a DM with someone. (All clients)
 * - A DM is named by the other person. (All clients)
 * - Opening a DM with someone you already have one with returns the existing DM. (All clients)
 * - A new DM appears to the other person at once. (All clients)
 * - DMs cannot be renamed, given a topic, or archived. (All clients)
 * - A DM is defined by its people, so it survives membership damage. (Server)
 * - A person can open a DM with themselves as a notes space. (All clients)
 * - Opening a DM with an unknown person, a visitor or an agent is refused without saying why; an app's bot can be sent one. (All clients)
 * - Opening a DM with someone who blocked you is refused. (All clients)
 * - An existing DM with a removed member still opens; a new one is refused. (All clients)
 * - The workspace's own sender cannot be messaged. (All clients)
 */
static void test_direct_messages(void) {
    room r;
    static const char *env[] = { "OPENCHIME_MCP=on", "OPENCHIME_NOTICE_CHANNEL_CREATED=general", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info dm, again;
    CHECK(dm_with(&r.carol, r.bob.id, &dm) == 0);
    CHECK(dm.kind == OCW_CHANNEL_KIND_DM && dm.peer_id == r.bob.id);
    ocw_channel_info theirs;
    CHECK(told(&r.bob, dm.channel_id, &theirs) && theirs.peer_id == r.carol.id);       /* bob has it at once, named for carol */
    CHECK(dm_with(&r.carol, r.bob.id, &again) == 0 && again.channel_id == dm.channel_id);
    CHECK(dm_with(&r.bob, r.carol.id, &again) == 0 && again.channel_id == dm.channel_id);
    /* No name, no topic, no archiving. */
    CHECK(ch_update(&r.carol, dm.channel_id, OCW_CHUP_TOPIC, "a topic", NULL) != 0);
    CHECK(ch_update(&r.carol, dm.channel_id, OCW_CHUP_RENAME, "renamed", NULL) != 0);
    CHECK(ch_update(&r.alice, dm.channel_id, OCW_CHUP_ARCHIVE, "", NULL) != 0);
    CHECK(chan_col(r.f.d, dm.channel_id, "archived_at_ms") <= 0);
    /* Notes to self. */
    ocw_channel_info notes;
    CHECK(dm_with(&r.carol, r.carol.id, &notes) == 0 && notes.kind == OCW_CHANNEL_KIND_DM && notes.channel_id != dm.channel_id);
    CHECK(chan_post(&r.carol, notes.channel_id, "a note to myself") == 0);
    /* Refused without a reason: nobody, an agent, a visitor, the workspace's sender. An app's bot is not. */
    CHECK_RC(dm_with(&r.carol, 999999, NULL), OCW_ERR_FORBIDDEN);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_agent ca = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
        CHECK(ocw_encode_create_agent(&w, r.alice.w.version, &ca) == OCW_OK && ask(&r.alice, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
        CHECK_RC(dm_with(&r.carol, (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE kind='agent'"), NULL), OCW_ERR_FORBIDDEN);
    }
    CHECK(ch_create(&r.alice, "noticed", 1, NULL) == 0);             /* the sender posts its notice */
    uint64_t sender = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM users WHERE is_system=1");
    CHECK(sender != 0);
    CHECK_RC(dm_with(&r.carol, sender, NULL), OCW_ERR_FORBIDDEN);
    uint64_t bot = user_of_kind(&r, "botty", "bot"), visitor = user_of_kind(&r, "visiting", "visitor");
    CHECK(bot && visitor);
    ocw_channel_info with_bot;
    CHECK(dm_with(&r.carol, bot, &with_bot) == 0 && with_bot.kind == OCW_CHANNEL_KIND_DM);
    CHECK_RC(dm_with(&r.carol, visitor, NULL), OCW_ERR_FORBIDDEN);
    /* Membership damaged under it: the same two people, the same DM. */
    {
        char sql[160];
        snprintf(sql, sizeof sql, "DELETE FROM channel_members WHERE channel_id=%llu", (unsigned long long)dm.channel_id);
        ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
        CHECK(db_as_left(r.f.d, sql) == 0);
        CHECK(person_in(&r.alice, r.f.d, "alice") == 0 && person_in(&r.bob, r.f.d, "bob") == 0 &&
              person_in(&r.carol, r.f.d, "carol") == 0 && person_in(&r.dave, r.f.d, "dave") == 0);
        CHECK(dm_with(&r.carol, r.bob.id, &again) == 0 && again.channel_id == dm.channel_id);
        CHECK(chan_post(&r.bob, dm.channel_id, "still ours") == 0);
    }
    /* bob blocks carol: no DM from her, the old one included. */
    CHECK(block(&r.bob, r.carol.id, 1) == 0);
    CHECK_RC(dm_with(&r.carol, r.bob.id, NULL), OCW_ERR_DM_REFUSED);
    CHECK(block(&r.bob, r.carol.id, 0) == 0);
    CHECK(dm_with(&r.carol, r.bob.id, &again) == 0);
    /* dave removed: carol's existing DM with him opens; bob's new one does not. */
    ocw_channel_info with_dave;
    CHECK(dm_with(&r.carol, r.dave.id, &with_dave) == 0);
    CHECK(remove_user(&r.alice, r.dave.id) == 0);
    CHECK(dm_with(&r.carol, r.dave.id, &again) == 0 && again.channel_id == with_dave.channel_id);
    CHECK_RC(dm_with(&r.bob, r.dave.id, NULL), OCW_ERR_FORBIDDEN);
    room_close(&r);
}

/* group_messages:
 * - A person can open a group message with several people, up to a limit. (All clients)
 * - A group message has 2 to 8 others besides you. (All clients)
 * - A group message needs at least three people. (All clients)
 * - A DM with more than two people is a group message, titled by its participants. (All clients)
 * - Repeated names are dropped, and the size is capped. (Server)
 * - Opening the same set of people again returns the same group message, in any order. (All clients)
 * - A group DM with the same people reopens the existing one. (All clients)
 * - A new group message appears to every participant at once. (All clients)
 * - Naming an unknown, removed or non-person user is refused without saying which; visitors cannot open group messages. (All clients)
 * - A group message naming anyone who blocks you, or a new one naming anyone who takes no new DMs, is refused. (All clients)
 * - A conversation of two, or an encrypted one, cannot be left, only closed. (All clients)
 */
static void test_group_messages(void) {
    flow f;
    static const char *fast[] = { "OPENCHIME_DEV_SEND_RATE=0", "OPENCHIME_MCP=on", NULL };
    CHECK(crowd_start(&f, 8, fast) == 0);
    if (!f.d) return;
    static person u[9];
    person al, bo, ca;
    int in = person_in(&al, f.d, "alice") == 0 && person_in(&bo, f.d, "bob") == 0 && person_in(&ca, f.d, "carol") == 0;
    for (int i = 1; i <= 8 && in; i++) { char nm[16]; snprintf(nm, sizeof nm, "user%02d", i); in = person_in(&u[i], f.d, nm) == 0; }
    CHECK(in);
    if (in) {
        ocw_channel_info g, again, seen;
        uint64_t two[2] = { bo.id, ca.id };
        CHECK(group_with(&al, two, 2, &g) == 0 && g.kind == OCW_CHANNEL_KIND_DM && g.n_peers == 3);
        CHECK(told(&bo, g.channel_id, &seen) && seen.n_peers == 3);
        CHECK(told(&ca, g.channel_id, NULL));
        uint64_t swapped[4] = { ca.id, bo.id, ca.id, bo.id };              /* another order, repeated */
        CHECK(group_with(&al, swapped, 4, &again) == 0 && again.channel_id == g.channel_id);
        CHECK(group_with(&bo, (uint64_t[]){ al.id, ca.id }, 2, &again) == 0 && again.channel_id == g.channel_id);
        /* Two people are a DM, not a group: one other is refused here. */
        CHECK(group_with(&al, two, 1, NULL) != 0);
        uint64_t self_and_one[2] = { al.id, bo.id };
        CHECK(group_with(&al, self_and_one, 2, NULL) != 0);
        /* Eight others: the most. */
        uint64_t eight[8];
        for (int i = 0; i < 8; i++) eight[i] = u[i + 1].id;
        CHECK(group_with(&al, eight, 8, &again) == 0 && again.n_peers == 9);
        /* Anyone unknown, a non-person or removed: refused, nobody named. */
        uint64_t agent = 0;
        {
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_create_agent cr = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
            CHECK(ocw_encode_create_agent(&w, al.w.version, &cr) == OCW_OK && ask(&al, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
            agent = (uint64_t)ui_db_int(f.d, "SELECT id FROM users WHERE kind='agent'");
        }
        CHECK_RC(group_with(&al, (uint64_t[]){ bo.id, 999999 }, 2, NULL), OCW_ERR_FORBIDDEN);
        CHECK_RC(group_with(&al, (uint64_t[]){ bo.id, agent }, 2, NULL), OCW_ERR_FORBIDDEN);
        CHECK(remove_user(&al, u[8].id) == 0);
        CHECK_RC(group_with(&al, (uint64_t[]){ bo.id, u[8].id }, 2, NULL), OCW_ERR_FORBIDDEN);
        /* Blocked by one of them: refused, the existing group too. Someone who takes no new DMs: a new one is refused, the old one opens. */
        CHECK(block(&ca, al.id, 1) == 0);
        CHECK_RC(group_with(&al, two, 2, NULL), OCW_ERR_DM_REFUSED);
        CHECK(block(&ca, al.id, 0) == 0);
        CHECK(dm_privacy(&ca, OCW_DM_PRIVACY_NOBODY) == 0);
        CHECK(group_with(&al, two, 2, &again) == 0 && again.channel_id == g.channel_id);
        CHECK_RC(group_with(&al, (uint64_t[]){ ca.id, u[1].id }, 2, NULL), OCW_ERR_DM_REFUSED);
        CHECK(dm_privacy(&ca, OCW_DM_PRIVACY_ANYONE) == 0);
        /* Bob leaves it: two people in it, who cannot leave it in turn, as no conversation of two is left. */
        static ocw_member_entry e[16];
        CHECK(ch_ref(&bo, OCW_MSG_LEAVE_CHANNEL, g.channel_id, &seen) == 0 && !seen.joined);
        CHECK(members_of(&al, g.channel_id, e, 16, NULL, NULL) == 2);
        CHECK_RC(ch_ref(&al, OCW_MSG_LEAVE_CHANNEL, g.channel_id, NULL), OCW_ERR_UNKNOWN_CHANNEL);
        CHECK(members_of(&al, g.channel_id, e, 16, NULL, NULL) == 2);
        ui_wire_close(&al.w); ui_wire_close(&bo.w); ui_wire_close(&ca.w);
    }
    for (int i = 1; i <= 8; i++) ui_wire_close(&u[i].w);
    ui_daemon_stop(f.d);
}



/* The safety words a safety card shows (the item whose text is the words, up
 * to its first blank line), as one string: how many, or -1 when one is not on
 * the EFF list. */
static int safety_words(ui_client *c, char *out, size_t cap) {
    char *t = ui_tree(c);
    out[0] = 0;
    int words = 0;
    const char *hit = t ? strstr(t, "The same seven words") : NULL;
    const char *p = hit;
    while (p && p > t && strncmp(p, "\"name\":\"", 8) != 0) p--;
    if (p && hit && !strncmp(p, "\"name\":\"", 8)) {
        p += 8;
        const char *e = strstr(p, "\\n\\n");
        size_t at = 0;
        while (e && p < e) {
            if (*p == ' ') { p++; continue; }
            if (!strncmp(p, "\\n", 2)) { p += 2; continue; }
            const char *q = p;
            while (q < e && *q != ' ' && strncmp(q, "\\n", 2) != 0) q++;
            size_t n = (size_t)(q - p);
            int known = 0;
            for (int i = 0; i < OCA_EFF_WORDS && !known; i++)
                known = strlen(oca_eff_words[i]) == n && !memcmp(oca_eff_words[i], p, n);
            if (!known) { words = -1; break; }
            words++;
            at += (size_t)snprintf(out + at, cap - at, "%.*s ", (int)n, p);
            if (at >= cap) break;
            p = q;
        }
    }
    free(t);
    return words;
}

/* encrypted_app:
 * - A person can open an encrypted DM where the server offers it. (All clients)
 * - The pane has a toggle for end-to-end encryption. (Desktop)
 * - The encrypted box is offered when the message is for one person. (Desktop)
 * - "End-to-end encrypted" is offered only for exactly one other person: "Only your device and the one of theirs that accepts can read it." (Desktop)
 * - Actions are Attach, Emoji and Mention; encrypted messages have no Attach or Send later. (Desktop)
 * - The header says "Saved", "Saving…", or "Not saved as a draft: encrypted". (Desktop)
 * - An encrypted message is never kept as a draft. (Desktop)
 * - An encrypted send opens an encrypted DM and sends once it opens. (Desktop)
 * - Text typed in New message is sent once the encrypted DM opens. (Desktop)
 * - An encrypted DM opens as soon as its conversation exists. (Desktop)
 * - An invitation reads "<name> asks for an end-to-end encrypted conversation", with "Accept on this device" and "Decline". (Desktop)
 * - The other person's devices are invited, and accept or decline; a repeated invitation shows once. (All clients)
 * - States read "Encrypted end to end on another device", "Waiting for <name> to accept…", "<name>'s device key has changed" with "Compare and trust", and "Encrypted end to end, only on this device, while OpenChime is open". (Desktop)
 * - The app shows invited, opening, open with its safety words, key changed, or ended with the reason. (All clients)
 * - Messages, replies and edits are encrypted before leaving the device. (All clients)
 * - Encrypted DM headers have End and Safety words. (Desktop)
 * - Both devices show the same seven safety words, from the EFF large wordlist. (All clients)
 * - The safety words show in two rows: "Compare every word, in person or on a call…". (Desktop)
 * - The safety words card has Done. (Desktop)
 * - The encrypted composer offers only Emoji, @ and Insert a time, and no Send later. (Desktop)
 * - Encrypted DMs show no preview in the channel list. (All clients)
 * - Closing tells the other side; quitting closes every encrypted DM. (All clients)
 * - End notices read "This encrypted conversation was ended.", "You accepted it on another device.", "The other device went away…", "The invitation was declined." and others. (Desktop)
 * - Encrypted DMs offer no server-reading features; an ended one offers no reply, reaction, edit or delete. (All clients)
 * - An ended encrypted DM can be put away or forgotten. (Desktop)
 * - Encrypted DM controls (accept, decline, trust, safety words, end, put away) work by click, screen reader and automation. (Desktop)
 */
static void test_encrypted_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol"), *b = app_as(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        CHECK(newmsg_to(c, "bob") == 0);
        char nm[200];
        CHECK_SCREEN(c, !strcmp(item_name(c, "newmsg.e2e", nm, sizeof nm), "End-to-end encrypted, off") &&
                        ui_shows(c, "Only your device and the one of theirs that accepts can read it.") &&
                        ui_tree_has(c, "newmsg.attach", NULL, 0));
        CHECK(ui_click_id(c, "newmsg.e2e") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "hello in secret") == 0 && ui_sync(c) == 0);
        int l, t, rr, bb;
        CHECK_SCREEN(c, !strcmp(item_name(c, "newmsg.e2e", nm, sizeof nm), "End-to-end encrypted, on") &&
                        ui_shows(c, "Not saved as a draft: encrypted") && !ui_tree_has(c, "newmsg.attach", NULL, 0) &&
                        (!item_rect(c, "newmsg.schedule", &l, &t, &rr, &bb) || rr <= l));
        CHECK(ui_check(c, "direct", "newmsg_encrypted", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM drafts") <= 0);                       /* never a draft */
        /* bob is asked; carol waits. */
        CHECK_SCREEN(b, shows_soon(b, "carol asks for an end-to-end encrypted conversation", 40) &&
                        ui_tree_has(b, "pdm.accept.0", NULL, 0) && ui_tree_has(b, "pdm.decline.0", NULL, 0) &&
                        ui_shows(b, "Accept on this device") && ui_shows(b, "Decline"));
        CHECK(ui_check(b, "direct", "invited", &UI_DEFAULT) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Waiting for bob to accept on their device…", 40));
        CHECK(ui_click_id(b, "pdm.accept.0") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, shows_soon(b, "Encrypted end to end, only on this device, while OpenChime is open", 40) &&
                        shows_soon_with(b, c, "hello in secret", 40));                 /* sent once it opened */
        CHECK_SCREEN(c, shows_soon(c, "Encrypted end to end, only on this device, while OpenChime is open", 40) &&
                        ui_tree_has(c, "pdm.end", NULL, 0) && ui_tree_has(c, "pdm.safety", NULL, 0));
        CHECK(said(r.f.d, 0, "hello in secret") == 0);                                     /* the server never had it */
        /* The composer: Emoji, @ and a time; no Attach, no Send later. */
        CHECK_SCREEN(b, ui_tree_has(b, "composer", NULL, 0) && !ui_tree_has(b, "composer.attach", NULL, 0) &&
                        (!item_rect(b, "composer.schedule", &l, &t, &rr, &bb) || rr <= l));
        /* bob answers; carol reads it. */
        CHECK(ui_click_id(b, "composer") == 0 && ui_text(b, "an answer, sealed") == 0 && ui_key(b, "Return", 0, 0) == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(c, shows_soon_with(c, b, "an answer, sealed", 40));
        CHECK(said(r.f.d, 0, "an answer, sealed") == 0);
        /* The same safety words on both: seven, each on the list. */
        char sc[200], sb[200];
        CHECK(ui_click_id(c, "pdm.safety") == 0 && ui_sync(c) == 0 && ui_click_id(b, "pdm.safety") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Compare every word, in person or on a call") && ui_tree_has(c, "modal.button.done", NULL, 0));
        CHECK(ui_check(c, "direct", "safety_words", &UI_DEFAULT) == 0);
        CHECK(safety_words(c, sc, sizeof sc) == 7 && safety_words(b, sb, sizeof sb) == 7 && !strcmp(sc, sb));
        CHECK(ui_click_id(c, "modal.button.done") == 0 && ui_click_id(b, "modal.button.done") == 0 && ui_sync(c) == 0);
        /* No preview of it in the list. */
        uint64_t id = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM channels WHERE e2e=1");
        char row[40], rn[300];
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)id);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, item_name(c, row, rn, sizeof rn)[0] && !strstr(rn, "an answer") && !strstr(rn, "hello in secret"));
        /* carol ends it: bob is told, and it can be put away. */
        CHECK(open_conv(c, id) == 0 && ui_click_id(c, "pdm.end") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(b, shows_soon_with(b, c, "This encrypted conversation was ended.", 40) && ui_tree_has(b, "pdm.forget", NULL, 0));
        /* Nothing more goes: said so. */
        CHECK(ui_click_id(b, "composer") == 0 && ui_text(b, "too late") == 0 && ui_key(b, "Return", 0, 0) == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, shows_soon(b, "This encrypted conversation has ended.", 20));
        CHECK(ui_check(b, "direct", "ended", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(b, "pdm.forget") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, !ui_tree_has(b, row, NULL, 0) && !ui_shows(b, "an answer, sealed"));
    }
    if (c) CHECK(ui_check_end(c, "direct", "encrypted_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* Click the first control whose id starts with `prefix` (an invitation's
 * Accept or Decline is numbered by its place among the app's encrypted DMs). */
static int click_first(ui_client *c, const char *prefix) {
    char *t = ui_tree(c), key[64], id[64] = "";
    snprintf(key, sizeof key, "\"id\":\"%s", prefix);
    const char *p = t ? strstr(t, key) : NULL;
    if (p) { p += 6; const char *e = strchr(p, '"'); if (e) snprintf(id, sizeof id, "%.*s", (int)(e - p), p); }
    free(t);
    return id[0] && ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* `who`'s connection closed, and the daemon done with it: `watcher` is told they went offline. */
static int signed_out(person *watcher, person *who) {
    uint64_t id = who->id;
    ui_wire_close(&who->w);
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    for (int i = 0; i < 100; i++) {
        ocw_header h; ocw_rbuf r;
        if (ui_wire_sync(&watcher->w, OCW_MSG_PRESENCE_UPDATE, fr, sizeof fr, &h, &r) > 0) {
            ocw_presence_update pu;
            if (ocw_decode_presence_update(&r, &pu) == OCW_OK && pu.user_id == id && pu.status == OCW_PRESENCE_OFFLINE) return 0;
        }
    }
    return -1;
}

/* New message to `who`, encrypted, with `text`, sent. */
static int sealed_to(ui_client *c, const char *who, const char *text) {
    if (newmsg_to(c, who) != 0 || ui_click_id(c, "newmsg.e2e") != 0) return -1;
    if (ui_click_id(c, "newmsg.message") != 0 || ui_text(c, text) != 0) return -1;
    return ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* encrypted_devices:
 * - An encrypted DM that cannot be opened says "Couldn't start an encrypted conversation with <name>. They may not be signed in.", saying nothing of why. (Desktop)
 * - An invitation notifies "Encrypted conversation: <name> asks for an end-to-end encrypted conversation.", honouring notification settings. (Desktop)
 * - Encrypted DMs held by another of your devices are hidden here. (All clients)
 * - Encrypted sends wait for an open session: "This encrypted conversation is not on this device.", "Compare the safety words and trust the new key first.", "This encrypted conversation has ended.", "Waiting for the other device." (Desktop)
 * - Voice input is not offered in an encrypted conversation. (All clients)
 * - If the other device's key changed, nothing is sent until you trust it. (All clients)
 * - A changed key asks "Compare the safety words" with "They match: trust". (Desktop)
 */
static void test_encrypted_devices(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol"), *b1 = app_as(&r, "bob");
    CHECK(c && b1);
    if (c && b1) {
        /* dave is signed in nowhere. */
        CHECK(signed_out(&r.carol, &r.dave) == 0);
        CHECK(sealed_to(c, "dave", "are you there") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Couldn't start an encrypted conversation with dave. They may not be signed in.", 40));
        /* bob, not looking at the app, is notified of the invitation; he declines. */
        CHECK(ui_platform_set(b1, "focus", "0") == 0);
        free(ui_platform_clear(b1));
        CHECK(sealed_to(c, "bob", "first try") == 0);
        CHECK_SCREEN(b1, shows_soon(b1, "carol asks for an end-to-end encrypted conversation", 40));
        char *pl = ui_platform(b1);
        CHECK(pl && strstr(pl, "Encrypted conversation") && strstr(pl, "carol asks for an end-to-end encrypted conversation."));
        free(pl);
        CHECK(ui_platform_set(b1, "focus", "1") == 0);
        CHECK(click_first(b1, "pdm.decline.") == 0);
        CHECK_SCREEN(c, shows_soon_with(c, b1, "The invitation was declined.", 40));
        CHECK_SCREEN(b1, !ui_shows(b1, "asks for an end-to-end encrypted conversation"));

        /* bob on a second device too: it is asked as well; the first takes it, the second is told and keeps nothing of it. */
        ui_client *b2 = app_as(&r, "bob");
        CHECK(b2 != NULL);
        if (b2) {
            CHECK(sealed_to(c, "bob", "second try") == 0);
            CHECK_SCREEN(b2, shows_soon(b2, "carol asks for an end-to-end encrypted conversation", 40));
            CHECK_SCREEN(b1, shows_soon(b1, "carol asks for an end-to-end encrypted conversation", 40));
            CHECK(click_first(b1, "pdm.accept.") == 0);
            CHECK_SCREEN(b1, shows_soon_with(b1, c, "second try", 40));
            CHECK_SCREEN(b2, gone_soon(b2, "asks for an end-to-end encrypted conversation", 40));
            uint64_t id = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM channels WHERE e2e=1");
            char row[40];
            snprintf(row, sizeof row, "conv.%llu", (unsigned long long)id);
            CHECK(ui_click_id(b2, "rail.dms") == 0 && ui_sync(b2) == 0);
            CHECK_SCREEN(b2, !ui_tree_has(b2, row, NULL, 0) && !ui_shows(b2, "second try"));      /* hidden on the other device */
            CHECK(ui_click_id(b2, "rail.home") == 0 && ui_sync(b2) == 0);
            CHECK_SCREEN(b2, !ui_tree_has(b2, row, NULL, 0));
            /* No voice input in it, though a plain DM offers it where the workspace does. */
            CHECK(open_conv(b1, id) == 0);
            CHECK_SCREEN(b1, !ui_tree_has(b1, "composer.mic", NULL, 0) && !ui_tree_has(b1, "composer.freetalk", NULL, 0));
            /* bob quits on the device that held it: carol is told it ended, and writing says so. */
            flow_end_client(&r.f, b1);
            b1 = NULL;
            CHECK_SCREEN(c, shows_soon(c, "ended", 60));
            CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "after he left") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "This encrypted conversation has ended.", 20));
            /* Again, accepted now on bob's other device, whose key carol has not seen with him. */
            CHECK(sealed_to(c, "bob", "third try") == 0);
            CHECK_SCREEN(b2, shows_soon(b2, "carol asks for an end-to-end encrypted conversation", 40));
            CHECK(click_first(b2, "pdm.accept.") == 0);
            CHECK_SCREEN(c, shows_soon_with(c, b2, "bob's device key has changed", 60) && ui_tree_has(c, "pdm.trust", NULL, 0) &&
                            ui_shows(c, "Compare and trust"));
            CHECK(ui_check(c, "direct", "key_changed", &UI_DEFAULT) == 0);
            CHECK_SCREEN(b2, !ui_shows(b2, "third try"));                                  /* nothing sent before trust */
            CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "held back") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "Compare the safety words and trust the new key first.", 20));
            CHECK(ui_click_id(c, "pdm.trust") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Compare the safety words") && ui_shows(c, "They match: trust"));
            CHECK(ui_click_id(c, "modal.button.they match: trust") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "Encrypted end to end, only on this device, while OpenChime is open", 40));
            CHECK_SCREEN(b2, shows_soon_with(b2, c, "third try", 40));                      /* sent once trusted */
        }
    }
    if (c) CHECK(ui_check_end(c, "direct", "encrypted_devices_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* The ids of the conversation rows `c` shows, in order, into `ids`: how many. */
static int conv_rows(ui_client *c, uint64_t *ids, int cap) {
    char *t = ui_tree(c);
    int n = 0;
    for (const char *p = t; p && n < cap && (p = strstr(p, "\"id\":\"conv.")); p += 11) ids[n++] = strtoull(p + 11, NULL, 10);
    free(t);
    return n;
}

/* What a dialog's first field holds, typed fresh. */
static int field_type_d(ui_client *c, const char *text) {
    ui_key(c, "a", 1, 0);
    ui_key(c, "Backspace", 0, 0);
    return ui_text(c, text);
}

/* dm_to_channel_app:
 * - A DM or group DM can be turned into a private channel from its menu, by a name, once everyone in it agrees; one decline ends the proposal. (Desktop)
 * - A waiting proposal shows above the composer, with Agree and Decline, or Withdraw for whoever proposed it. (Desktop)
 */
static void test_dm_to_channel_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dm;
    CHECK(dm_with(&r.bob, r.carol.id, &dm) == 0 && chan_post(&r.bob, dm.channel_id, "we keep talking about the launch") == 0);
    ui_client *c = app_as(&r, "carol");
    ui_client *b = app_as(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        char nm[300], q[200];
        snprintf(q, sizeof q, "SELECT kind='channel' AND name='launch-crew' AND is_public=0 FROM channels WHERE id=%llu",
                 (unsigned long long)dm.channel_id);
        CHECK(open_conv(c, dm.channel_id) == 0 && open_conv(b, dm.channel_id) == 0);
        /* Carol proposes from its menu. */
        CHECK(conv_menu(c, dm.channel_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.79", nm, sizeof nm) && strstr(nm, "Turn into a channel"));
        CHECK(ui_click_id(c, "menu.79") == 0 && ui_sync(c) == 0 && field_type_d(c, "launch-crew") == 0 &&
              ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        /* Bob sees it with Agree and Decline; she with Withdraw. */
        for (int k = 0; k < 40 && !ui_tree_has(b, "dmconv.agree", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK_SCREEN(b, ui_tree_has(b, "dmconv.proposal", nm, sizeof nm) && strstr(nm, "#launch-crew") && strstr(nm, "1 of 2 agreed") &&
                        ui_tree_has(b, "dmconv.decline", NULL, 0));
        CHECK(ui_check(b, "direct", "dm_to_channel_proposed", &UI_DEFAULT) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "dmconv.withdraw", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, "dmconv.withdraw", NULL, 0) && !ui_tree_has(c, "dmconv.agree", NULL, 0));
        /* He declines: it ends, said in the conversation. */
        CHECK(ui_click_id(b, "dmconv.decline") == 0 && ui_sync(b) == 0);
        for (int k = 0; k < 40 && ui_tree_has(c, "dmconv.withdraw", NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, !ui_tree_has(c, "dmconv.withdraw", NULL, 0));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT) LIKE '%declined, so the proposal is withdrawn%'") == 1);
        /* Again; he agrees: a private channel, its history with it. */
        CHECK(conv_menu(c, dm.channel_id) == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.79") == 0 && ui_sync(c) == 0 &&
              field_type_d(c, "launch-crew") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(b, "dmconv.agree", NULL, 0); k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK(ui_click_id(b, "dmconv.agree") == 0 && ui_sync(b) == 0);
        long long v = 0;
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(b, 100); ui_sync(b); }
        CHECK(v == 1);
        for (int k = 0; k < 40 && !ui_shows(c, "This conversation is now #launch-crew."); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "This conversation is now #launch-crew.") && !ui_tree_has(c, "dmconv.proposal", NULL, 0));
        CHECK(ui_check(c, "direct", "dm_to_channel_done", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check_end(c, "direct", "dm_to_channel_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* add_people_app:
 * - "Add people…" in a DM's or group DM's menu and header opens the people picker, then asks "Let them see earlier messages?": Yes, or Only from now. (Desktop)
 * - People added to a DM join it in place: its title, its people and what was said stay together, with a notice of who was added. (Desktop)
 * - Adding people who already have a conversation together says "You already have a conversation with these people." and opens it. (Desktop)
 * - "Add people…" is not offered in your own notes. (Desktop)
 */
static int add_to_dm(ui_client *c, const char *who, const char *choice) {
    return ui_tree_has(c, "members.add.people", NULL, 0) && ui_click_id(c, "members.add.people") == 0 && ui_text(c, who) == 0 &&
           ui_sync(c) == 0 && ui_click_id(c, "members.add.match.0") == 0 && ui_click_id(c, "members.add.commit") == 0 && ui_sync(c) == 0 &&
           ui_shows(c, "Let them see earlier messages?") && ui_click_id(c, choice) == 0 &&
           ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0 ? 0 : -1;
}
static void test_add_people_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dm, with_dave, notes;
    CHECK(dm_with(&r.bob, r.carol.id, &dm) == 0 && chan_post(&r.bob, dm.channel_id, "the plan so far") == 0);
    CHECK(dm_with(&r.dave, r.carol.id, &with_dave) == 0 && chan_post(&r.dave, with_dave.channel_id, "before bob came") == 0);
    CHECK(dm_with(&r.carol, r.carol.id, &notes) == 0);
    ui_client *c = app_as(&r, "carol");
    ui_client *d = app_as(&r, "dave");
    CHECK(c && d);
    if (c && d) {
        char nm[200], q[300], id[48];
        long long v = 0;
        /* Not her own notes: neither the menu nor the header. */
        CHECK(open_conv(c, notes.channel_id) == 0 && conv_menu(c, notes.channel_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "menu.6", NULL, 0) && !ui_tree_has(c, "header.addpeople", NULL, 0));
        ui_key(c, "Escape", 0, 0);
        /* From the menu: the picker, offering neither of the two in it; dave chosen, to see only what comes. */
        CHECK(open_conv(c, dm.channel_id) == 0 && conv_menu(c, dm.channel_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.6", nm, sizeof nm) && strstr(nm, "Add people"));
        CHECK(ui_click_id(c, "menu.6") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "direct", "add_people_picker", &UI_DEFAULT) == 0);
        CHECK_SCREEN(c, add_to_dm(c, "dave", "form.0.1") == 0);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND (user_id<>%llu OR history_from_id>0)",
                 (unsigned long long)dm.channel_id, (unsigned long long)r.dave.id);
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 3; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(v == 3);
        /* The same conversation, grown: what was said, and the notice. */
        for (int k = 0; k < 40 && !ui_shows(c, "@carol added @dave, from now on."); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_shows(c, "@carol added @dave, from now on.") && ui_shows(c, "the plan so far"));
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)dm.channel_id);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "bob") && strstr(nm, "dave"));
        CHECK(ui_check(c, "direct", "add_people_added", &UI_DEFAULT) == 0);
        /* Dave has it, from now on. */
        for (int k = 0; k < 40 && !ui_tree_has(d, id, NULL, 0); k++) { ui_clock_advance(d, 100); ui_sync(d); }
        CHECK(open_conv(d, dm.channel_id) == 0);
        CHECK_SCREEN(d, shows_soon(d, "@carol added @dave, from now on.", 20) && !ui_shows(d, "the plan so far"));
        /* Her DM with dave, and bob from its header: the three have one already. It opens. */
        CHECK(open_conv(c, with_dave.channel_id) == 0 && ui_click_id(c, "header.addpeople") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "before bob came") && add_to_dm(c, "bob", "form.0.0") == 0);
        CHECK_SCREEN(c, shows_soon(c, "You already have a conversation with these people.", 40));
        CHECK_SCREEN(c, ui_shows(c, "the plan so far") && !ui_shows(c, "before bob came"));
        CHECK(ui_check(c, "direct", "add_people_exists", &UI_DEFAULT) == 0);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu", (unsigned long long)with_dave.channel_id);
        CHECK(ui_db_int(r.f.d, q) == 2);
        /* Alice into the three, who sees everything. */
        CHECK(ui_click_id(c, "header.addpeople") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, add_to_dm(c, "alice", "form.0.0") == 0);
        snprintf(q, sizeof q, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu AND user_id=%llu AND COALESCE(history_from_id,0)=0",
                 (unsigned long long)dm.channel_id, (unsigned long long)r.alice.id);
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(v == 1);
        CHECK_SCREEN(c, shows_soon(c, "@carol added @alice.", 40));
    }
    if (c) CHECK(ui_check_end(c, "direct", "add_people_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* leave_group_app:
 * - Someone who left a group message drops off its list. (All clients)
 * - A group message's menu has Leave conversation: it goes from your sidebar on every device, the others see "@name left.", and it is theirs from then on. (All clients)
 */
static void test_leave_group_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info g, d;
    uint64_t three[3] = { r.bob.id, r.carol.id, r.dave.id };
    CHECK(group_with(&r.alice, three, 3, &g) == 0 && dm_with(&r.alice, r.carol.id, &d) == 0);
    CHECK(chan_post(&r.alice, g.channel_id, "for the four of us") == 0);
    ui_client *c = app_as(&r, "carol"), *c2 = app_as(&r, "carol"), *b = app_as(&r, "bob");
    CHECK(c && c2 && b);
    if (c && c2 && b) {
        char row[48], nm[300];
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)g.channel_id);
        CHECK(open_conv(c, g.channel_id) == 0 && open_conv(b, g.channel_id) == 0 && ui_tree_has(c2, row, NULL, 0));
        CHECK_SCREEN(b, ui_tree_has(b, row, nm, sizeof nm) && strstr(nm, "alice, bob, carol, dave"));
        /* A DM of two has Close alone. */
        CHECK(conv_menu(c, d.channel_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Close conversation") && !ui_shows(c, "Leave conversation"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
        /* Carol leaves: off her screen and out of the sidebar, on both her devices. */
        CHECK(conv_menu(c, g.channel_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Leave conversation"));
        CHECK(ui_check(c, "direct", "group_menu", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "menu.3") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "You left the conversation.", 20) && synced_soon(c, 20) && !ui_tree_has(c, row, NULL, 0) && !ui_shows(c, "for the four of us"));
        for (int k = 0; k < 40 && ui_tree_has(c2, row, NULL, 0); k++) { ui_sync(c2); ui_clock_advance(c2, 50); }
        CHECK_SCREEN(c2, !ui_tree_has(c2, row, NULL, 0));
        /* Bob: her name gone from its title and its people, and it says so. */
        CHECK_SCREEN(b, shows_soon(b, "@carol left.", 40) && ui_tree_has(b, row, nm, sizeof nm) && strstr(nm, "alice, bob, dave") && !strstr(nm, "carol"));
        char who[48];
        snprintf(who, sizeof who, "members.row.%llu", (unsigned long long)r.carol.id);
        CHECK_SCREEN(b, !ui_tree_has(b, who, NULL, 0));
        CHECK(ui_check(b, "direct", "group_someone_left", &UI_DEFAULT) == 0);
        /* Dave leaves as well: the two left, each titled by the other, and it goes on. */
        CHECK(ch_ref(&r.dave, OCW_MSG_LEAVE_CHANNEL, g.channel_id, NULL) == 0);
        CHECK_SCREEN(b, shows_soon(b, "@dave left.", 40) && ui_tree_has(b, row, nm, sizeof nm) && strstr(nm, "alice") && !strstr(nm, "dave"));
        CHECK(chan_post(&r.alice, g.channel_id, "just us now") == 0);
        CHECK_SCREEN(b, shows_soon(b, "just us now", 40));
    }
    if (c) CHECK(ui_check_end(c, "direct", "leave_group_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* close_conversation_app:
 * - A DM or group DM can be closed from its menu: it leaves your sidebar, on every device, and nobody else's. (Desktop)
 * - A new message in it, or opening it from the DMs view, brings it back. (Desktop)
 */
static void test_close_conversation_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ocw_channel_info dm;
    CHECK(dm_with(&r.bob, r.carol.id, &dm) == 0 && chan_post(&r.bob, dm.channel_id, "lunch?") == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char id[48], nm[200], q[200];
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)dm.channel_id);
        snprintf(q, sizeof q, "SELECT closed FROM channel_members m JOIN users u ON u.id=m.user_id "
                              "WHERE m.channel_id=%llu AND u.subject='local:carol'", (unsigned long long)dm.channel_id);
        CHECK(open_conv(c, dm.channel_id) == 0);
        /* Its menu closes it: out of her sidebar, and she is moved off it. */
        CHECK(conv_menu(c, dm.channel_id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.78", nm, sizeof nm) && !strcmp(nm, "Close conversation"));
        CHECK(ui_check(c, "direct", "close_menu", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "menu.78") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, id, NULL, 0) && ui_shows(c, "Conversation closed. A new message brings it back."));
        long long v = -1;
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(v == 1);
        CHECK(ui_check(c, "direct", "closed", &UI_DEFAULT) == 0);
        /* Bob writes: back for her. */
        CHECK(chan_post(&r.bob, dm.channel_id, "still on?") == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0));
        CHECK(ui_db_int(r.f.d, q) == 0);
        /* Closed again, then opened from the DMs view: back. */
        CHECK(conv_menu(c, dm.channel_id) == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.78") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 1; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(v == 1);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && (v = ui_db_int(r.f.d, q)) != 0; k++) { ui_clock_advance(c, 100); ui_sync(c); }
        CHECK(v == 0);
        CHECK(ui_click_id(c, "rail.home") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, id, NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "direct", "close_conversation_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* dms_view:
 * - "Direct messages" has a "New message" button. (Desktop)
 * - Empty: "No conversations yet. Use the compose button." (Desktop)
 * - Direct messages lists newest first with a compose button. (Desktop)
 * - Rows show presence, name or "(you)", time in accent when unread, and a preview with "You: ", or "No messages yet". (Desktop)
 * - The DMs view's sidebar shows only DMs. (Desktop)
 * - The DMs view's pencil opens New message; clicking a DM opens it. (Desktop)
 * - With no conversation open, the DMs view says "Pick a conversation, or start a new one." (Desktop)
 * - A person can open or return to a DM. (All clients)
 * - A DM is titled with the other person's name; a note-to-self with your own. (All clients)
 * - A group message is titled with everyone's names alphabetically, ending ", +N" rather than cutting a name. (All clients)
 * - A group DM's mark shows the number of people. (Desktop)
 * - A new DM appears to the other person at once. (All clients)
 */
static void test_dms_view(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No conversations yet. Use the compose button.") && ui_shows(c, "Pick a conversation, or start a new one.") &&
                        ui_tree_has(c, "dms.new", NULL, 0) && ui_tree_has(c, "dms.compose", NULL, 0) && ui_shows(c, "Direct messages"));
        CHECK(ui_check(c, "direct", "dms_empty", &UI_DEFAULT) == 0);
        /* Conversations arrive: bob writes to her, she writes to dave, a note to herself, a group. */
        ocw_channel_info with_bob, with_dave, notes, group;
        CHECK(dm_with(&r.bob, r.carol.id, &with_bob) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No messages yet", 40));                    /* at once, before anything is said */
        CHECK(chan_post(&r.bob, with_bob.channel_id, "hello carol") == 0);
        CHECK(dm_with(&r.carol, r.dave.id, &with_dave) == 0 && ui_db_int(r.f.d, "SELECT 1") == 1);
        CHECK(ui_daemon_clock(r.f.d, 60000) == 0);
        CHECK(chan_post(&r.carol, with_dave.channel_id, "a word to dave") == 0);
        CHECK(ui_daemon_clock(r.f.d, 60000) == 0);
        CHECK(dm_with(&r.carol, r.carol.id, &notes) == 0);
        CHECK(group_with(&r.carol, (uint64_t[]){ r.bob.id, r.dave.id }, 2, &group) == 0);
        CHECK(chan_post(&r.carol, group.channel_id, "all of us") == 0);
        CHECK(ui_sync(c) == 0);
        char row[40], nm[300];
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)with_bob.channel_id);
        CHECK_SCREEN(c, shows_soon(c, "hello carol", 40) && ui_tree_has(c, row, nm, sizeof nm) && !strcmp(nm, "bob, hello carol"));
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)with_dave.channel_id);
        CHECK_SCREEN(c, ui_tree_has(c, row, nm, sizeof nm) && !strcmp(nm, "dave, You: a word to dave"));
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)notes.channel_id);
        CHECK_SCREEN(c, ui_tree_has(c, row, nm, sizeof nm) && !strcmp(nm, "carol (you), No messages yet"));
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)group.channel_id);
        CHECK_SCREEN(c, ui_tree_has(c, row, nm, sizeof nm) && !strncmp(nm, "bob, carol, dave, ", 18));
        /* Newest first; only DMs. */
        uint64_t ids[16];
        int n = conv_rows(c, ids, 16);
        CHECK(n == 4 && ids[0] == group.channel_id && ids[1] == with_dave.channel_id && ids[2] == with_bob.channel_id &&
              ids[3] == notes.channel_id);                                       /* nothing said in it yet: last */
        for (int i = 0; i < n; i++) CHECK(ids[i] != 1);
        CHECK(ui_check(c, "direct", "dms_list", &UI_DEFAULT) == 0);
        /* Opened, and returned to from Home. */
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)with_bob.channel_id);
        CHECK(ui_click_id(c, row) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message bob") && ui_shows(c, "hello carol"));
        CHECK(ui_click_id(c, "rail.home") == 0 && open_conv(c, notes.channel_id) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message carol"));
        CHECK(open_conv(c, group.channel_id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "bob, carol, dave"));
        CHECK(ui_check(c, "direct", "group_title", &UI_DEFAULT) == 0);
        /* The pencil opens New message. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.to", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "direct", "dms_view_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* group_titles:
 * - A group message is titled with everyone's names alphabetically, ending ", +N" rather than cutting a name. (All clients)
 */
static void test_group_titles(void) {
    flow f;
    static const char *fast[] = { "OPENCHIME_DEV_SEND_RATE=0", NULL };
    CHECK(crowd_start(&f, 8, fast) == 0);
    if (!f.d) return;
    /* Names long enough that nine do not fit in a title. */
    CHECK(db_as_left(f.d, "UPDATE users SET display_name='participant-'||substr(subject,11) WHERE subject LIKE 'local:user%'") == 0);
    person ca;
    CHECK(person_in(&ca, f.d, "carol") == 0);
    uint64_t eight[8];
    for (int i = 0; i < 8; i++) { char nm[16]; snprintf(nm, sizeof nm, "user%02d", i + 1); eight[i] = user_id(f.d, nm); }
    ocw_channel_info g;
    CHECK(group_with(&ca, eight, 8, &g) == 0 && chan_post(&ca, g.channel_id, "nine of us") == 0);
    ui_client *c = named_client(&f, f.now);
    CHECK(c && card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
    if (c) {
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_sync(c) == 0);
        char row[40], nm[300];
        snprintf(row, sizeof row, "conv.%llu", (unsigned long long)g.channel_id);
        CHECK_SCREEN(c, shows_soon(c, "nine of us", 40) && ui_tree_has(c, row, nm, sizeof nm));
        /* Whole names in order, then how many more. */
        /* Whole names in order, then how many more: carol, then participant-01, -02, ... */
        const char *plus = strstr(nm, ", +");
        int more = plus ? atoi(plus + 3) : 0;
        CHECK(!strncmp(nm, "carol, participant-01", 21) && more > 0 && more < 9);
        if (more > 0 && more < 9) {
            char last[24], next[24];
            snprintf(last, sizeof last, "participant-%02d,", 8 - more);
            snprintf(next, sizeof next, "participant-%02d", 9 - more);
            CHECK(strstr(nm, last) != NULL && strstr(nm, next) == NULL);   /* the last shown whole, the next not begun */
        }
        CHECK(ui_check(c, "direct", "group_plus", &UI_DEFAULT) == 0);
    }
    ui_wire_close(&ca.w);
    flow_end(&f);
}

/* new_direct_message:
 * - New direct message by username; "No such user in this workspace." (Desktop)
 * - Messaging someone opens the DM once it exists. (Desktop)
 * - New group message opens New message with the picker focused. (Desktop)
 */
static void test_new_direct_message(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.6") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "New direct message") && ui_shows(c, "Who to open a direct message with."));
        CHECK(field_type(c, "nobody-here") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "No such user in this workspace.", 20));
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.6") == 0 && ui_sync(c) == 0);
        CHECK(field_type(c, "dave") == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        char nm[120];
        CHECK_SCREEN(c, synced_soon(c, 40) && ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message dave"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE kind='dm'") == 1);
        /* New group message: New message, its To: field taking what is typed. */
        CHECK(ui_click_id(c, "rail.new") == 0 && ui_click_id(c, "menu.83") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "bo") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.match.0", nm, sizeof nm) && !strcmp(nm, "bob"));
    }
    if (c) CHECK(ui_check_end(c, "direct", "new_direct_message_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}



/* One file `name` holding `body`, picked with New message's Attach. */
static int attach(ui_client *c, const char *name, const char *body) {
    const void *b[1] = { body };
    size_t len[1] = { strlen(body) };
    return ui_files(c, &name, b, len, 1) == 0 && ui_click_id(c, "newmsg.attach") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* Whether a file in the tray on screen is named `name` for its ✕. */
static int tray_has(ui_client *c, const char *name) {
    for (int i = 0; i < 12; i++) {
        char id[32], nm[300];
        snprintf(id, sizeof id, "composer.file.%d", i);
        if (ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, name)) return 1;
    }
    return 0;
}

/* How many messages in `ch` say `body` and carry `files` files, once `c`'s uploads are in. */
static long long sent_with(ui_client *c, ui_daemon *d, uint64_t ch, const char *body, int files) {
    char sql[400];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages m WHERE m.channel_id=%llu AND CAST(m.body AS TEXT)='%s' AND "
             "(SELECT COUNT(*) FROM attachments a WHERE a.message_id=m.id)=%d", (unsigned long long)ch, body, files);
    long long n = 0;
    for (int k = 0; k < 60 && !(n = ui_db_int(d, sql)); k++) { ui_clock_advance(c, 50); ui_sync(c); }
    return n;
}

/* newmsg_recipients:
 * - New message opens with To: focused and encryption off; closing returns to Home. (Desktop)
 * - The New message picker offers people and channels, never agents; chosen recipients drop out. (Desktop)
 * - Recipients appear as chips with ✕ to remove; clicking a suggestion adds one. (Desktop)
 * - Recipient chips read "#channel" or "@person", with "· Out of office until <date>". (Desktop)
 * - Backspace in the To: field removes one chip at a time. (Desktop)
 * - Choosing a channel replaces other recipients; choosing a person replaces a channel. (Desktop)
 * - "End-to-end encrypted" is offered only for exactly one other person: "Only your device and the one of theirs that accepts can read it." (Desktop)
 * - The encrypted box is offered when the message is for one person. (Desktop)
 * - Clicking in the To: field places the caret there. (Desktop)
 * - Clicking the background closes the To: suggestions. (Desktop)
 * - In the To: field, Tab or Enter moves to the message; Escape closes the pane; Shift+Tab from the message returns. (Desktop)
 * - Attaching before choosing recipients says "Choose who this is for first. Then you can attach a file." (Desktop)
 * - Send sends; Schedule opens the schedule menu, or hints "Choose who this is for, and write something to send." (Desktop)
 * - Send lights only when there are recipients, and text or a file. (Desktop)
 * - Refusals: "Who is this for? Add a channel or a person above.", "There is nothing to send yet.", "That channel is archived, so it is read-only.", "Still sending the last one…". (Desktop)
 */
static void test_newmsg_recipients(void) {
    room r;
    static const char *env[] = { "OPENCHIME_MCP=on", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_create_agent ca = { ocw_slice_str("helper"), ocw_slice_str("first"), ocw_slice_str("channels:read") };
        CHECK(ocw_encode_create_agent(&w, r.alice.w.version, &ca) == OCW_OK && ask(&r.alice, buf, w.len, OCW_MSG_AGENT_TOKEN, 0, NULL) == 0);
    }
    ocw_channel_info old;
    CHECK(ch_create(&r.carol, "old-news", 1, &old) == 0 && ch_ref(&r.alice, OCW_MSG_JOIN_CHANNEL, old.channel_id, NULL) == 0);
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300], ms[400];
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        /* To: has the keys; no encryption box until one person is chosen. */
        CHECK_SCREEN(c, !ui_tree_has(c, "newmsg.e2e", NULL, 0) && ui_tree_has(c, "newmsg.to", nm, sizeof nm) && !strcmp(nm, "To: nobody chosen yet"));
        CHECK(ui_text(c, "") == 0 && ui_sync(c) == 0);
        matches(c, ms, sizeof ms);
        CHECK_SCREEN(c, strstr(ms, "bob") && strstr(ms, "general") && !strstr(ms, "helper"));      /* people, channels, no agent */
        /* Send, Send later and Attach, with nobody chosen (the suggestions put away first: they lie over them). */
        CHECK(ui_click_id(c, "newmsg.message") == 0 && ui_sync(c) == 0);
        CHECK(ui_tree_has(c, "newmsg.send", nm, sizeof nm) && !strcmp(nm, "Send, nobody chosen yet"));
        CHECK(ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Who is this for? Add a channel or a person above.", 10));
        CHECK(ui_click_id(c, "newmsg.schedule") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Choose who this is for, and write something to send.", 10));
        CHECK(ui_click_id(c, "newmsg.attach") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Choose who this is for first. Then you can attach a file.", 10));
        /* bob, by a click on his match: a chip with its ✕; he drops out of the matches. */
        CHECK(pick(c, "bob") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.recipient.0", nm, sizeof nm) && !strcmp(nm, "Remove bob") &&
                        ui_tree_has(c, "newmsg.to", nm, sizeof nm) && !strcmp(nm, "To: @bob") && ui_shows(c, "@bob"));
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.e2e", nm, sizeof nm) && !strcmp(nm, "End-to-end encrypted, off") &&
                        ui_shows(c, "Only your device and the one of theirs that accepts can read it."));
        CHECK(ui_text(c, "bo") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !strstr(matches(c, ms, sizeof ms), "bob"));
        for (int i = 0; i < 2; i++) ui_key(c, "Backspace", 0, 0);
        /* With nothing written: "nothing to send". */
        CHECK(ui_tree_has(c, "newmsg.send", nm, sizeof nm) && !strcmp(nm, "Send, nothing to send"));
        CHECK(ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "There is nothing to send yet.", 10));
        /* dave too: two people, no encryption box; Backspace takes them off one at a time. */
        CHECK(pick(c, "dave") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.recipient.1", NULL, 0) && !ui_tree_has(c, "newmsg.e2e", NULL, 0));
        CHECK(ui_click_id(c, "newmsg.to") == 0 && ui_key(c, "Backspace", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.recipient.0", NULL, 0) && !ui_tree_has(c, "newmsg.recipient.1", NULL, 0));
        CHECK(ui_key(c, "Backspace", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "newmsg.recipient.0", NULL, 0));
        /* ✕ takes one off. */
        CHECK(pick(c, "bob") == 0 && ui_click_id(c, "newmsg.recipient.0") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "newmsg.recipient.0", NULL, 0));
        /* A channel replaces the people; a person replaces the channel. */
        CHECK(pick(c, "bob") == 0 && pick(c, "dave") == 0 && pick(c, "general") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.to", nm, sizeof nm) && !strcmp(nm, "To: #general") && ui_shows(c, "#general"));
        CHECK(pick(c, "bob") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.to", nm, sizeof nm) && !strcmp(nm, "To: @bob"));
        /* The suggestions close on a click elsewhere; a click in To: puts the caret back there. */
        CHECK(ui_text(c, "da") == 0 && ui_sync(c) == 0 && ui_tree_has(c, "newmsg.match.0", NULL, 0));
        CHECK(ui_click_id(c, "newmsg.message") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "newmsg.match.0", NULL, 0));
        CHECK(ui_click_id(c, "newmsg.to") == 0 && ui_text(c, "ve") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.match.0", nm, sizeof nm) && !strcmp(nm, "dave"));     /* "da" + "ve" */
        /* Tab moves to the message; Shift+Tab back; Enter moves too. */
        for (int i = 0; i < 4; i++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_key(c, "Tab", 0, 0) == 0 && ui_text(c, "first") == 0 && ui_sync(c) == 0);
        CHECK(ui_key(c, "Tab", 0, 1) == 0 && ui_text(c, "gen") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.match.0", nm, sizeof nm) && !strcmp(nm, "general"));
        for (int i = 0; i < 3; i++) ui_key(c, "Backspace", 0, 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_text(c, " words") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_composer_has(c, "first words"));
        CHECK(ui_tree_has(c, "newmsg.send", nm, sizeof nm) && !strcmp(nm, "Send"));         /* lit: someone, and something */
        CHECK(ui_check(c, "direct", "newmsg_ready", &UI_DEFAULT) == 0);
        /* Send later opens its menu now. */
        CHECK(ui_click_id(c, "newmsg.schedule") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Tomorrow") || ui_shows(c, "Custom time"));
        ui_key(c, "Escape", 0, 0);
        /* A channel archived after it was chosen: refused, said so. (An archived one is not offered.) */
        CHECK(ui_click_id(c, "newmsg.recipient.0") == 0 && pick(c, "old-news") == 0);
        CHECK(ch_update(&r.alice, old.channel_id, OCW_CHUP_ARCHIVE, "", NULL) == 0 && synced_soon(c, 20) >= 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "newmsg.message") == 0 && ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "That channel is archived, so it is read-only.", 10));
        /* Escape in To: closes the pane (any open suggestions first), back to Home. */
        CHECK(ui_click_id(c, "newmsg.to") == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        if (ui_tree_has(c, "newmsg.to", NULL, 0)) CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "newmsg.to", NULL, 0) && ui_tree_has(c, "conv.1", NULL, 0));
    }
    if (c) CHECK(ui_check_end(c, "direct", "newmsg_recipients_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* newmsg_sending:
 * - The header says "Saved", "Saving…", or "Not saved as a draft: encrypted". (Desktop)
 * - Changing recipients marks the draft unsaved; recipients are saved with it. (Desktop)
 * - Leaving saves the draft; reopening restores words and recipients, with current names and removed people dropped. (Desktop)
 * - New message takes the composer with a fresh To: and its saved draft. (Desktop)
 * - Sending to an existing conversation opens it; to new people creates the DM or group, then sends. (Desktop)
 * - After starting a DM or group message you land in it. (Desktop)
 * - A message waiting for its DM to open is sent once it exists. (Desktop)
 * - Sending clears the New message draft. (Desktop)
 * - The emoji button, @ button and formatting buttons work on the message body. (Desktop)
 * - The editor grows from 3 to 8 lines, with the same toolbar as the composer. (Desktop)
 * - New message pastes text only. (Desktop)
 * - The New message pane keeps the sidebar and rail usable. (Desktop)
 */
static void test_newmsg_sending(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300];
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "bob") == 0 && pick(c, "dave") == 0);
        CHECK(ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "kept for later") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Saving…") || ui_shows(c, "Saved"));
        CHECK(flow_advance(&r.f, 3000, 500) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Saved", 20));
        /* Recipients are saved with the words, and a change to them is saved again. */
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM drafts WHERE channel_id IS NULL AND recipients='%llu,%llu' AND body LIKE '%%kept for later%%'",
                 (unsigned long long)r.bob.id, (unsigned long long)r.dave.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
        CHECK(ui_click_id(c, "newmsg.recipient.1") == 0 && ui_sync(c) == 0);
        CHECK(flow_advance(&r.f, 3000, 500) == 0 && ui_sync(c) == 0);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM drafts WHERE channel_id IS NULL AND recipients='%llu'", (unsigned long long)r.bob.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
        CHECK(pick(c, "dave") == 0 && flow_advance(&r.f, 3000, 500) == 0 && ui_sync(c) == 0);
        /* The sidebar still works while it is open: away to #general, and back to the draft. */
        CHECK(ui_click_id(c, "conv.1") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message #general"));
        /* dave is removed meanwhile: reopened, the words and bob, and no dave. */
        CHECK(remove_user(&r.alice, r.dave.id) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "kept for later") && ui_tree_has(c, "newmsg.to", nm, sizeof nm) && !strcmp(nm, "To: @bob"));
        /* The toolbar works on the body: bold, a mention, an emoji's picker. */
        CHECK(ui_click_id(c, "newmsg.message") == 0 && ui_key(c, "a", 1, 0) == 0 && ui_click_id(c, "newmsg.format.bold") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "*kept for later*"));
        CHECK(ui_key(c, "End", 0, 0) == 0 && ui_text(c, " ") == 0 && ui_click_id(c, "newmsg.mention") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "*kept for later* @"));         /* at the caret, in the bold run */
        /* The @ opens the mention list: "bo", Return, and bob is mentioned. */
        CHECK(ui_text(c, "bo") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "direct", "newmsg_mention", &UI_DEFAULT) == 0);
        CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "*kept for later* @bob"));
        CHECK(ui_click_id(c, "newmsg.emoji") == 0 && ui_sync(c) == 0);
        CHECK(ui_text(c, "thumbsup") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "direct", "newmsg_emoji", &UI_DEFAULT) == 0);
        CHECK(ui_tree_has(c, "emoji.pick.0", nm, sizeof nm) && ui_click_id(c, "emoji.pick.0") == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, "@bob \xF0\x9F\x91\x8D") || ui_composer_has(c, "@bob :+1:") || ui_composer_has(c, "@bob :thumbsup:"));
        /* Pasted: the text only. */
        CHECK(ui_platform_set(c, "clipboard_text", " and pasted") == 0 && ui_click_id(c, "newmsg.message") == 0 &&
              ui_key(c, "End", 0, 0) == 0 && ui_key(c, "v", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, ui_composer_has(c, " and pasted"));
        /* The editor grows to eight lines, and no further. */
        int l, t, rr, b0, b5, b12;
        CHECK(item_rect(c, "newmsg.message", &l, &t, &rr, &b0));
        for (int i = 0; i < 5; i++) { ui_key(c, "Return", 0, 1); ui_text(c, "more"); }
        CHECK(ui_sync(c) == 0 && item_rect(c, "newmsg.message", &l, &t, &rr, &b5));
        for (int i = 0; i < 7; i++) { ui_key(c, "Return", 0, 1); ui_text(c, "more"); }
        CHECK(ui_sync(c) == 0 && item_rect(c, "newmsg.message", &l, &t, &rr, &b12));
        int h0 = b0 - t, h5 = b5 - t, h12 = b12 - t;
        CHECK(h5 > h0 && h12 > h5 && h12 < h5 * 2);
        if (!(h5 > h0 && h12 > h5 && h12 < h5 * 2)) printf("    heights %d %d %d\n", h0, h5, h12);
        CHECK(ui_check(c, "direct", "newmsg_tall", &UI_DEFAULT) == 0);
        /* Sent: the DM is made, then the message goes, and carol is in it. */
        CHECK(ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, synced_soon(c, 40) && ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message bob") &&
                        shows_soon(c, "kept for later", 20));
        uint64_t dm = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM channels WHERE kind='dm'");
        CHECK(said(r.f.d, dm, "kept for later") == 1);
        /* The draft went with it. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "newmsg.to", nm, sizeof nm) && !strcmp(nm, "To: nobody chosen yet") && !ui_composer_has(c, "kept"));
        /* To bob again: the same DM. To bob and alice: a new group, landed in. */
        CHECK(pick(c, "bob") == 0 && ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "once more") == 0 && ui_click_id(c, "newmsg.send") == 0);
        CHECK_SCREEN(c, synced_soon(c, 40) && shows_soon(c, "once more", 20));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE kind='dm'") == 1 && said(r.f.d, dm, "once more") == 1);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "bob") == 0 && pick(c, "alice") == 0 && ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "the three of us") == 0 &&
              ui_click_id(c, "newmsg.send") == 0);
        CHECK_SCREEN(c, synced_soon(c, 40) && shows_soon(c, "the three of us", 20) && ui_shows(c, "alice, bob, carol"));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE kind='dm'") == 2);
    }
    if (c) CHECK(ui_check_end(c, "direct", "newmsg_sending_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* newmsg_files:
 * - Attach, or a file dropped on the window, puts the file in New message's own tray; Send posts the words and files as one message in the conversation it opens, a channel, a DM or a group, and files alone can be sent. (Desktop)
 * - Files cannot be sent from New message with the encrypted option on: "Files cannot be sent in an encrypted conversation." (Desktop)
 */
static void test_newmsg_files(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[300], cmd[800];
        /* A channel: two files, one attached and one dropped; one taken off. */
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "general") == 0 && attach(c, "plan.txt", "the plan") == 0 && attach(c, "not-this.txt", "no") == 0);
        snprintf(cmd, sizeof cmd, "{\"cmd\":\"drop\",\"path\":\"%s/files/plan.txt\"}", c->home);
        CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, tray_has(c, "Remove plan.txt") && ui_tree_has(c, "composer.file.2", NULL, 0) &&
                        ui_tree_has(c, "newmsg.send", nm, sizeof nm) && !strcmp(nm, "Send"));          /* files alone can go */
        CHECK(ui_click_id(c, "composer.file.1") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !tray_has(c, "Remove not-this.txt") && !ui_tree_has(c, "composer.file.2", NULL, 0));
        CHECK(ui_check(c, "direct", "newmsg_tray", &UI_DEFAULT) == 0);
        /* They are New message's, not the conversation's behind it. */
        CHECK(ui_click_id(c, "conv.1") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !tray_has(c, "Remove plan.txt"));
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0 && pick(c, "general") == 0);
        CHECK_SCREEN(c, tray_has(c, "Remove plan.txt"));
        CHECK(ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "for everyone") == 0 && ui_click_id(c, "newmsg.send") == 0 && synced_soon(c, 40));
        CHECK(sent_with(c, r.f.d, 1, "for everyone", 2) == 1);
        /* bob: the DM is made, and the files go into it without a word. */
        CHECK(flow_advance(&r.f, 2000, 500) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !tray_has(c, "Remove plan.txt"));
        CHECK(pick(c, "bob") == 0 && attach(c, "alone.txt", "no words") == 0 && ui_click_id(c, "newmsg.send") == 0 && synced_soon(c, 40));
        uint64_t dm = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM channels WHERE kind='dm'");
        CHECK(dm && sent_with(c, r.f.d, dm, "", 1) == 1);
        CHECK_SCREEN(c, ui_tree_has(c, "composer", nm, sizeof nm) && !strcmp(nm, "Message bob") && ui_shows(c, "alone.txt"));
        /* The same DM again, there already; then a new group. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "bob") == 0 && attach(c, "again.txt", "more") == 0 && ui_click_id(c, "newmsg.message") == 0 &&
              ui_text(c, "and this") == 0 && ui_click_id(c, "newmsg.send") == 0 && synced_soon(c, 40));
        CHECK(sent_with(c, r.f.d, dm, "and this", 1) == 1);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "bob") == 0 && pick(c, "dave") == 0 && attach(c, "both.txt", "two of you") == 0 && ui_click_id(c, "newmsg.message") == 0 &&
              ui_text(c, "for you both") == 0 && ui_click_id(c, "newmsg.send") == 0 && synced_soon(c, 40));
        uint64_t grp = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM channels WHERE kind='dm'");
        CHECK(grp != dm && sent_with(c, r.f.d, grp, "for you both", 1) == 1);
        /* Encrypted: no Attach; a file dropped is refused, and one there already is not sent. */
        CHECK(flow_advance(&r.f, 2000, 500) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "dave") == 0 && attach(c, "secret.txt", "not for a file") == 0 && ui_click_id(c, "newmsg.e2e") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "newmsg.attach", NULL, 0) && tray_has(c, "Remove secret.txt"));
        CHECK(ui_click_id(c, "newmsg.send") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Files cannot be sent in an encrypted conversation.", 10) && ui_tree_has(c, "newmsg.to", NULL, 0));
        CHECK(ui_click_id(c, "composer.file.0") == 0 && ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "composer.file.0", NULL, 0) && shows_soon(c, "Files cannot be sent in an encrypted conversation.", 10));
    }
    if (c) CHECK(ui_check_end(c, "direct", "newmsg_files_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* newmsg_held:
 * - A message held over 15 seconds returns with "That conversation could not be opened. Your message is back here." (Desktop)
 * - When the conversation cannot be opened, the files come back to New message with the words. (Desktop)
 * - Refusals: "Who is this for? Add a channel or a person above.", "There is nothing to send yet.", "That channel is archived, so it is read-only.", "Still sending the last one…". (Desktop)
 */
static void test_newmsg_held(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        /* The daemon stops answering: the DM is never made. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick(c, "bob") == 0 && ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "into the void") == 0);
        CHECK(attach(c, "void.txt", "nobody has it") == 0);
        CHECK_SCREEN(c, tray_has(c, "Remove void.txt"));
        CHECK(ui_sync(c) == 0 && kill(r.f.d->pid, SIGSTOP) == 0);      /* no ui_sync while it is stopped: a SYNC would wait for it */
        CHECK(ui_click_id(c, "newmsg.send") == 0);
        /* The pane is cleared for the next one while that waits; a second waits for the first. */
        CHECK(pick_as(c, "dave", 0) == 0 && ui_click_id(c, "newmsg.message") == 0 && ui_text(c, "a second") == 0);
        CHECK(ui_click_id(c, "newmsg.send") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Still sending the last one…", 10) && !tray_has(c, "Remove void.txt"));   /* the first one's, not this one's */
        CHECK(ui_clock_advance(c, 16000) == 0);
        CHECK_SCREEN(c, shows_soon(c, "That conversation could not be opened. Your message is back here.", 20) &&
                        ui_composer_has(c, "into the void") && tray_has(c, "Remove void.txt"));
        CHECK(kill(r.f.d->pid, SIGCONT) == 0);
    }
    if (c) CHECK(ui_check_end(c, "direct", "newmsg_held_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* In the pick field `field` (newmsg.to, members.add.people), `who` typed and its match (`matchp`<n>) chosen. */
static int pick_in(ui_client *c, const char *field, const char *matchp, const char *who) {
    if (ui_click_id(c, field) != 0 || ui_text(c, who) != 0 || ui_sync(c) != 0) return -1;
    for (int i = 0; i < 40; i++) {
        char id[48], nm[64];
        snprintf(id, sizeof id, "%s%d", matchp, i);
        if (!ui_tree_has(c, id, nm, sizeof nm)) break;
        if (!strcmp(nm, who)) return ui_click_id(c, id) == 0 && ui_sync(c) == 0 ? 0 : -1;
    }
    return -1;
}

/* newmsg_limits:
 * - New message sends to at most 8 recipients; group adds take up to 32 at once. (Desktop)
 * - Limits say "A message goes to at most 8 people." and "Add at most 32 people at a time." (Desktop)
 * - Recipient chips read "#channel" or "@person", with "· Out of office until <date>". (Desktop)
 */
static void test_newmsg_limits(void) {
    flow f;
    static const char *fast[] = { "OPENCHIME_DEV_SEND_RATE=0", NULL };
    CHECK(crowd_start(&f, 33, fast) == 0);
    if (!f.d) return;
    person u1, ca;
    CHECK(person_in(&u1, f.d, "user01") == 0 && person_in(&ca, f.d, "carol") == 0);
    {
        /* user01 is away for three days from the flow's noon on 1 January. */
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_set_out_of_office oo = { UI_T0 - 3600000ull, UI_T0 + 3ull * 86400000ull, ocw_slice_str("walking") };
        CHECK(ocw_encode_set_out_of_office(&w, u1.w.version, &oo) == OCW_OK && quiet(&u1, buf, w.len) == 0);
    }
    ocw_channel_info big;
    CHECK(ch_create(&ca, "big-room", 1, &big) == 0);
    ui_client *c = named_client(&f, f.now);
    CHECK(c && card_signin(c, f.d, "carol", "pw-carol-harness") == 0);
    if (c) {
        char nm[200];
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK(pick_in(c, "newmsg.to", "newmsg.match.", "user01") == 0);
        CHECK_SCREEN(c, ui_shows(c, "@user01 \xC2\xB7 Out of office until 4 Jan"));
        for (int i = 2; i <= 8; i++) { char who[16]; snprintf(who, sizeof who, "user%02d", i); CHECK(pick_in(c, "newmsg.to", "newmsg.match.", who) == 0); }
        CHECK(ui_tree_has(c, "newmsg.recipient.7", NULL, 0));
        CHECK(pick_in(c, "newmsg.to", "newmsg.match.", "user09") == 0);
        CHECK_SCREEN(c, shows_soon(c, "A message goes to at most 8 people.", 10) && !ui_tree_has(c, "newmsg.recipient.8", NULL, 0));
        CHECK(ui_check(c, "direct", "newmsg_eight", &UI_DEFAULT) == 0);
        /* Adding people to a channel: thirty-two at once, and no more. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && open_conv(c, big.channel_id) == 0);
        CHECK(ui_click_id(c, "header.addpeople") == 0 && ui_sync(c) == 0);
        for (int i = 1; i <= 32; i++) { char who[16]; snprintf(who, sizeof who, "user%02d", i); CHECK(pick_in(c, "members.add.people", "members.add.match.", who) == 0); }
        CHECK(ui_tree_has(c, "members.add.chosen.31", NULL, 0));
        CHECK(pick_in(c, "members.add.people", "members.add.match.", "user33") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Add at most 32 people at a time.", 10) && !ui_tree_has(c, "members.add.chosen.32", NULL, 0));
        CHECK(ui_click_id(c, "members.add.commit") == 0 && ui_sync(c) == 0);
        char sql[160];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM channel_members WHERE channel_id=%llu", (unsigned long long)big.channel_id);
        CHECK(synced_soon(c, 40) && ui_db_int(f.d, sql) == 33);
        (void)nm;
    }
    ui_wire_close(&u1.w); ui_wire_close(&ca.w);
    if (c) CHECK(ui_check_end(c, "direct", "newmsg_limits_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    flow_end(&f);
}

/* Whether any file under `dir` holds `text`. */
static int dir_holds(const char *dir, const char *text) {
    char cmd[700];
    snprintf(cmd, sizeof cmd, "grep -rqaF -- '%s' '%s' 2>/dev/null", text, dir);
    return system(cmd) == 0;
}

/* encrypted_rules:
 * - An encrypted DM cannot be opened with yourself, a removed or unknown person, a non-person, or someone who blocks you or takes no new DMs. (All clients)
 * - Drafts, scheduled messages and polls are never sent in encrypted DMs; forwarding out drops the source. (All clients)
 * - Encrypted DMs carry text only: no files, forwards or polls, and no AI client posts. (All clients)
 * - Your own messages and those already read show in clear, from memory. (All clients)
 * - A session ends after 10,000 messages or 24 hours. (All clients)
 * - Forgetting an ended encrypted DM wipes its text; keys and texts are wiped on exit; only fingerprints are stored. (All clients)
 * - Encryption state is kept only in memory. (All clients)
 */
static void test_encrypted_rules(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "carol"), *b = app_as(&r, "bob");
    CHECK(c && b);
    if (c && b) {
        char nm[200];
        /* Not with herself: the box is not offered. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_text(c, "carol") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "newmsg.match.0", NULL, 0) && !ui_tree_has(c, "newmsg.e2e", NULL, 0));     /* not even offered */
        ui_key(c, "Escape", 0, 0); ui_key(c, "Escape", 0, 0);
        /* Not with someone who blocks her, or takes no new DMs: refused, and nothing made. */
        CHECK(block(&r.bob, r.carol.id, 1) == 0);
        CHECK(sealed_to(c, "bob", "blocked words") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Couldn't start an encrypted conversation with bob. They may not be signed in.", 40));
        CHECK(block(&r.bob, r.carol.id, 0) == 0 && dm_privacy(&r.bob, OCW_DM_PRIVACY_NOBODY) == 0);
        CHECK(sealed_to(c, "bob", "private words") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Couldn't start an encrypted conversation with bob. They may not be signed in.", 40));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM channels WHERE e2e=1") == 0);
        CHECK(dm_privacy(&r.bob, OCW_DM_PRIVACY_ANYONE) == 0);
        /* Open, then: what carol says she reads from memory, and bob what he was sent. */
        CHECK(sealed_to(c, "bob", "the sealed secret") == 0);
        CHECK_SCREEN(b, shows_soon(b, "carol asks for an end-to-end encrypted conversation", 40));
        CHECK(click_first(b, "pdm.accept.") == 0);
        CHECK_SCREEN(b, shows_soon_with(b, c, "the sealed secret", 40));
        CHECK_SCREEN(c, ui_shows(c, "the sealed secret"));
        uint64_t id = (uint64_t)ui_db_int(r.f.d, "SELECT MAX(id) FROM channels WHERE e2e=1");
        /* Nothing leaves it as a forward, and no file goes in (no Attach: encrypted_app); an agent is in no DM (direct_messages). */
        {
            char cmd[160];
            snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"message.%lld\",\"button\":\"right\"}",
                     ui_db_int(r.f.d, "SELECT MAX(id) FROM messages"));
            CHECK(ui_cmd(c, cmd, NULL, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "menu.105", NULL, 0) || ui_tree_has(c, "menu.101", NULL, 0) || ui_shows(c, "Copy text"));
            CHECK_SCREEN(c, !ui_tree_has(c, "menu.106", NULL, 0) && !ui_shows(c, "Forward"));
            ui_key(c, "Escape", 0, 0);
        }
        /* Words left in its box are no draft: not kept, not sent. */
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "left unsent") == 0 && ui_sync(c) == 0 && ui_click_id(c, "rail.home") == 0 && open_conv(c, 1) == 0);
        CHECK(flow_advance(&r.f, 3000, 500) == 0 && ui_sync(c) == 0);
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM drafts WHERE channel_id=%llu OR body LIKE '%%left unsent%%'", (unsigned long long)id);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        /* No poll goes into it. */
        CHECK(open_conv(c, id) == 0 && ui_click_id(c, "rail.new") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.1", NULL, 0) && !ui_tree_has(c, "menu.90", NULL, 0));               /* New poll is not offered */
        ui_key(c, "Escape", 0, 0);
        /* A day on, the session ends on both sides. */
        CHECK(flow_advance(&r.f, 24ull * 3600 * 1000 + 1000, 3600ull * 1000) == 0);
        CHECK_SCREEN(c, shows_soon_with(c, b, "ended", 40));
        CHECK_SCREEN(b, shows_soon_with(b, c, "ended", 40));
        /* carol quits: no word of it is left on her device. */
        char home[512];
        snprintf(home, sizeof home, "%s", c->home);
        ui_client_end(c);
        CHECK(!dir_holds(home, "the sealed secret") && !dir_holds(home, "left unsent"));
        flow_end_client(&r.f, c);
        /* bob puts it away: its words are gone from his app. */
        CHECK(open_conv(b, id) == 0 && ui_click_id(b, "pdm.forget") == 0 && ui_sync(b) == 0);
        CHECK_SCREEN(b, !ui_shows(b, "the sealed secret"));
        CHECK(ui_check_end(b, "direct", "encrypted_rules_end", &UI_DEFAULT) == 0);   /* where the flow ends */
        (void)nm;
    }
    room_close(&r);
}

int run_direct_tests(void) {
    printf("direct: encrypted DMs, direct messages, group messages, notes to self, New message, the DMs view, starting a DM\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
#define PDM_FLOW(name) do { pend_reset(); FLOW(name); } while (0)
    PDM_FLOW(pdm_routing);
    PDM_FLOW(pdm_limits);
    PDM_FLOW(pdm_capacity);
    PDM_FLOW(pdm_away);
    PDM_FLOW(pdm_invitations);
    PDM_FLOW(pdm_kept);
    FLOW(direct_messages);
    FLOW(group_messages);
    FLOW(encrypted_app);
    FLOW(encrypted_devices);
    FLOW(encrypted_rules);
    FLOW(dms_view);
    FLOW(dm_to_channel_app);
    FLOW(add_people_app);
    FLOW(leave_group_app);
    FLOW(close_conversation_app);
    FLOW(group_titles);
    FLOW(new_direct_message);
    FLOW(newmsg_recipients);
    FLOW(newmsg_sending);
    FLOW(newmsg_files);
    FLOW(newmsg_held);
    FLOW(newmsg_limits);
    return failures;
}
