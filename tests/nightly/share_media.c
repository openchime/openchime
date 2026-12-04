/* Tests for screen sharing's packet logic (REQ-161, docs/details/CALLS.md §6.4-§6.6), with no
 * network or device: a sharer and a viewer joined by a simulated network that
 * loses, delays, reorders and duplicates in fixed patterns, named per case. Fragmenting and reassembling; NACKs
 * recovering lost fragments and whole lost frames; a PLI bringing a keyframe when
 * a frame cannot be recovered and for a late joiner; the rate following the
 * viewers' reports; the size stepping down and back; malformed fragments refused;
 * and the synthetic screen and camera through VP9 and back, on the held media
 * clock with one encoder thread. */
#include "check.h"
#include "ocv/capture.h"
#include "ocm/codec.h"
#include "occ/share.h"

#include <stdlib.h>
#include <string.h>

/* A tiny deterministic generator for frame sizes, so a failure repeats. */
static uint32_t rng_state;
static uint32_t rnd(void) { rng_state = rng_state * 1664525u + 1013904223u; return rng_state >> 8; }

#define VIEWER 77u
#define SHARER 55u

/* ---- the simulated network ------------------------------------------------------ */

/* What the network does to the packets: a fixed pattern, so a case loses,
 * repeats and delays the same packets on every run. Packets are counted from 1
 * each way. */
typedef struct {
    const char *name;
    int lose_every, lose_run;     /* to the viewer: the last `lose_run` (1 when 0) of every `lose_every` lost */
    int lose_ctl_every;           /* to the sharer: every this many lost */
    int dup_every;                /* to the viewer: every this many arrive twice */
    int late_every, late_ms;      /* to the viewer: every this many arrive this much later, so out of order */
} net_pattern;

typedef struct { int64_t at; int to_rx; uint16_t len; uint8_t d[OCC_SHARE_MAX_PT]; } flight;

typedef struct {
    flight *fl;
    int     n, cap;
    int64_t now;
    net_pattern net;
    int     drop_nacks;               /* the sharer never hears a NACK */
    int     drop_frame;               /* the first sending of this frame is lost (-1 none) */
    int     drop_frame_all;           /* ...and its resends too */
    int     first_send;               /* occ_share_tx_frame is sending, not a resend */
    int     viewer_on;                /* the viewer is there */
    occ_share_tx tx;
    occ_share_rx rx;
    uint32_t sent_len[4096];
    int      sent_key[4096];
    uint32_t pkts_to_rx, pkts_to_tx;
} sim;

static void queue(sim *s, int to_rx, const uint8_t *pt, size_t len, int late_ms) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 1024;
        s->fl = realloc(s->fl, (size_t)s->cap * sizeof *s->fl);
    }
    flight *f = &s->fl[s->n++];
    f->at = s->now + 5 + late_ms;
    f->to_rx = to_rx;
    f->len = (uint16_t)len;
    memcpy(f->d, pt, len);
}

static void send_net(sim *s, int to_rx, const uint8_t *pt, size_t len) {
    const net_pattern *p = &s->net;
    uint32_t k = to_rx ? ++s->pkts_to_rx : ++s->pkts_to_tx;
    if (to_rx && p->lose_every) {
        uint32_t run = (uint32_t)(p->lose_run ? p->lose_run : 1);
        if ((k - 1) % (uint32_t)p->lose_every >= (uint32_t)p->lose_every - run) return;
    }
    if (!to_rx && p->lose_ctl_every && k % (uint32_t)p->lose_ctl_every == 0) return;
    int late = to_rx && p->late_every && k % (uint32_t)p->late_every == 0 ? p->late_ms : 0;
    queue(s, to_rx, pt, len, late);
    if (to_rx && p->dup_every && k % (uint32_t)p->dup_every == 0) queue(s, to_rx, pt, len, late);
}

static void emit_tx(void *ctx, const uint8_t *pt, size_t len) {
    sim *s = ctx;
    if (s->drop_frame >= 0 && pt[0] == OCC_CALLPKT_VIDEO && (s->first_send || s->drop_frame_all)) {
        uint32_t fr = ((uint32_t)pt[1] << 24) | ((uint32_t)pt[2] << 16) | ((uint32_t)pt[3] << 8) | pt[4];
        if ((int)fr == s->drop_frame) return;
    }
    send_net(s, 1, pt, len);
}

static void emit_rx(void *ctx, const uint8_t *pt, size_t len) {
    sim *s = ctx;
    if (s->drop_nacks && len > 9 && pt[9] == OCC_SHARE_NACK) return;
    send_net(s, 0, pt, len);
}

static void deliver(sim *s) {
    for (int i = 0; i < s->n; ) {
        if (s->fl[i].at > s->now) { i++; continue; }
        flight f = s->fl[i];
        s->fl[i] = s->fl[--s->n];
        if (f.to_rx) { if (s->viewer_on) occ_share_rx_put(&s->rx, f.d + 1, f.len - 1u, s->now); }
        else occ_share_tx_control(&s->tx, VIEWER, f.d + 1, f.len - 1u, s->now, emit_tx, s);
    }
}

