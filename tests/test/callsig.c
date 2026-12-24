/* Getting back into a call (callsig.h, PROTOCOL.md §5.17): what the call
 * signalling does when this device is put out of a call by something other than
 * its own act, driven frame by frame with a fake engine and a fake clock. */

#include "oca/callsig.h"
#include "oca/model.h"
#include "check.h"

#include <stdlib.h>
#include <string.h>

#define CH   7u
#define CALL 1234u
#define ME   42u
#define BOB  43u

/* The frames callsig wrote, by type. */
static int g_sent[0x200];
static int fake_write(void *wctx, const uint8_t *buf, size_t len) {
    (void)wctx;
    ocw_header hdr; ocw_rbuf p;
    if (ocw_parse_frame(buf, len, &hdr, &p) == OCW_OK && hdr.msg_type < 0x200) g_sent[hdr.msg_type]++;
    return 0;
}

/* The engine: starts, stops, and says its path is lost when told to. */
static int g_started, g_stopped, g_path_lost;
static int f_start(void *c, const char *h, uint16_t port, const uint8_t *t, size_t tl, uint64_t u, uint8_t s) {
    (void)c; (void)h; (void)port; (void)t; (void)tl; (void)u; (void)s;
    g_started++;
    g_path_lost = 0;
    return 0;
}
static void f_roster(void *c, uint32_t e, const ocw_call_part *p, int n) { (void)c; (void)e; (void)p; (void)n; }
static void f_tx(void *c, uint32_t e, uint8_t s, const uint8_t *k) { (void)c; (void)e; (void)s; (void)k; }
static void f_rx(void *c, uint64_t u, uint8_t s, uint32_t e, const uint8_t *k) { (void)c; (void)u; (void)s; (void)e; (void)k; }
static void f_stop(void *c) { (void)c; g_stopped++; }
static int  f_lost(void *c) { (void)c; return g_path_lost; }
/* The share it is told to show, and whether its own is listed. */
static uint64_t g_shown;
static int g_shown_calls, g_listed;
static void f_sharer(void *c, uint64_t u) { (void)c; g_shown = u; g_shown_calls++; }
static void f_sharing(void *c, int on) { (void)c; g_listed = on; }
static const occ_call_media FAKE = { f_start, f_roster, f_tx, f_rx, f_stop, f_sharer, 0, NULL, NULL, f_lost, f_sharing };

/* The events callsig raised since the last look, by type; freed. */
static int g_ev[OCA_EV_CALL_LOST + 1];
static void drain(oca_queue *q) {
    memset(g_ev, 0, sizeof g_ev);
    oca_ev *e;
    while ((e = oca_queue_try_pop(q)) != NULL) {
        if (e->type >= 0 && e->type <= OCA_EV_CALL_LOST) g_ev[e->type]++;
        oca_ev_free(e);
    }
}

static void feed(oca_callsig *cs, oca_queue *q, const uint8_t *buf, size_t len) {
    ocw_header hdr; ocw_rbuf p;
    CHECK(ocw_parse_frame(buf, len, &hdr, &p) == OCW_OK);
    CHECK(oca_callsig_frame(cs, hdr.msg_type, &p, "relay", fake_write, NULL, q) == 1);
}

/* A part: `user` at `slot` with a device key of bytes `key` (0 = this device's). */
static ocw_call_part part(const oca_callsig *cs, uint64_t user, uint8_t slot, uint8_t key) {
    ocw_call_part pt; memset(&pt, 0, sizeof pt);
    pt.user_id = user;
    pt.slot = slot;
    if (key) memset(pt.device_key, key, OCW_CALL_DEVICE_KEY_LEN);
    else memcpy(pt.device_key, cs->pk, OCW_CALL_DEVICE_KEY_LEN);
    return pt;
}

static void joined(oca_callsig *cs, oca_queue *q, uint32_t epoch) {
    ocw_call_part parts[2] = { part(cs, ME, 0, 0), part(cs, BOB, 1, 0xB0) };
    static const uint8_t tok[16];
    ocw_call_joined jd = { CALL, 9999, { tok, sizeof tok }, 0, epoch, ME, 1, 2, parts };
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_call_joined(&w, OCW_PROTOCOL_VERSION, &jd) == OCW_OK);
    feed(cs, q, buf, w.len);
}

