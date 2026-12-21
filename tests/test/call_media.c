/* Tests for the call's media pieces that need no network or device (docs/details/CALLS.md
 * §3): the jitter buffer against a simulated network in fixed scenarios --
 * steady, jittery, reordered, lossy, bursty, duplicated, silent between talk
 * spurts -- each with what it must come to exactly, and Opus at 16 kHz with
 * FEC, concealment and DTX. */
#include "check.h"
#include "ocm/codec.h"
#include "occ/jitter.h"
#include "occ/share.h"
#include "oca/callsig.h"
#include "ocui/call.h"
#include "ocv/media.h"
#include "ocx/hpke.h"

#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* A network, fixed: frames sent every 20 ms, each on the way `base` ms plus
 * delay[frame % n_delay]; the frames in `lost` never arrive; every `dup_every`th
 * arrives twice; frames in [gap_from, gap_to) are not sent at all (DTX). */
typedef struct {
    const char *name;
    int         n, base;
    const int  *delay;
    int         n_delay;
    const int  *lost;
    int         n_lost;
    int         dup_every;
    int         gap_from, gap_to;
} scenario;

typedef struct {
    int played, packet, fec, plc, none_mid;   /* none_mid: silence inside a talk spurt */
    int plc_mid;                              /* concealment before the stream's end */
    int sent;                                 /* distinct frames that arrived */
    int max_target;
    uint32_t dups;                            /* duplicates the buffer saw */
} sim_out;

static int is_lost(const scenario *sc, int f) {
    for (int i = 0; i < sc->n_lost; i++) if (sc->lost[i] == f) return 1;
    return 0;
}

/* Play one frame every 20 ms of simulated time and count what came out. */
static sim_out simulate(const scenario *sc) {
    typedef struct { uint32_t frame; int64_t at; int in; } pkt;
    pkt *p = calloc((size_t)sc->n * 2, sizeof *p);
    int np = 0, most = 0;
    sim_out o;
    memset(&o, 0, sizeof o);
    for (int f = 0; f < sc->n; f++) {
        if ((f >= sc->gap_from && f < sc->gap_to) || is_lost(sc, f)) continue;
        int d = sc->n_delay ? sc->delay[f % sc->n_delay] : 0;
        if (d > most) most = d;
        o.sent++;
        p[np++] = (pkt){ (uint32_t)f, (int64_t)f * 20 + sc->base + d, 0 };
        if (sc->dup_every && f % sc->dup_every == 0) p[np++] = (pkt){ (uint32_t)f, (int64_t)f * 20 + sc->base + d + 5, 0 };
    }
    occ_jitter *j = calloc(1, sizeof *j);
    occ_jb_init(j);
    uint8_t payload[3] = { 1, 2, 3 };
    int quiet = 1;
    int64_t stream_end = (int64_t)sc->n * 20 - 400, end = (int64_t)sc->n * 20 + sc->base + most + 600;
    for (int64_t t = 0; t < end; t += 20) {
        for (int i = 0; i < np; i++)
            if (!p[i].in && p[i].at <= t) { occ_jb_put(j, p[i].frame, payload, sizeof payload, p[i].at); p[i].in = 1; }
        const uint8_t *d; size_t len;
        int w = occ_jb_get(j, quiet, &d, &len);
        if (w == OCC_JB_PACKET) { o.packet++; quiet = 0; }
        else if (w == OCC_JB_FEC) { o.fec++; quiet = 0; }
        else if (w == OCC_JB_PLC) { o.plc++; if (t < stream_end) o.plc_mid++; }
        else { quiet = 1; if (o.packet > 0 && t < stream_end) o.none_mid++; }
        if (w != OCC_JB_NONE) o.played++;
        if (occ_jb_target_ms(j) > o.max_target) o.max_target = occ_jb_target_ms(j);
    }
    o.dups = j->dup;
    printf("  %s: %d packets, %d from FEC, %d concealed (%d mid-stream), %d silent mid-stream, target up to %d ms\n",
           sc->name, o.packet, o.fec, o.plc, o.plc_mid, o.none_mid, o.max_target);
    free(j);
    free(p);
    return o;
}