static void sim_init(sim *s, uint32_t seed) {
    memset(s, 0, sizeof *s);
    rng_state = seed;
    s->drop_frame = -1;
    s->viewer_on = 1;
    CHECK(occ_share_tx_init(&s->tx, SHARER) == 0);
    occ_share_tx_restart(&s->tx, 0);
    occ_share_rx_init(&s->rx, SHARER);
}

static void sim_free(sim *s) {
    occ_share_tx_free(&s->tx);
    occ_share_rx_free(&s->rx);
    free(s->fl);
}

/* The bytes of frame `f`: its number in the first four, then a pattern of it. */
static void blob(uint32_t f, uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(f * 31u + i * 7u);
    if (n >= 4) { b[0] = (uint8_t)(f >> 24); b[1] = (uint8_t)(f >> 16); b[2] = (uint8_t)(f >> 8); b[3] = (uint8_t)f; }
}

typedef struct { int got, bad, order, after_skip_not_key; uint32_t last; int have_last; int64_t first_at; } seen;

/* Take every frame the viewer can decode, checking each is what was sent. */
static void drain(sim *s, seen *v) {
    const uint8_t *d; size_t len; int key, w, h; uint32_t fr;
    while (occ_share_rx_next(&s->rx, &d, &len, &key, &w, &h, &fr)) {
        static uint8_t want[1 << 20];
        if (fr >= 4096 || len != s->sent_len[fr] || key != s->sent_key[fr] || w != 1280 || h != 720) { v->bad++; continue; }
        blob(fr, want, len);
        if (memcmp(d, want, len) != 0) v->bad++;
        if (v->have_last && fr <= v->last) v->order++;
        if (v->have_last && fr != v->last + 1 && !key) v->after_skip_not_key++;
        if (!v->have_last) v->first_at = s->now;
        v->last = fr; v->have_last = 1;
        v->got++;
    }
}

/* Run `frames` frames at 15 fps, a keyframe when the sharer's rules want one and
 * otherwise deltas of `size` bytes (keyframes 5×), with the viewer polling every
 * 5 ms. */
static void run(sim *s, int frames, size_t size, seen *v) {
    static uint8_t buf[1 << 20];
    memset(v, 0, sizeof *v);
    int64_t next = s->now;
    int sent = 0;
    while (sent < frames || s->n) {
        if (sent < frames && s->now >= next) {
            int key = occ_share_tx_want_keyframe(&s->tx, s->now);
            size_t n = key ? size * 5 : size + (rnd() % 100);
            uint32_t fr = s->tx.next_frame;
            blob(fr, buf, n);
            s->sent_len[fr] = (uint32_t)n;
            s->sent_key[fr] = key;
            s->first_send = 1;
            CHECK(occ_share_tx_frame(&s->tx, buf, n, key, 1280, 720, s->now, emit_tx, s) == 0);
            s->first_send = 0;
            sent++;
            next += 66;
        }
        deliver(s);
        if (s->viewer_on) {
            occ_share_rx_poll(&s->rx, s->now, emit_rx, s);
            drain(s, v);
        }
        s->now += 5;
        if (s->now > 600000) break;
    }
}

static void test_fragments_clean(void) {
    sim s; sim_init(&s, 1);
    seen v;
    run(&s, 100, 5000, &v);
    CHECK(v.got == 100 && v.bad == 0 && v.order == 0);
    CHECK(s.tx.keyframes == 1 && s.rx.nacks == 0 && s.rx.plis == 0);
    /* Edge sizes: one byte, exactly a fragment, a fragment and one. */
    static const size_t sizes[] = { 1, OCC_SHARE_FRAG, OCC_SHARE_FRAG + 1, 3 * OCC_SHARE_FRAG };
    for (int i = 0; i < 4; i++) {
        uint8_t b[4 * OCC_SHARE_FRAG];
        uint32_t fr = s.tx.next_frame;
        blob(fr, b, sizes[i]);
        s.sent_len[fr] = (uint32_t)sizes[i]; s.sent_key[fr] = 0;
        CHECK(occ_share_tx_frame(&s.tx, b, sizes[i], 0, 1280, 720, s.now, emit_tx, &s) == 0);
        s.now += 20; deliver(&s);
        seen w = v; drain(&s, &w);
        CHECK(w.got == v.got + 1 && w.bad == 0);
        v = w;
    }
    /* Too large to send: refused, and a keyframe wanted after it. */
    size_t big = (size_t)(OCC_SHARE_MAX_FRAGS + 1) * OCC_SHARE_FRAG;
    uint8_t *b = calloc(1, big);
    s.tx.key_wanted = 0;
    CHECK(occ_share_tx_frame(&s.tx, b, big, 0, 1280, 720, s.now, emit_tx, &s) == -1 && s.tx.key_wanted);
    free(b);
    sim_free(&s);
}

/* A loss pattern and what a share of 60 frames of about 8 kB (eight fragments
 * each) through it comes to: frames shown, NACKs sent, fragments resent,
 * keyframes asked for, frames given up, duplicates seen. */
typedef struct {
    net_pattern net;
    int got;
    uint32_t nacks, resent, plis, skipped, dups;
} loss_case;