static void roster(oca_callsig *cs, oca_queue *q, const ocw_call_part *parts, uint16_t n, uint32_t epoch) {
    ocw_call_roster ro = { CALL, epoch, n, (ocw_call_part *)parts };
    uint8_t buf[1024]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_call_roster(&w, OCW_PROTOCOL_VERSION, &ro) == OCW_OK);
    feed(cs, q, buf, w.len);
}

static void state(oca_callsig *cs, oca_queue *q, uint64_t call_id, int ended) {
    uint64_t parts[2] = { ME, BOB };
    ocw_call_state st = { call_id, ocw_slice_str("standup"), ME, 1, CH, CH + 1, 0, (uint8_t)ended, (uint16_t)(ended ? 0 : 2),
                         parts, 0, NULL, 0, 0, 0, { 0 } };
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_call_state(&w, OCW_PROTOCOL_VERSION, &st) == OCW_OK);
    feed(cs, q, buf, w.len);
}

/* A fresh callsig in the call, at time `t`. */
static void setup(oca_callsig *cs, oca_queue *q, uint64_t t) {
    oca_callsig_init(cs);
    cs->have_key = 1;
    memset(cs->pk, 0xA0, sizeof cs->pk);
    oca_callsig_set_media(cs, &FAKE, NULL);
    memset(g_sent, 0, sizeof g_sent);
    g_started = g_stopped = g_path_lost = 0;
    oca_callsig_tick(cs, t, fake_write, NULL, q);
    joined(cs, q, 2);
    drain(q);
    CHECK(cs->in_call && g_started == 1);
}