/* Delays that wander over 0-120 ms, so frames overtake each other. */
static const int wander[] = { 0, 120, 40, 100, 20, 80, 60, 10, 110, 30 };
/* Over 0-60 ms. */
static const int wobble[] = { 0, 60, 20, 40, 10, 50, 30 };
/* Over 0-20 ms. */
static const int jog[] = { 0, 20, 10, 5, 15 };
/* Over 0-900 ms: far past what the buffer may wait. */
static const int wild[] = { 0, 900, 300, 600, 100, 800 };

static void test_jitter(void) {
    /* A perfect network: every frame played from its own packet, once, and the
     * delay stays at the floor. */
    sim_out o = simulate(&(scenario){ "steady", 100, 30, NULL, 0, NULL, 0, 0, -1, -1 });
    CHECK(o.packet == 100 && o.fec == 0 && o.plc_mid == 0);
    CHECK(o.max_target == 40);

    /* Up to 120 ms of jitter, which also reorders: the target grows to cover it
     * -- the spread and a frame -- and, once it has, every frame plays from its
     * own packet. Before it has, a few came too late: four of 200. */
    o = simulate(&(scenario){ "jitter 0-120 ms", 200, 30, wander, 10, NULL, 0, 0, -1, -1 });
    CHECK(o.max_target == 140);
    CHECK(o.packet == 196 && o.fec == 3 && o.plc_mid == 1);

    /* Single losses, each with its successor through: every one rebuilt from
     * that successor's FEC, none concealed and no hole. */
    static const int singles[] = { 10, 25, 40, 56, 70, 85 };
    o = simulate(&(scenario){ "single losses", 100, 30, NULL, 0, singles, 6, 0, -1, -1 });
    CHECK(o.fec == 6 && o.plc_mid == 0 && o.packet == 94);
    CHECK(o.fec + o.plc_mid == 100 - o.packet);
    CHECK(o.none_mid == 0);                    /* no hole: every lost frame was filled */

    /* Two in a row: the first concealed, the second rebuilt from the next
     * packet's FEC, and no hole inside the stream. */
    static const int pairs[] = { 20, 21, 50, 51, 80, 81 };
    o = simulate(&(scenario){ "pairs lost", 120, 30, NULL, 0, pairs, 6, 0, -1, -1 });
    CHECK(o.packet == 114 && o.fec == 3 && o.plc_mid == 3 && o.none_mid == 0);

    /* The same with 0-60 ms of jitter: one packet more comes too late to play,
     * and 95% and more of the stream still plays. */
    o = simulate(&(scenario){ "pairs lost, jitter 0-60 ms", 120, 30, wobble, 7, pairs, 6, 0, -1, -1 });
    CHECK(o.packet == 113 && o.fec == 3 && o.plc_mid == 4 && o.none_mid == 1);
    CHECK(o.packet + o.fec + o.plc_mid >= 120 * 95 / 100);

    /* Bursts of five: concealed for three frames, then silence -- a gap that
     * long looks like the sender pausing -- and the stream starts again on the
     * next packet, every time. */
    static const int bursts[] = { 30, 31, 32, 33, 34, 70, 71, 72, 73, 74 };
    o = simulate(&(scenario){ "bursts of five", 120, 30, NULL, 0, bursts, 10, 0, -1, -1 });
    CHECK(o.plc_mid == 6 && o.none_mid == 4 && o.fec == 0);   /* three concealed, then two silent, each time */
    CHECK(o.packet == o.sent);                 /* everything that arrived was played */

    /* Duplicates change nothing heard. */
    o = simulate(&(scenario){ "every third twice", 100, 30, NULL, 0, NULL, 0, 3, -1, -1 });
    CHECK(o.packet == 100 && o.plc_mid == 0 && o.dups == 34);

    /* A silence between talk spurts (DTX sends nothing): the second spurt plays
     * in full rather than being thrown away as late. */
    o = simulate(&(scenario){ "a silence between spurts", 120, 30, jog, 5, NULL, 0, 0, 40, 80 });
    CHECK(o.packet == 80);

    /* The target never leaves its bounds, however bad the network. */
    o = simulate(&(scenario){ "jitter 0-900 ms", 100, 30, wild, 6, NULL, 0, 0, -1, -1 });
    CHECK(o.max_target == 240);
}