static const loss_case loss_cases[] = {
    { { "a fragment in twenty lost", 20, 0, 0, 0, 0, 0 },                      60, 26, 26, 0, 0, 0 },
    { { "three fragments in a row lost, every sixty", 60, 3, 0, 0, 0, 0 },     60, 10, 24, 0, 0, 0 },
    { { "one in twenty lost each way", 20, 0, 20, 0, 0, 0 },                   60, 27, 26, 0, 0, 0 },
    { { "one in twenty lost each way, one in fifty twice, every seventh 30 ms late",
        20, 0, 20, 50, 7, 30 },                                                60, 27, 26, 0, 0, 5 },
};

static void test_loss_recovered(void) {
    for (size_t i = 0; i < sizeof loss_cases / sizeof loss_cases[0]; i++) {
        const loss_case *c = &loss_cases[i];
        sim s; sim_init(&s, 7);
        s.net = c->net;
        seen v;
        run(&s, 60, 8000, &v);
        printf("  %s: %d/60 frames, %u NACKs, %u fragments resent, %u PLIs, %u given up, %u duplicates\n",
               c->net.name, v.got, s.rx.nacks, s.tx.resent, s.rx.plis, s.rx.skipped, s.rx.dups);
        CHECK(v.bad == 0 && v.order == 0 && v.after_skip_not_key == 0);
        CHECK(v.got == c->got);
        CHECK(s.rx.nacks == c->nacks && s.tx.resent == c->resent);
        CHECK(s.rx.plis == c->plis && s.rx.skipped == c->skipped && s.rx.dups == c->dups);
        sim_free(&s);
    }
}

static void test_whole_frame_lost(void) {
    /* Every fragment of frame 10 lost the first time: the viewer sees the gap
     * when frame 11 arrives and asks for the whole frame. */
    sim s; sim_init(&s, 3);
    s.drop_frame = 10;
    seen v;
    run(&s, 30, 3000, &v);
    CHECK(v.got == 30 && v.bad == 0 && s.rx.skipped == 0 && s.tx.resent > 0);
    sim_free(&s);
}

static void test_pli_when_unrecoverable(void) {
    /* Frame 5 never gets through and NACKs are lost: the viewer gives it up and
     * asks for a keyframe, which the sharer sends; what follows decodes. */
    sim s; sim_init(&s, 4);
    s.drop_frame = 5; s.drop_frame_all = 1; s.drop_nacks = 1;
    seen v;
    run(&s, 60, 3000, &v);
    CHECK(s.rx.plis >= 1 && s.tx.plis >= 1 && s.tx.keyframes >= 2);
    CHECK(s.rx.skipped >= 1 && v.bad == 0 && v.after_skip_not_key == 0);
    CHECK(v.have_last && v.last == 59);         /* back in step by the end */
    sim_free(&s);
}

static void test_first_keyframe_lost(void) {
    /* The share's first keyframe lost whole on the way, and every resend of it:
     * a viewer cannot show a delta without it, so it asks for a keyframe,
     * gets one, and from there shows ten frames and more in a row, each what was
     * sent. On the simulated clock the picture starts once the sharer may send
     * another keyframe (one a second at most) and the request is in. */
    sim s; sim_init(&s, 6);
    s.drop_frame = 0; s.drop_frame_all = 1;
    seen v;
    run(&s, 60, 3000, &v);
    CHECK(s.rx.plis >= 1 && s.tx.plis >= 1 && s.tx.keyframes >= 2);
    CHECK(v.bad == 0 && v.order == 0 && v.after_skip_not_key == 0);
    CHECK(v.got >= 10 && v.have_last && v.last == 59);
    CHECK(v.first_at <= OCC_SHARE_KEY_MIN_MS + OCC_SHARE_PLI_MS);
    sim_free(&s);
}

static void test_late_joiner(void) {
    /* The viewer arrives after 3 seconds of deltas: its first poll asks for a
     * keyframe, and it is watching within a second and a half. */
    sim s; sim_init(&s, 5);
    s.viewer_on = 0;
    seen v;
    run(&s, 45, 2000, &v);
    CHECK(v.got == 0 && s.tx.keyframes == 1);
    s.viewer_on = 1;
    int64_t joined = s.now;
    run(&s, 45, 2000, &v);
    CHECK(s.rx.plis >= 1 && s.tx.keyframes == 2);
    CHECK(v.got > 0 && v.first_at - joined <= 1500 && v.bad == 0);
    sim_free(&s);
}