static void test_reconnect(void) {
    oca_callsig cs; oca_queue q; oca_queue_init(&q);

    /* The connection goes: media stops, the call is being got back into --
     * not left -- and nothing is sent while there is no connection. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    drain(&q);
    CHECK(!cs.in_call && g_stopped == 1);
    CHECK(g_ev[OCA_EV_CALL_REJOINING] == 1 && g_ev[OCA_EV_CALL_LEFT] == 0);
    oca_callsig_tick(&cs, 3000, NULL, NULL, &q);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 0);

    /* Signed in again, and the daemon still reports the call: one join for it,
     * and its CALL_JOINED is the way back in. */
    oca_callsig_authed(&cs, 4000);
    state(&cs, &q, CALL, 0);
    state(&cs, &q, CALL, 0);                 /* told twice, joined once */
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 1);
    joined(&cs, &q, 3);
    drain(&q);
    CHECK(cs.in_call && !cs.rj.on && g_started == 2 && g_ev[OCA_EV_CALL_JOINED] == 1);
    oca_callsig_destroy(&cs);

    /* The call ended meanwhile: given up, no join. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    oca_callsig_authed(&cs, 3000);
    state(&cs, &q, CALL, 1);
    drain(&q);
    CHECK(g_ev[OCA_EV_CALL_LOST] == 1 && !cs.rj.on && g_sent[OCW_MSG_CALL_JOIN] == 0);
    oca_callsig_destroy(&cs);

    /* Another call running is not the one being got back into, and changes
     * nothing: a call is its own, not its conversation's (CALLS.md §1). */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    oca_callsig_authed(&cs, 3000);
    state(&cs, &q, CALL + 1, 0);
    drain(&q);
    CHECK(g_ev[OCA_EV_CALL_LOST] == 0 && g_sent[OCW_MSG_CALL_JOIN] == 0 && cs.rj.on);
    oca_callsig_destroy(&cs);

    /* ...nor is an old one ending: that changes nothing. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    oca_callsig_authed(&cs, 3000);
    state(&cs, &q, CALL - 1, 1);
    drain(&q);
    CHECK(cs.rj.on && g_ev[OCA_EV_CALL_LOST] == 0);
    oca_callsig_destroy(&cs);

    /* Signed in, and the call never reported: over, given up at the wait. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    oca_callsig_authed(&cs, 3000);
    oca_callsig_tick(&cs, 3000 + OCA_CALLSIG_STATE_WAIT_MS - 1, fake_write, NULL, &q);
    CHECK(cs.rj.on);
    oca_callsig_tick(&cs, 3000 + OCA_CALLSIG_STATE_WAIT_MS, fake_write, NULL, &q);
    drain(&q);
    CHECK(!cs.rj.on && g_ev[OCA_EV_CALL_LOST] == 1);
    oca_callsig_destroy(&cs);

    /* No connection for an hour: still getting back in -- there is no overall
     * limit -- and in once it signs in and the call is there. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    for (uint64_t t = 2000; t <= 2000 + 3600000u; t += 60000u) oca_callsig_tick(&cs, t, NULL, NULL, &q);
    drain(&q);
    CHECK(cs.rj.on && g_ev[OCA_EV_CALL_LOST] == 0);
    oca_callsig_authed(&cs, 3700000);
    state(&cs, &q, CALL, 0);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 1);
    joined(&cs, &q, 3);
    CHECK(cs.in_call && !cs.rj.on);
    oca_callsig_destroy(&cs);

    /* The rejoin refused for another reason than a full call: given up. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    oca_callsig_authed(&cs, 3000);
    state(&cs, &q, CALL, 0);
    CHECK(oca_callsig_refused(&cs, &q, OCW_ERR_NOT_A_MEMBER) == 0);
    drain(&q);
    CHECK(!cs.rj.on && g_ev[OCA_EV_CALL_LOST] == 1);
    oca_callsig_destroy(&cs);

    /* Leaving while getting back in: left, and the call reported afterwards is
     * not joined. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    { oca_cmd c; memset(&c, 0, sizeof c); c.type = OCA_CMD_CALL_LEAVE; c.call_id = CALL;
      CHECK(oca_callsig_command(&cs, &c, NULL, NULL, fake_write, NULL, &q) == 0); }
    oca_callsig_authed(&cs, 3000);
    state(&cs, &q, CALL, 0);
    drain(&q);
    CHECK(!cs.rj.on && g_ev[OCA_EV_CALL_LEFT] == 1 && g_sent[OCW_MSG_CALL_JOIN] == 0);
    oca_callsig_destroy(&cs);

    /* Closing on purpose: a leave goes out, and nothing is got back into. */
    setup(&cs, &q, 1000);
    oca_callsig_quit(&cs, fake_write, NULL, &q);
    oca_callsig_lost(&cs, &q, 2000);
    drain(&q);
    CHECK(g_sent[OCW_MSG_CALL_LEAVE] == 1 && !cs.rj.on && g_ev[OCA_EV_CALL_LEFT] == 1);
    CHECK(g_ev[OCA_EV_CALL_REJOINING] == 0);
    oca_callsig_destroy(&cs);
    drain(&q);   /* what is still queued is the test's to free */
    oca_queue_destroy(&q);
}

static void test_in_session(void) {
    oca_callsig cs; oca_queue q; oca_queue_init(&q);

    /* A roster without this device but with this user on another: it moved
     * there. Out, and no rejoin. */
    setup(&cs, &q, 1000);
    { ocw_call_part parts[2] = { part(&cs, ME, 2, 0xEE), part(&cs, BOB, 1, 0xB0) };
      roster(&cs, &q, parts, 2, 3); }
    drain(&q);
    CHECK(!cs.in_call && !cs.rj.on && g_ev[OCA_EV_CALL_LEFT] == 1 && g_sent[OCW_MSG_CALL_JOIN] == 0);
    oca_callsig_destroy(&cs);

    /* A roster without this user at all: swept -- its path went. Straight back
     * in, on the connection it has. */
    setup(&cs, &q, 1000);
    { ocw_call_part parts[1] = { part(&cs, BOB, 1, 0xB0) };
      roster(&cs, &q, parts, 1, 3); }
    drain(&q);
    CHECK(g_ev[OCA_EV_CALL_REJOINING] == 1 && g_sent[OCW_MSG_CALL_JOIN] == 1 && g_stopped == 1);
    joined(&cs, &q, 4);
    CHECK(cs.in_call && !cs.rj.on);
    oca_callsig_destroy(&cs);

    /* The engine says its path is lost: back in for a fresh token, at once. */
    setup(&cs, &q, 1000);
    g_path_lost = 1;
    oca_callsig_tick(&cs, 2000, fake_write, NULL, &q);
    drain(&q);
    CHECK(g_ev[OCA_EV_CALL_REJOINING] == 1 && g_sent[OCW_MSG_CALL_JOIN] == 1 && g_stopped == 1);
    joined(&cs, &q, 3);
    CHECK(cs.in_call && g_started == 2 && !g_path_lost);
    oca_callsig_tick(&cs, 2100, fake_write, NULL, &q);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 1);    /* a fresh path is not lost */

    oca_callsig_destroy(&cs);
    drain(&q);   /* what is still queued is the test's to free */
    oca_queue_destroy(&q);
}