/* Opus at 16 kHz: a tone survives the round trip; a lost frame comes back from
 * the next packet's FEC or from concealment, at full length; silence is DTX. */
static void test_opus(void) {
    ocm_opusenc *enc = ocm_opusenc_open_voice(24);
    ocm_opusdec *dec = ocm_opusdec_open_rate(OCM_VOICE_RATE);
    CHECK(enc && dec);
    if (!enc || !dec) { ocm_opusenc_close(enc); ocm_opusdec_close(dec); return; }
    ocm_opusenc_set_loss(enc, 20);
    int16_t pcm[OCM_VOICE_FRAME], out[OCM_VOICE_FRAME];
    uint8_t pk[60][OCM_OPUS_MAX_PACKET];
    int len[60];
    for (int f = 0; f < 60; f++) {
        for (int i = 0; i < OCM_VOICE_FRAME; i++)
            pcm[i] = (int16_t)(8000.0 * sin(2 * M_PI * 440.0 * (f * OCM_VOICE_FRAME + i) / OCM_VOICE_RATE));
        len[f] = ocm_opusenc_encode_voice(enc, pcm, pk[f], sizeof pk[f]);
    }
    CHECK(len[10] > 2 && len[10] < 200);
    int ok = 1;
    double e_fec = 0, e_plc = 0;
    for (int f = 0; f < 60; f++) {
        int n;
        if (f == 40) n = ocm_opusdec_decode_frame(dec, pk[41], (size_t)len[41], 1, out, OCM_VOICE_FRAME);   /* lost: FEC */
        else if (f == 50) n = ocm_opusdec_decode_frame(dec, NULL, 0, 0, out, OCM_VOICE_FRAME);            /* lost: PLC */
        else n = ocm_opusdec_decode_frame(dec, pk[f], (size_t)len[f], 0, out, OCM_VOICE_FRAME);
        if (n != OCM_VOICE_FRAME) ok = 0;
        double e = 0;
        for (int i = 0; i < OCM_VOICE_FRAME; i++) e += (double)out[i] * out[i];
        if (f == 40) e_fec = sqrt(e / OCM_VOICE_FRAME);
        if (f == 50) e_plc = sqrt(e / OCM_VOICE_FRAME);
    }
    printf("  opus 16 kHz: FEC frame rms %.0f, concealed frame rms %.0f (tone rms 5657)\n", e_fec, e_plc);
    CHECK(ok);
    CHECK(e_fec > 2000 && e_plc > 1000);
    /* Silence: once DTX settles, the encoder says there is nothing worth sending. */
    memset(pcm, 0, sizeof pcm);
    int small = 0;
    for (int f = 0; f < 50; f++) { uint8_t b[OCM_OPUS_MAX_PACKET]; if (ocm_opusenc_encode_voice(enc, pcm, b, sizeof b) <= 2) small++; }
    CHECK(small > 30);
    ocm_opusenc_close(enc);
    ocm_opusdec_close(dec);
}

/* The terminal client in a call with another client (CALLS.md §5): two cores'
 * call signalling, one given its engine by the terminal's call module, the
 * other the engine alone. This test is the daemon between them: it hands each
 * the other's sealed key, and relays their packets. Each speaks a tone, and
 * each must hear the other's. */
