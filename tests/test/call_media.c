/* Tests for the call's media pieces that need no network or device (docs/details/CALLS.md
 * §3): the jitter buffer against a simulated network in fixed scenarios --
 * steady, jittery, reordered, lossy, bursty, duplicated, silent between talk
 * spurts -- each with what it must come to exactly, and Opus at 16 kHz with
 * FEC, concealment and DTX. */
#include "check.h"
#include "ocm/codec.h"
#include "occ/jitter.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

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

int run_call_media_tests(void) {
    printf("test_call_media: the jitter buffer on a simulated network in fixed scenarios (steady, 0-120 ms jitter, single and paired losses, bursts, duplicates, DTX gaps, bounds); Opus 16 kHz FEC, concealment and DTX\n");
    test_jitter();
    test_opus();
    return failures;
}