/* The backoff: a path that keeps failing is tried at 0, 1, 2, 4, 8, 16, 30
 * and 30 s apart, never given up; held for 30 s, the next loss starts afresh. A
 * full call is tried again on the same backoff, without a word to the person.
 * The camera comes back on if it was on. */
static void test_backoff(void) {
    oca_callsig cs; oca_queue q; oca_queue_init(&q);
    setup(&cs, &q, 1000);
    static const uint64_t gaps[] = { 0, 1000, 2000, 4000, 8000, 16000, 30000, 30000 };
    uint64_t t = 2000;
    for (int k = 0; k < 8; k++) {
        t += gaps[k];
        if (k == 0) { g_path_lost = 1; oca_callsig_tick(&cs, t, fake_write, NULL, &q); }
        else {
            oca_callsig_tick(&cs, t - 1, fake_write, NULL, &q);          /* not yet */
            CHECK(g_sent[OCW_MSG_CALL_JOIN] == k);
            oca_callsig_tick(&cs, t, fake_write, NULL, &q);              /* due */
        }
        CHECK(g_sent[OCW_MSG_CALL_JOIN] == k + 1);
        joined(&cs, &q, (uint32_t)(3 + k));                             /* in, briefly... */
        g_path_lost = 1; oca_callsig_tick(&cs, t, fake_write, NULL, &q); /* ...and lost again */
        CHECK(cs.rj.on);
    }
    drain(&q);
    CHECK(g_ev[OCA_EV_CALL_LOST] == 0 && g_ev[OCA_EV_CALL_REJOINING] >= 8);
    /* Back in and held 30 s: the next loss is tried at once. */
    t += 30000; oca_callsig_tick(&cs, t, fake_write, NULL, &q);
    joined(&cs, &q, 20);
    oca_callsig_tick(&cs, t + OCA_CALLSIG_BACKOFF_HELD_MS, fake_write, NULL, &q);
    int before = g_sent[OCW_MSG_CALL_JOIN];
    g_path_lost = 1; oca_callsig_tick(&cs, t + OCA_CALLSIG_BACKOFF_HELD_MS, fake_write, NULL, &q);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == before + 1);
    oca_callsig_destroy(&cs);

    /* The call full: tried again after the backoff, and the refusal kept from
     * the person; then in. */
    setup(&cs, &q, 1000);
    oca_callsig_lost(&cs, &q, 2000);
    oca_callsig_authed(&cs, 3000);
    state(&cs, &q, CALL, 0);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 1);
    CHECK(oca_callsig_refused(&cs, &q, OCW_ERR_CALL_FULL) == 1);
    drain(&q);
    CHECK(cs.rj.on && g_ev[OCA_EV_CALL_LOST] == 0);
    oca_callsig_tick(&cs, 3999, fake_write, NULL, &q);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 1);
    oca_callsig_tick(&cs, 4000, fake_write, NULL, &q);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 2);
    CHECK(oca_callsig_refused(&cs, &q, OCW_ERR_CALL_FULL) == 1);
    oca_callsig_tick(&cs, 6000, fake_write, NULL, &q);
    CHECK(g_sent[OCW_MSG_CALL_JOIN] == 3);
    joined(&cs, &q, 3);
    CHECK(cs.in_call && !cs.rj.on);
    oca_callsig_destroy(&cs);

    /* The camera on when lost: on again once back in, and the join says so. */
    setup(&cs, &q, 1000);
    { oca_cmd c; memset(&c, 0, sizeof c); c.type = OCA_CMD_CALL_CAMERA; c.call_id = CALL; c.op = 1;
      CHECK(oca_callsig_command(&cs, &c, NULL, NULL, fake_write, NULL, &q) == 0); }
    CHECK(g_sent[OCW_MSG_CALL_CAMERA] == 1);
    g_path_lost = 1; oca_callsig_tick(&cs, 2000, fake_write, NULL, &q);
    drain(&q);
    joined(&cs, &q, 3);
    CHECK(g_sent[OCW_MSG_CALL_CAMERA] == 2 && cs.cam_on);
    {
        int resumed = 0; oca_ev *e;
        while ((e = oca_queue_try_pop(&q)) != NULL) { if (e->type == OCA_EV_CALL_JOINED && e->op == 1) resumed = 1; oca_ev_free(e); }
        CHECK(resumed);
    }
    /* ...and turned off before a loss: it stays off. */
    { oca_cmd c; memset(&c, 0, sizeof c); c.type = OCA_CMD_CALL_CAMERA; c.call_id = CALL; c.op = 0;
      CHECK(oca_callsig_command(&cs, &c, NULL, NULL, fake_write, NULL, &q) == 0); }
    g_path_lost = 1; oca_callsig_tick(&cs, 40000, fake_write, NULL, &q);
    joined(&cs, &q, 4);
    CHECK(g_sent[OCW_MSG_CALL_CAMERA] == 3 && !cs.cam_on);
    {
        int resumed = 0; oca_ev *e;
        while ((e = oca_queue_try_pop(&q)) != NULL) { if (e->type == OCA_EV_CALL_JOINED && e->op == 1) resumed = 1; oca_ev_free(e); }
        CHECK(!resumed);
    }
    oca_callsig_destroy(&cs);
    drain(&q);
    oca_queue_destroy(&q);
}