enum { TC_TERM = 0, TC_OTHER = 1, TC_CALL = 77, TC_USER = 500 };   /* users 500 and 501 */
typedef struct {
    oca_callsig     cs;
    oca_queue       q;
    occ_call_engine *e;
    int             heard;                     /* frames of the other's voice */
    uint8_t         keys[2][512]; size_t nkey[2]; int n_keys;
    int             joins;
    double          ph;
} tc_side;
static tc_side g_tc[2];
static pthread_mutex_t g_tc_mu = PTHREAD_MUTEX_INITIALIZER;

static void tc_source(void *ctx, int16_t *pcm, int n) {
    tc_side *s = ctx;
    for (int i = 0; i < n; i++) { pcm[i] = (int16_t)(9000 * sin(s->ph)); s->ph += 2 * 3.14159265358979 * 440 / 16000; }
}
static void tc_sink(void *ctx, const int16_t *pcm, int n) {
    tc_side *s = ctx;
    int peak = 0;
    for (int i = 0; i < n; i++) if (pcm[i] > peak) peak = pcm[i];
    pthread_mutex_lock(&g_tc_mu);
    if (peak > 2000) s->heard++;
    pthread_mutex_unlock(&g_tc_mu);
}
static void *tc_open_on(tc_side *s) {
    occ_call_engine_opts o; memset(&o, 0, sizeof o);
    o.source = tc_source; o.sink = tc_sink; o.io_ctx = s;
    return s->e = occ_call_engine_new(&o);
}
/* What a core sends the daemon: its join, and its key sealed to each other. */
static int tc_write(void *ctx, const uint8_t *buf, size_t len) {
    tc_side *s = ctx;
    ocw_header h; ocw_rbuf p;
    if (ocw_parse_frame(buf, len, &h, &p) != OCW_OK) return -1;
    if (h.msg_type == OCW_MSG_CALL_JOIN) s->joins++;
    if (h.msg_type == OCW_MSG_CALL_KEY && s->n_keys < 2 && len <= sizeof s->keys[0]) { memcpy(s->keys[s->n_keys], buf, len); s->nkey[s->n_keys++] = len; }
    return 0;
}
static void tc_feed(tc_side *s, const uint8_t *buf, size_t len) {
    ocw_header h; ocw_rbuf p;
    CHECK(ocw_parse_frame(buf, len, &h, &p) == OCW_OK && oca_callsig_frame(&s->cs, h.msg_type, &p, "127.0.0.1", tc_write, s, &s->q) == 1);
}

/* The terminal's module, its tables on the core's signalling and an engine
 * with the test's sound in place of the devices. */
static oca_model g_tc_model;
static void *tc_open(void) { return tc_open_on(&g_tc[TC_TERM]); }
static const oca_model *tc_model(void *c) { (void)c; return &g_tc_model; }
static void tc_media(void *c, const occ_call_media *md, void *e) { (void)c; oca_callsig_set_media(&g_tc[TC_TERM].cs, md, e); }
static void tc_start(void *c, uint64_t f, const char *s, const uint64_t *w, int n) { (void)c; (void)f; (void)s; (void)w; (void)n; }
static void tc_join(void *c, uint64_t id) {
    (void)c;
    oca_cmd cmd; memset(&cmd, 0, sizeof cmd);
    cmd.type = OCA_CMD_CALL_JOIN; cmd.call_id = id;
    CHECK(oca_callsig_command(&g_tc[TC_TERM].cs, &cmd, NULL, "ws", tc_write, &g_tc[TC_TERM], &g_tc[TC_TERM].q) == 0);
}
static void tc_none(void *c, uint64_t id) { (void)c; (void)id; }

/* The daemon's relay, until `done` says so or packets enough for many seconds
 * of speech have passed: each packet's token says who sent it; a keep-alive is
 * answered to its sender. */