static void test_rate_control(void) {
    occ_share_tx t;
    CHECK(occ_share_tx_init(&t, SHARER) == 0);
    occ_share_tx_restart(&t, 0);
    uint8_t pkt[OCC_SHARE_CTL_MAX];
    int64_t now = 0;
    CHECK(occ_share_tx_kbps(&t, now) == OCC_SHARE_KBPS_START);
    /* Clean reports: a tenth more a second, up to the ceiling. */
    int k1 = occ_share_tx_kbps(&t, now += 1000);
    CHECK(k1 > OCC_SHARE_KBPS_START && k1 <= OCC_SHARE_KBPS_START * 11 / 10 + 1);
    for (int i = 0; i < 30; i++) occ_share_tx_kbps(&t, now += 1000);
    CHECK(occ_share_tx_kbps(&t, now) == OCC_SHARE_KBPS_MAX);
    /* One viewer losing 10%: halved, and not again within the second. */
    size_t n = occ_share_ctl_report(pkt, OCC_CALLPKT_VIDEO, SHARER, 100, 2000);
    occ_share_tx_control(&t, VIEWER, pkt + 1, n - 1, now += 10, NULL, NULL);
    CHECK(t.kbps == OCC_SHARE_KBPS_MAX / 2 && t.reports == 1);
    occ_share_tx_control(&t, VIEWER, pkt + 1, n - 1, now += 400, NULL, NULL);
    CHECK(t.kbps == OCC_SHARE_KBPS_MAX / 2);
    /* Down to the floor, never below. */
    for (int i = 0; i < 20; i++) occ_share_tx_control(&t, VIEWER, pkt + 1, n - 1, now += 1000, NULL, NULL);
    CHECK(t.kbps == OCC_SHARE_KBPS_MIN);
    /* 3% holds growth; a report for someone else is not ours. */
    n = occ_share_ctl_report(pkt, OCC_CALLPKT_VIDEO, SHARER, 30, 100);
    occ_share_tx_control(&t, VIEWER, pkt + 1, n - 1, now += 1000, NULL, NULL);
    CHECK(occ_share_tx_kbps(&t, now + 500) == OCC_SHARE_KBPS_MIN);
    n = occ_share_ctl_report(pkt, OCC_CALLPKT_VIDEO, 999, 900, 100);
    occ_share_tx_control(&t, VIEWER, pkt + 1, n - 1, now += 1000, NULL, NULL);
    CHECK(occ_share_tx_kbps(&t, now) > OCC_SHARE_KBPS_MIN);
    /* Keyframes: on request once a second at most, and every ten seconds. */
    t.key_at_ms = now; t.have_key = 1; t.key_wanted = 0;
    CHECK(!occ_share_tx_want_keyframe(&t, now + 500));
    n = occ_share_ctl_pli(pkt, OCC_CALLPKT_VIDEO, SHARER);
    occ_share_tx_control(&t, VIEWER, pkt + 1, n - 1, now + 500, NULL, NULL);
    CHECK(!occ_share_tx_want_keyframe(&t, now + 900) && occ_share_tx_want_keyframe(&t, now + 1000));
    t.key_wanted = 0;
    CHECK(!occ_share_tx_want_keyframe(&t, now + 9999) && occ_share_tx_want_keyframe(&t, now + 10000));
    occ_share_tx_free(&t);
}

static void test_size_and_hash(void) {
    int small = 0, w, h;
    occ_share_pick_size(1920, 1080, 2000, &small, &w, &h);
    CHECK(!small && w == 1920 && h == 1080);
    occ_share_pick_size(1920, 1080, 800, &small, &w, &h);    /* between: stays */
    CHECK(!small && w == 1920);
    occ_share_pick_size(1920, 1200, 500, &small, &w, &h);
    CHECK(small && w == 1152 && h == 720);
    occ_share_pick_size(1920, 1080, 900, &small, &w, &h);    /* between: stays small */
    CHECK(small && w == 1280 && h == 720);
    occ_share_pick_size(1920, 1080, 1100, &small, &w, &h);
    CHECK(!small && w == 1920);
    occ_share_pick_size(1000, 600, 200, &small, &w, &h);     /* already small enough */
    CHECK(small && w == 1000 && h == 600);

    ocm_frame a, b;
    CHECK(ocv_frame_alloc(&a, 64, 32) == 0 && ocv_frame_alloc(&b, 64, 32) == 0);
    ocv_i420_fill(&a, 100, 128, 128);
    ocv_i420_fill(&b, 100, 128, 128);
    uint64_t ha = occ_share_frame_hash((const uint8_t *const *)a.plane, a.stride, a.width, a.height);
    CHECK(ha == occ_share_frame_hash((const uint8_t *const *)b.plane, b.stride, b.width, b.height));
    b.plane[0][33 * 1 + 5] = 101;
    CHECK(ha != occ_share_frame_hash((const uint8_t *const *)b.plane, b.stride, b.width, b.height));
    ocv_frame_free(&a); ocv_frame_free(&b);
}

/* A fragment's header, after the type byte. */
static void hdr(uint8_t *p, uint32_t frame, int frag, int nfrags, int key, int w, int h) {
    p[0] = (uint8_t)(frame >> 24); p[1] = (uint8_t)(frame >> 16); p[2] = (uint8_t)(frame >> 8); p[3] = (uint8_t)frame;
    p[4] = (uint8_t)(frag >> 8); p[5] = (uint8_t)frag;
    p[6] = (uint8_t)(nfrags >> 8); p[7] = (uint8_t)nfrags;
    p[8] = (uint8_t)key;
    p[9] = (uint8_t)(w >> 8); p[10] = (uint8_t)w;
    p[11] = (uint8_t)(h >> 8); p[12] = (uint8_t)h;
}