/* CALL_STATE naming `n` sharers, in the order they began. */
static void state_sharing(oca_callsig *cs, oca_queue *q, uint64_t call_id, const uint64_t *who, int n) {
    uint64_t parts[3] = { ME, BOB, BOB + 1 };
    ocw_call_state st = { call_id, ocw_slice_str("standup"), ME, 1, CH, CH + 1, 0, 0, 3, parts, 0, NULL,
                         n ? who[n - 1] : 0, 0, (uint8_t)n, { 0 } };
    for (int i = 0; i < n; i++) st.sharers[i] = who[i];
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_call_state(&w, OCW_PROTOCOL_VERSION, &st) == OCW_OK);
    feed(cs, q, buf, w.len);
}

static void watch(oca_callsig *cs, oca_queue *q, uint64_t sharer) {
    oca_cmd *c = oca_cmd_new(OCA_CMD_CALL_SHARE_WATCH);
    c->call_id = CALL;
    if (sharer) c->uids[c->n_uids++] = sharer;
    (void)oca_callsig_command(cs, c, NULL, NULL, fake_write, NULL, q);
    oca_cmd_free(c);
}

/* Which share is shown (REQ-161): the newest that is not this device's; the
 * viewer's choice while that person shares, then the newest again; each
 * change told to the engine and to the relay once; and the engine told
 * whether this device's own share is listed. */