typedef struct { int rs; struct sockaddr_in at[2]; int known[2]; int held; int64_t until_ms; } tc_relay;
static int tc_heard_both(void) { return g_tc[0].heard >= 3 && g_tc[1].heard >= 3; }
static uint32_t g_tc_plis;
static int tc_plis_reach(void) {
    occ_call_stats st;
    occ_call_engine_stats(g_tc[TC_TERM].e, &st);
    return st.share_plis >= g_tc_plis;
}
/* The engines' clock, the media clock, in ms: held, it moves only as the relay
 * moves it, 10 ms a packet. */
static int64_t tc_ms(void) { return ocv_media_clock_us() / 1000; }
static int64_t g_tc_until;
static int tc_time_up(void) { return tc_ms() >= g_tc_until; }
static int tc_other_strokes(void) {
    occ_stroke sk[8]; uint64_t now;
    return occ_call_engine_strokes(g_tc[TC_OTHER].e, sk, 8, &now) > 0;
}
static void tc_relay_until(tc_relay *r, int (*done)(void)) {
    int over = 0;
    for (int n = 0; n < 4000 && !over && !(r->held && r->until_ms && tc_ms() >= r->until_ms); n++) {
        uint8_t in[1600], out[1600]; struct sockaddr_in from; socklen_t fl = sizeof from;
        ssize_t got = recvfrom(r->rs, in, sizeof in, 0, (struct sockaddr *)&from, &fl);
        if (got < 19) continue;
        int k = in[0] == 0x10 ? 0 : 1, to = got == 19 ? k : !k;
        r->at[k] = from; r->known[k] = 1;
        for (int i = 0; i < 8; i++) out[i] = (uint8_t)((uint64_t)(TC_USER + k) >> (56 - 8 * i));
        memcpy(out + 8, in + 16, (size_t)got - 16);    /* seq, stream, ciphertext */
        if (r->known[to]) sendto(r->rs, out, (size_t)got - 8, 0, (struct sockaddr *)&r->at[to], sizeof r->at[to]);
        if (r->held) ocv_media_clock_advance_us(10000);   /* held, time passes a step a packet */
        pthread_mutex_lock(&g_tc_mu);
        over = done();
        pthread_mutex_unlock(&g_tc_mu);
    }
}