static void test_malformed(void) {
    occ_share_rx r; occ_share_rx_init(&r, SHARER);
    uint8_t p[OCC_SHARE_MAX_PT];
    memset(p, 0, sizeof p);
    /* frame 0, frag 0 of 2, key, 1280x720, a full fragment: fine. */
    hdr(p, 0, 0, 2, 1, 1280, 720);
    CHECK(occ_share_rx_put(&r, p, 13 + OCC_SHARE_FRAG, 0) == 0);
    CHECK(occ_share_rx_put(&r, p, 13 + 10, 0) == -1);                  /* a short middle fragment */
    CHECK(occ_share_rx_put(&r, p, 13, 0) == -1);                       /* no bytes at all */
    hdr(p, 0, 0, 0, 1, 1280, 720);
    CHECK(occ_share_rx_put(&r, p, 13 + 10, 0) == -1);                  /* nfrags 0 */
    hdr(p, 0, 3, 2, 1, 1280, 720);
    CHECK(occ_share_rx_put(&r, p, 13 + 10, 0) == -1);                  /* frag past the end */
    hdr(p, 0, 1, 2, 1, 1281, 720);
    CHECK(occ_share_rx_put(&r, p, 13 + 10, 0) == -1);                  /* odd width */
    hdr(p, 0, 1, 2, 1, 1296, 720);
    CHECK(occ_share_rx_put(&r, p, 13 + 10, 0) == -1);                  /* not the size frame 0 said */
    hdr(p, 0, 1, 2, 1, 1280, 720);
    CHECK(occ_share_rx_put(&r, p, 13 + 10, 0) == 0);                   /* the last fragment */
    const uint8_t *d; size_t len; int key, w, h; uint32_t fr;
    CHECK(occ_share_rx_next(&r, &d, &len, &key, &w, &h, &fr) == 1);
    CHECK(len == OCC_SHARE_FRAG + 10 && key && w == 1280 && h == 720 && fr == 0);
    /* A control packet cut short does nothing. */
    occ_share_tx t; CHECK(occ_share_tx_init(&t, SHARER) == 0);
    uint8_t c[OCC_SHARE_CTL_MAX];
    uint16_t frags[2] = { 1, 2 };
    size_t n = occ_share_ctl_nack(c, OCC_CALLPKT_VIDEO, SHARER, 0, frags, 2);
    occ_share_tx_control(&t, VIEWER, c + 1, n - 3, 0, NULL, NULL);
    CHECK(t.nacks == 0);
    occ_share_tx_free(&t);
    occ_share_rx_free(&r);
}

/* ---- the synthetic screen through VP9 and a lossy network ----------------------- */

typedef struct { sim *s; int w, h; } venc;

static void on_vpacket(void *ctx, const ocm_packet *p) {
    venc *v = ctx;
    CHECK(occ_share_tx_frame(&v->s->tx, p->data, p->len, p->keyframe, v->w, v->h, v->s->now, emit_tx, v->s) == 0);
}

static void test_vp9_through_loss(void) {
    sim s; sim_init(&s, 11);
    s.net = (net_pattern){ "one in thirty-three lost, every fifth 20 ms late", 33, 0, 0, 0, 5, 20 };
    const ocv_capture_backend *b = &ocv_capture_synthetic_screen;
    int err = 0;
    void *cap = b->open("screen:synthetic", 1280, 800, 15, &err);
    CHECK(cap != NULL && b->start(cap) == OCV_CAP_OK);
    ocm_vp9enc *enc = ocm_vp9enc_open_share(1280, 800, 1500);
    ocm_vp9dec *dec = ocm_vp9dec_open();
    CHECK(enc && dec);
    venc ve = { &s, 1280, 800 };
    int decoded = 0, bad = 0, last = -1, rising = 1, errors = 0;
    for (int i = 0; i < 10 && cap && enc && dec; i++) {
        ocm_frame f;
        if (i) ocv_media_clock_advance_us(200000);    /* the screen changes five times a second */
        if (b->next(cap, &f, 0) != 1) { CHECK(0); break; }
        f.pts_us = s.now * 1000;
        int key = occ_share_tx_want_keyframe(&s.tx, s.now);
        CHECK(ocm_vp9enc_encode(enc, &f, key, on_vpacket, &ve) == 0);
        for (int k = 0; k < 40; k++) {                 /* 200 ms of network per frame */
            deliver(&s);
            occ_share_rx_poll(&s.rx, s.now, emit_rx, &s);
            const uint8_t *d; size_t len; int kf, w, h; uint32_t fr;
            while (occ_share_rx_next(&s.rx, &d, &len, &kf, &w, &h, &fr)) {
                ocm_frame out;
                int rc = ocm_vp9dec_decode(dec, d, len, 0, &out);
                if (rc < 0) { errors++; occ_share_rx_need_key(&s.rx); break; }
                if (rc == 1) continue;
                decoded++;
                if (out.width != 1280 || out.height != 800) bad++;
                int n = ocv_capture_synthetic_frame_number(&out);
                if (n < 0) bad++;
                if (n <= last) rising = 0;
                last = n;
            }
            s.now += 5;
        }
    }
    printf("  VP9 1280x800, %s: %d/10 decoded, %u keyframes, %u NACKs, %u resent\n",
           s.net.name, decoded, s.tx.keyframes, s.rx.nacks, s.tx.resent);
    CHECK(decoded == 10 && bad == 0 && rising && errors == 0);
    CHECK(s.rx.nacks == 3 && s.tx.resent == 3);              /* each lost fragment asked for and resent */
    ocm_vp9enc_close(enc);
    ocm_vp9dec_close(dec);
    if (cap) b->close(cap);
    sim_free(&s);
}

/* What was emitted: fragments by type (camera, share, other), and the stream
 * the last control packet was about. */