static void test_share_watch(void) {
    oca_callsig cs; oca_queue q; oca_queue_init(&q);
    setup(&cs, &q, 1000);
    g_shown = 0; g_shown_calls = 0; g_listed = 0;
    const uint64_t C = BOB + 1;
    uint64_t one[1] = { BOB }, two[2] = { BOB, C }, mine[3] = { BOB, C, ME };
    state_sharing(&cs, &q, CALL, one, 1);
    CHECK(g_shown == BOB && g_sent[OCW_MSG_CALL_SHARE_SUB] == 1 && !g_listed);
    state_sharing(&cs, &q, CALL, two, 2);                     /* the newest */
    CHECK(g_shown == C && g_sent[OCW_MSG_CALL_SHARE_SUB] == 2);
    watch(&cs, &q, BOB);                                      /* the viewer's choice */
    CHECK(g_shown == BOB && g_sent[OCW_MSG_CALL_SHARE_SUB] == 3);
    state_sharing(&cs, &q, CALL, mine, 3);                    /* this device shares too: listed, shown unchanged */
    CHECK(g_listed && g_shown == BOB && g_sent[OCW_MSG_CALL_SHARE_SUB] == 3);
    uint64_t without_bob[2] = { C, ME };
    state_sharing(&cs, &q, CALL, without_bob, 2);              /* BOB stopped: the newest that is not this device's */
    CHECK(g_shown == C && g_sent[OCW_MSG_CALL_SHARE_SUB] == 4);
    uint64_t only_me[1] = { ME };
    state_sharing(&cs, &q, CALL, only_me, 1);                  /* nobody else's to show */
    CHECK(g_shown == 0 && g_listed && g_sent[OCW_MSG_CALL_SHARE_SUB] == 5);
    state_sharing(&cs, &q, CALL, NULL, 0);
    CHECK(!g_listed && g_sent[OCW_MSG_CALL_SHARE_SUB] == 5);
    oca_callsig_destroy(&cs);
    drain(&q);
    oca_queue_destroy(&q);
}

/* A call's transcript (REQ-306, CALLS.md §8.5): the command goes out as
 * CALL_TRANSCRIBE; CALL_TRANSCRIPTION becomes the model's call.tr_*, for the
 * call this client is in only, and leaving forgets it. */
static void test_transcription(void) {
    oca_queue q; oca_queue_init(&q);
    oca_callsig cs;
    setup(&cs, &q, 1000);
    oca_model m; oca_model_init(&m);
    oca_ev *je = oca_ev_new(OCA_EV_CALL_JOINED);
    if (je && (je->call = calloc(1, sizeof *je->call))) { je->call->call_id = CALL; oca_model_apply(&m, je); }
    oca_ev_free(je);
    { oca_cmd c; memset(&c, 0, sizeof c); c.type = OCA_CMD_CALL_TRANSCRIBE; c.call_id = CALL; c.op = OCW_TRANSCRIBE_START;
      CHECK(oca_callsig_command(&cs, &c, NULL, NULL, fake_write, NULL, &q) == 0); }
    CHECK(g_sent[OCW_MSG_CALL_TRANSCRIBE] == 1);
    uint64_t who[2] = { ME, BOB };
    for (int other = 0; other < 2; other++) {
        ocw_call_transcription t = other ? (ocw_call_transcription){ CALL + 1, 0, 0, 0, who }
                                         : (ocw_call_transcription){ CALL, 1, ME, 2, who };
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_call_transcription(&w, OCW_PROTOCOL_VERSION, &t) == OCW_OK);
        feed(&cs, &q, buf, w.len);
        oca_ev *e;
        while ((e = oca_queue_try_pop(&q)) != NULL) { oca_model_apply(&m, e); oca_ev_free(e); }
        if (other) CHECK(m.call.tr_on == 1 && m.call.n_tr_consent == 2);      /* another call's: not this one's */
        else CHECK(m.call.tr_on == 1 && m.call.tr_by == ME && m.call.n_tr_consent == 2 && m.call.tr_consent[1] == BOB);
    }
    oca_ev *le = oca_ev_new(OCA_EV_CALL_LEFT);
    if (le) { le->call_id = CALL; oca_model_apply(&m, le); }
    oca_ev_free(le);
    CHECK(m.call.tr_on == 0 && m.call.n_tr_consent == 0);
    oca_model_free(&m);
    oca_callsig_destroy(&cs);
    drain(&q);
    oca_queue_destroy(&q);
}

int run_callsig_tests(void) {
    printf("test_callsig: getting back into a call -- after a reconnect, a sweep or a moved path; "
           "given up when the call is over, unreported or refused; a full call and a failing path tried again "
           "on a backoff with no overall limit; the camera restored; not after a leave, a quit or a move to another device\n");
    test_reconnect();
    test_in_session();
    test_transcription();
    test_backoff();
    test_share_watch();
    return failures;
}