static void test_terminal_in_a_call(void) {
    memset(g_tc, 0, sizeof g_tc);
    oca_model_init(&g_tc_model);
    snprintf(g_tc_model.capabilities, sizeof g_tc_model.capabilities, "%s", OCW_CAP_CALLS);
    int rs = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ra; memset(&ra, 0, sizeof ra);
    ra.sin_family = AF_INET; ra.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof ra;
    CHECK(rs >= 0 && bind(rs, (struct sockaddr *)&ra, sizeof ra) == 0 && getsockname(rs, (struct sockaddr *)&ra, &al) == 0);
    for (int k = 0; k < 2; k++) {
        oca_callsig_init(&g_tc[k].cs);
        oca_queue_init(&g_tc[k].q);
        CHECK(ocx_x25519_keypair(g_tc[k].cs.sk, g_tc[k].cs.pk) == 0);
        g_tc[k].cs.have_key = 1;
    }
    ocui_engine_ops ops = ocui_engine_occ;
    ops.open = tc_open;
    ocui_call term;
    const ocui_call_src src = { NULL, tc_model, tc_media, tc_start, tc_join, tc_none, tc_none };
    ocui_call_init(&term, &ops, &src);
    ocui_call_join(&term, TC_CALL);                    /* its engine is in the core, and the core has asked */
    CHECK(g_tc[TC_TERM].joins == 1 && g_tc[TC_TERM].e && g_tc[TC_TERM].cs.media == occ_call_engine_media());
    CHECK(tc_open_on(&g_tc[TC_OTHER]) != NULL);
    oca_callsig_set_media(&g_tc[TC_OTHER].cs, occ_call_engine_media(), g_tc[TC_OTHER].e);

    /* Both let in, then each the other's key, as the daemon passes them on. */
    ocw_call_part parts[2]; memset(parts, 0, sizeof parts);
    uint8_t tok[2][16], buf[2048]; ocw_wbuf w;
    for (int k = 0; k < 2; k++) {
        parts[k].user_id = (uint64_t)(TC_USER + k); parts[k].slot = (uint8_t)k;
        memcpy(parts[k].device_key, g_tc[k].cs.pk, OCW_CALL_DEVICE_KEY_LEN);
        memset(tok[k], 0x10 + k, sizeof tok[k]);
    }
    for (int k = 0; k < 2; k++) {
        ocw_call_joined jd = { TC_CALL, ntohs(ra.sin_port), { tok[k], sizeof tok[k] }, (uint8_t)k, 1, TC_USER, 1, 2, parts };
        ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_call_joined(&w, OCW_PROTOCOL_VERSION, &jd) == OCW_OK);
        tc_feed(&g_tc[k], buf, w.len);
    }
    for (int k = 0; k < 2; k++) {
        CHECK(g_tc[k].n_keys >= 1);
        for (int i = 0; i < g_tc[k].n_keys; i++) {
            ocw_header h; ocw_rbuf p; ocw_call_key ck; ocw_call_key_entry en[4];
            CHECK(ocw_parse_frame(g_tc[k].keys[i], g_tc[k].nkey[i], &h, &p) == OCW_OK && ocw_decode_call_key(&p, &ck, en, 4) == OCW_OK);
            for (int j = 0; j < ck.count; j++) {
                CHECK(en[j].recipient == (uint64_t)(TC_USER + !k));
                ocw_call_key_for kf = { TC_CALL, ck.epoch, (uint64_t)(TC_USER + k), en[j].sealed };
                ocw_wbuf_init(&w, buf, sizeof buf);
                CHECK(ocw_encode_call_key_for(&w, OCW_PROTOCOL_VERSION, &kf) == OCW_OK);
                tc_feed(&g_tc[!k], buf, w.len);
            }
        }
    }
    /* The relay, until both have heard the other. */
    tc_relay relay = { .rs = rs };
    tc_relay_until(&relay, tc_heard_both);
    CHECK(g_tc[TC_TERM].heard >= 3 && g_tc[TC_OTHER].heard >= 3);
    occ_call_stats st;
    occ_call_engine_stats(g_tc[TC_OTHER].e, &st);
    CHECK(st.n_peers == 1 && st.peers[0].user_id == TC_USER && st.peers[0].keyed);

    /* Another sharer to show: its next keyframe asked for at once, not after a
     * new viewer's wait for one, and the sharer gets the ask (CALLS.md §6.5). The terminal shares, listed by the
     * daemon, from a screen it cannot open, so nothing is captured. */
    const occ_call_media *md = occ_call_engine_media();
    ocv_media_clock_hold();                      /* from here the engines' time is the test's */
    relay.held = 1;
    md->sharing(g_tc[TC_TERM].e, 1);
    CHECK(occ_call_engine_share_start(g_tc[TC_TERM].e, "no such screen", 0, 0) == 0);
    int64_t t0 = tc_ms();
    relay.until_ms = t0 + 2000;                  /* past a viewer's own wait, so a missing ask shows */
    md->sharer(g_tc[TC_OTHER].e, TC_USER);
    g_tc_plis = 1;
    tc_relay_until(&relay, tc_plis_reach);
    CHECK(tc_ms() - t0 < OCC_SHARE_JOIN_MS);
    occ_call_engine_stats(g_tc[TC_OTHER].e, &st);
    CHECK(st.sharer == TC_USER && st.view_plis == 1);
    occ_call_engine_stats(g_tc[TC_TERM].e, &st);
    CHECK(st.share_plis == 1);
    /* The same sharer again asks nothing; nobody sharing asks nothing; the
     * sharer back again asks once more. */
    md->sharer(g_tc[TC_OTHER].e, TC_USER);
    occ_call_engine_stats(g_tc[TC_OTHER].e, &st);
    CHECK(st.sharer == TC_USER && st.view_plis == 1);
    md->sharer(g_tc[TC_OTHER].e, 0);
    occ_call_engine_stats(g_tc[TC_OTHER].e, &st);
    CHECK(st.sharer == 0 && st.view_plis == 0);                  /* each share's own count */
    t0 = tc_ms();
    relay.until_ms = t0 + 2000;
    md->sharer(g_tc[TC_OTHER].e, TC_USER);
    g_tc_plis = 2;
    tc_relay_until(&relay, tc_plis_reach);
    CHECK(tc_ms() - t0 < OCC_SHARE_JOIN_MS);
    occ_call_engine_stats(g_tc[TC_TERM].e, &st);
    CHECK(st.share_plis == 2);
    occ_call_engine_share_stop(g_tc[TC_TERM].e);

    /* Drawing on a share: a stroke is drawn on the share it was drawn for, and
     * on no other (CALLS.md §6.10). The terminal watches a third's share and
     * draws on it; the other watches a fourth's, and draws none of it. */
    enum { TC_THIRD = 999, TC_FOURTH = 888 };
    static const uint16_t sx[2] = { 100, 900 }, sy[2] = { 100, 900 };
    occ_stroke sk[8]; uint64_t sk_now;
    md->sharer(g_tc[TC_TERM].e, TC_THIRD);
    md->sharer(g_tc[TC_OTHER].e, TC_FOURTH);
    CHECK(occ_call_engine_stroke_send(g_tc[TC_TERM].e, 1, 2, sx, sy, 2) == 0);
    CHECK(occ_call_engine_strokes(g_tc[TC_TERM].e, sk, 8, &sk_now) == 1);     /* kept where it was drawn */
    g_tc_until = tc_ms() + 300;                    /* 30 packets' worth of the held clock */
    relay.until_ms = g_tc_until + 2000;
    tc_relay_until(&relay, tc_time_up);
    CHECK(occ_call_engine_strokes(g_tc[TC_OTHER].e, sk, 8, &sk_now) == 0);
    /* Watching that share, the next stroke on it is drawn. */
    md->sharer(g_tc[TC_OTHER].e, TC_THIRD);
    CHECK(occ_call_engine_stroke_send(g_tc[TC_TERM].e, 2, 2, sx, sy, 2) == 0);
    relay.until_ms = tc_ms() + 2000;
    tc_relay_until(&relay, tc_other_strokes);
    CHECK(occ_call_engine_strokes(g_tc[TC_OTHER].e, sk, 8, &sk_now) == 1 && sk[0].user == TC_USER);
    /* Another share again: what was drawn on that one is gone from view. */
    md->sharer(g_tc[TC_OTHER].e, TC_FOURTH);
    CHECK(occ_call_engine_strokes(g_tc[TC_OTHER].e, sk, 8, &sk_now) == 0);
    /* Let go of: the terminal's engine is out of its core, which stops it. */
    ocui_call_drop(&term);
    CHECK(g_tc[TC_TERM].cs.media == NULL);
    oca_callsig_set_media(&g_tc[TC_OTHER].cs, NULL, NULL);
    occ_call_engine_free(g_tc[TC_OTHER].e);
    ocv_media_clock_advance_us(0);               /* the system's clock again: nothing reads it now */
    for (int k = 0; k < 2; k++) {
        oca_ev *e;
        while ((e = oca_queue_try_pop(&g_tc[k].q)) != NULL) oca_ev_free(e);
        oca_callsig_destroy(&g_tc[k].cs);
        oca_queue_destroy(&g_tc[k].q);
    }
    close(rs);
    oca_model_free(&g_tc_model);
}

int run_call_media_tests(void) {
    printf("test_call_media: the jitter buffer on a simulated network in fixed scenarios (steady, 0-120 ms jitter, single and paired losses, bursts, duplicates, DTX gaps, bounds); Opus 16 kHz FEC, concealment and DTX\n");
    test_jitter();
    test_opus();
    test_terminal_in_a_call();
    return failures;
}