static int g_types[3], g_ctl_pkt;
static void count_type(void *ctx, const uint8_t *pt, size_t len) {
    (void)ctx; (void)len;
    g_types[pt[0] == OCC_CALLPKT_CAMERA ? 0 : pt[0] == OCC_CALLPKT_VIDEO ? 1 : 2]++;
}
static void last_ctl(void *ctx, const uint8_t *pt, size_t len) {
    (void)ctx;
    if (pt[0] == OCC_CALLPKT_CONTROL) g_ctl_pkt = occ_share_ctl_pkt(pt + 1, len - 1);
}

/* A camera's stream through loss patterns: 60 frames of about 1.5 kB (two
 * fragments each), and what they come to, as loss_case says. */
static const loss_case camera_loss_cases[] = {
    { { "a fragment in twenty lost", 20, 0, 0, 0, 0, 0 },                      60, 6, 6, 0, 0, 0 },
    { { "one in twenty lost, every third to the sender lost, every seventh 30 ms late",
        20, 0, 3, 0, 7, 30 },                                                  60, 8, 6, 0, 0, 0 },
};

/* A camera's stream (REQ-160): the same transport on its own packet type --
 * type 4 fragments, control kinds marked as a camera's -- so a camera and a
 * share from one sender never take each other's packets; recovering from loss as
 * a share does; and its rate between its own floor and the 600 kbit/s ceiling. */
static void test_camera_stream(void) {
    sim s;
    seen v;
    for (size_t i = 0; i < sizeof camera_loss_cases / sizeof camera_loss_cases[0]; i++) {
        const loss_case *c = &camera_loss_cases[i];
        sim_init(&s, 21);
        occ_share_tx_free(&s.tx); occ_share_rx_free(&s.rx);
        CHECK(occ_share_tx_init_camera(&s.tx, SHARER) == 0);
        occ_share_tx_restart(&s.tx, 0);
        occ_share_rx_init_camera(&s.rx, SHARER);
        CHECK(s.tx.kbps == OCC_CAM_KBPS_START);
        s.net = c->net;
        run(&s, 60, 1500, &v);
        printf("  camera, %s: %d/60 frames, %u NACKs, %u resent, %u PLIs, %u given up, %u duplicates\n",
               c->net.name, v.got, s.rx.nacks, s.tx.resent, s.rx.plis, s.rx.skipped, s.rx.dups);
        CHECK(v.bad == 0 && v.order == 0 && v.after_skip_not_key == 0);
        CHECK(v.got == c->got);
        CHECK(s.rx.nacks == c->nacks && s.tx.resent == c->resent);
        CHECK(s.rx.plis == c->plis && s.rx.skipped == c->skipped && s.rx.dups == c->dups);
        if (i + 1 < sizeof camera_loss_cases / sizeof camera_loss_cases[0]) sim_free(&s);
    }

    /* Its fragments are type 4, a share's type 2: the engine hands each type to
     * its own receiver. */
    uint8_t b[2500]; memset(b, 7, sizeof b);
    g_types[0] = g_types[1] = g_types[2] = 0;
    CHECK(occ_share_tx_frame(&s.tx, b, sizeof b, 1, 640, 480, s.now, count_type, NULL) == 0);
    occ_share_tx share; CHECK(occ_share_tx_init(&share, SHARER) == 0);
    CHECK(occ_share_tx_frame(&share, b, 100, 1, 640, 480, s.now, count_type, NULL) == 0);
    CHECK(g_types[0] == 3 && g_types[1] == 1 && g_types[2] == 0);
    uint8_t pkt[OCC_SHARE_CTL_MAX];
    /* Control: a camera's PLI is the camera's, not the share's. */
    share.key_wanted = 0; share.have_key = 1;
    s.tx.key_wanted = 0;
    size_t n = occ_share_ctl_pli(pkt, OCC_CALLPKT_CAMERA, SHARER);
    CHECK(occ_share_ctl_pkt(pkt + 1, n - 1) == OCC_CALLPKT_CAMERA);
    occ_share_tx_control(&share, VIEWER, pkt + 1, n - 1, s.now, NULL, NULL);
    occ_share_tx_control(&s.tx, VIEWER, pkt + 1, n - 1, s.now, NULL, NULL);
    CHECK(!share.key_wanted && share.plis == 0 && s.tx.key_wanted && s.tx.plis == 1);
    n = occ_share_ctl_pli(pkt, OCC_CALLPKT_VIDEO, SHARER);
    CHECK(occ_share_ctl_pkt(pkt + 1, n - 1) == OCC_CALLPKT_VIDEO);
    occ_share_tx_control(&s.tx, VIEWER, pkt + 1, n - 1, s.now, NULL, NULL);
    occ_share_tx_control(&share, VIEWER, pkt + 1, n - 1, s.now, NULL, NULL);
    CHECK(s.tx.plis == 1 && share.plis == 1);

    /* A camera's receiver asks the camera for a keyframe, a share's the share. */
    occ_share_rx srx; occ_share_rx_init(&srx, SHARER);
    occ_share_rx crx; occ_share_rx_init_camera(&crx, SHARER);
    g_ctl_pkt = -1; occ_share_rx_poll(&crx, 0, last_ctl, NULL); occ_share_rx_poll(&crx, OCC_SHARE_JOIN_MS, last_ctl, NULL);
    CHECK(g_ctl_pkt == OCC_CALLPKT_CAMERA);
    g_ctl_pkt = -1; occ_share_rx_poll(&srx, 0, last_ctl, NULL); occ_share_rx_poll(&srx, OCC_SHARE_JOIN_MS, last_ctl, NULL);
    CHECK(g_ctl_pkt == OCC_CALLPKT_VIDEO);
    occ_share_rx_free(&srx); occ_share_rx_free(&crx);

    /* The rate: a camera never goes above 600 or below its floor. */
    occ_share_tx_restart(&s.tx, 0);
    int64_t now = 0;
    for (int i = 0; i < 40; i++) occ_share_tx_kbps(&s.tx, now += 1000);
    CHECK(occ_share_tx_kbps(&s.tx, now) == OCC_CAM_KBPS_MAX);
    n = occ_share_ctl_report(pkt, OCC_CALLPKT_CAMERA, SHARER, 200, 100);
    for (int i = 0; i < 20; i++) occ_share_tx_control(&s.tx, VIEWER, pkt + 1, n - 1, now += 1000, NULL, NULL);
    CHECK(s.tx.kbps == OCC_CAM_KBPS_MIN);
    /* A share's report does not move a camera's rate. */
    occ_share_tx_restart(&s.tx, now);
    uint32_t reports = s.tx.reports;
    n = occ_share_ctl_report(pkt, OCC_CALLPKT_VIDEO, SHARER, 900, 100);
    occ_share_tx_control(&s.tx, VIEWER, pkt + 1, n - 1, now += 1000, NULL, NULL);
    CHECK(s.tx.kbps == OCC_CAM_KBPS_START && s.tx.reports == reports);
    occ_share_tx_free(&share);
    sim_free(&s);
}

/* The camera's ladder (REQ-160): down the sizes first, then the frame rate, as
 * the rate falls; back up a step at a time, each after a quiet while; a source
 * fitted into each step's box keeping its shape; and the platform's ceiling. */
static void test_camera_ladder(void) {
    occ_cam_ladder l; occ_cam_ladder_init(&l, 0);
    int w, h, fps;
    CHECK(occ_cam_ladder_pick(&l, 600, 0, 1280, 720, 0, 0, 0, &w, &h, &fps) == 0 && w == 640 && h == 360 && fps == 30);
    CHECK(occ_cam_ladder_pick(&l, 600, 0, 640, 480, 0, 0, 0, &w, &h, &fps) == 0 && w == 640 && h == 480);
    /* Falling: 640x480, 320x240, 160x120 at 30, then 15, then 7 -- size first. */
    CHECK(occ_cam_ladder_pick(&l, 300, 100, 640, 480, 0, 0, 0, &w, &h, &fps) == 1 && w == 320 && h == 240 && fps == 30);
    CHECK(occ_cam_ladder_pick(&l, 150, 200, 640, 480, 0, 0, 0, &w, &h, &fps) == 2 && w == 160 && h == 120 && fps == 30);
    CHECK(occ_cam_ladder_pick(&l, 100, 300, 640, 480, 0, 0, 0, &w, &h, &fps) == 3 && w == 160 && fps == 15);
    CHECK(occ_cam_ladder_pick(&l, 60, 400, 640, 480, 0, 0, 0, &w, &h, &fps) == 4 && w == 160 && fps == 7);
    /* A sudden fall goes all the way at once. */
    occ_cam_ladder_init(&l, 0);
    CHECK(occ_cam_ladder_pick(&l, 60, 10, 640, 480, 0, 0, 0, &w, &h, &fps) == 4);
    /* Rising: one step, and only once OCC_CAM_STEP_UP_MS have passed. */
    CHECK(occ_cam_ladder_pick(&l, 600, 10 + OCC_CAM_STEP_UP_MS - 1, 640, 480, 0, 0, 0, &w, &h, &fps) == 4);
    CHECK(occ_cam_ladder_pick(&l, 600, 10 + OCC_CAM_STEP_UP_MS, 640, 480, 0, 0, 0, &w, &h, &fps) == 3);
    CHECK(occ_cam_ladder_pick(&l, 600, 10 + OCC_CAM_STEP_UP_MS + 1, 640, 480, 0, 0, 0, &w, &h, &fps) == 3);
    int64_t t = 10 + OCC_CAM_STEP_UP_MS;
    for (int i = 0; i < 3; i++) { t += OCC_CAM_STEP_UP_MS; occ_cam_ladder_pick(&l, 600, t, 640, 480, 0, 0, 0, &w, &h, &fps); }
    CHECK(l.step == 0 && w == 640 && fps == 30);
    /* A rate between steps holds where it is: no flapping. */
    CHECK(occ_cam_ladder_pick(&l, 400, t + 10 * OCC_CAM_STEP_UP_MS, 640, 480, 0, 0, 0, &w, &h, &fps) == 0);
    /* The browser's ceiling: 640x480 at 15. */
    CHECK(occ_cam_ladder_pick(&l, 600, t, 640, 480, 640, 480, 15, &w, &h, &fps) == 0 && w == 640 && fps == 15);
    CHECK(occ_cam_ladder_pick(&l, 600, t, 1280, 720, 320, 240, 15, &w, &h, &fps) == 0 && w == 320 && h == 180);
}

/* Lip sync (REQ-160): a frame waits for its sender's voice, up to a limit, is
 * dropped once the voice is more than 200 ms past it, and with no voice playing
 * is shown at once; and a camera frame's bytes carry the audio frame number. */
static void test_camera_sync(void) {
    CHECK(occ_cam_sync(100, 1, 95, 0) == OCC_CAM_HOLD);                    /* 100 ms ahead */
    CHECK(occ_cam_sync(100, 1, 95, OCC_CAM_HOLD_MS) == OCC_CAM_SHOW);       /* held long enough */
    CHECK(occ_cam_sync(100, 1, 100, 0) == OCC_CAM_SHOW);                   /* in step */
    CHECK(occ_cam_sync(100, 1, 110, 0) == OCC_CAM_SHOW);                   /* 200 ms behind: still shown */
    CHECK(occ_cam_sync(100, 1, 111, 0) == OCC_CAM_DROP);                   /* 220 ms behind */
    CHECK(occ_cam_sync(100, 0, 0, 0) == OCC_CAM_SHOW);                     /* no voice */
    CHECK(occ_cam_sync(2, 1, 0xFFFFFFFEu, 0) == OCC_CAM_HOLD);             /* across the wrap */
    uint8_t buf[64]; static const uint8_t vp9[5] = { 1, 2, 3, 4, 5 };
    size_t n = occ_cam_frame_put(buf, 0xA1B2C3D4u, vp9, sizeof vp9);
    uint32_t af = 0; const uint8_t *d = NULL; size_t dn = 0;
    CHECK(n == OCC_CAM_PREFIX + 5 && occ_cam_frame_get(buf, n, &af, &d, &dn) == 0);
    CHECK(af == 0xA1B2C3D4u && dn == 5 && memcmp(d, vp9, 5) == 0);
    CHECK(occ_cam_frame_get(buf, OCC_CAM_PREFIX, &af, &d, &dn) == -1);
}

/* The camera's encoder (REQ-160): the synthetic camera at 640x480 through it
 * and back, every frame decoded in order at its size; a keyframe only when asked
 * for -- the first, and one asked for midway -- and none of its own accord. */
typedef struct { ocm_vp9dec *dec; int decoded, bad, keys, last, rising; } cam_out;

static void on_cam_packet(void *ctx, const ocm_packet *p) {
    cam_out *o = ctx;
    if (p->keyframe) o->keys++;
    ocm_frame out;
    int rc = ocm_vp9dec_decode(o->dec, p->data, p->len, 0, &out);
    if (rc != 0) { o->bad++; return; }
    o->decoded++;
    if (out.width != 640 || out.height != 480) o->bad++;
    int n = ocv_capture_synthetic_frame_number(&out);
    if (n <= o->last) o->rising = 0;
    o->last = n;
}

static void test_camera_encoder(void) {
    const ocv_capture_backend *b = &ocv_capture_synthetic;
    int err = 0;
    void *cap = b->open("synthetic", 640, 480, 30, &err);
    CHECK(cap != NULL && b->start(cap) == OCV_CAP_OK);
    ocm_vp9enc *enc = ocm_vp9enc_open_camera(640, 480, 30, 600);
    cam_out o = { ocm_vp9dec_open(), 0, 0, 0, -1, 1 };
    CHECK(enc && o.dec);
    CHECK(ocm_vp9enc_open_camera(641, 480, 30, 600) == NULL);   /* odd sizes are refused */
    for (int i = 0; i < 40 && cap && enc && o.dec; i++) {
        ocm_frame f;
        if (i) ocv_media_clock_advance_us(1000000 / 30);   /* the next frame due */
        if (b->next(cap, &f, 0) != 1) { CHECK(0); break; }
        if (i == 20) CHECK(ocm_vp9enc_set_bitrate(enc, 300) == 0);
        CHECK(ocm_vp9enc_encode(enc, &f, i == 0 || i == 30, on_cam_packet, &o) == 0);
    }
    printf("  camera 640x480: %d/40 decoded, %d keyframes\n", o.decoded, o.keys);
    CHECK(o.decoded == 40 && o.bad == 0 && o.rising && o.keys == 2);
    ocm_vp9enc_close(enc);
    ocm_vp9dec_close(o.dec);
    if (cap) b->close(cap);
}

int run_share_media_tests(void) {
    printf("test_share_media: fragments, loss + NACK, whole frame lost, PLI, first keyframe lost, late joiner, rate, size, malformed, VP9 through loss, a camera's stream, ladder, lip sync and encoder\n");
    ocv_media_clock_hold();
    ocm_vp9enc_set_threads(1);
    test_fragments_clean();
    test_loss_recovered();
    test_whole_frame_lost();
    test_pli_when_unrecoverable();
    test_first_keyframe_lost();
    test_late_joiner();
    test_rate_control();
    test_size_and_hash();
    test_malformed();
    test_vp9_through_loss();
    test_camera_stream();
    test_camera_ladder();
    test_camera_sync();
    test_camera_encoder();
    ocm_vp9enc_set_threads(0);
    ocv_media_clock_advance_us(0);
    return failures;
}
