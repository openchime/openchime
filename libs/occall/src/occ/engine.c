/* The call's media engine — see engine.h and docs/details/CALLS.md §3-§5. */
#include "ocn/sock.h"       /* first: winsock2 before anything pulls in windows.h */

#include "occ/engine.h"
#include "occ/engine.priv.h"
#include "ocs/env.h"

#include "ocv/audio_dev.h"
#include "ocv/capture.h"
#include "ocx/sframe.h"
#include "ocm/codec.h"
#include "occ/jitter.h"
#include "ocv/media.h"
#include "ocv/processor.h"
#include "occ/share.h"
#include "ocs/thread.h"
#include "sg/segkit.h"

#include <speex/speex_preprocess.h>


#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FRAME        OCM_VOICE_FRAME
#define KBPS         24
#define KEEPALIVE_MS 5000
/* The transport (PROTOCOL.md §5.17, AUDIO.md §4). A call starts on UDP and
 * probes every PROBE_MS until the relay answers -- its keepalive echo, or anyone
 * speaking; with no answer within UDP_WAIT_MS, and the daemon offering the
 * connection transport, the engine sends by the connection instead. It does the
 * same if UDP goes quiet mid-call for UDP_LOST_MS, over two keepalive echoes.
 * On the connection it still probes UDP every TCP_PROBE_MS, and the first
 * datagram back moves it to UDP again. UDP quiet for UDP_LOST_MS after it had
 * worked is also reported (the media hook's `lost`): the path has most likely
 * moved -- a new address the relay will not take for this token -- and the core
 * rejoins the call for a fresh one (PROTOCOL.md §5.17). */
#define PROBE_MS     1000
#define UDP_WAIT_MS  3000
#define UDP_LOST_MS  12000
#define TCP_PROBE_MS 10000
#define GRACE_MS     1000      /* a new key is used this long after it is made */
#define RETIRE_MS    5000      /* an old key is kept this long after its successor is used */
#define MAX_PEERS    32
#define MAX_RXKEYS   (MAX_PEERS * 3)
/* The relay's ceiling (AUDIO.md §4): below what common UDP edges carry.
 * A token is the relay's to choose, up to TOKEN_MAX, and opaque here. */
#define PACKET_MAX   1300
#define TOKEN_MAX    32
#define SPEAK_LEVEL  900       /* peak above which a frame is someone talking */
#define SPEAK_HOLD   300
#define S2C_HDR      11        /* sender(u64) seq(u16) stream(u8): the relay's framing (AUDIO.md §1.1) */
/* A sender's STATE packet (OCC_CALLPKT_STATE) -- one byte, bit 0 muted -- goes
 * every second while muted, inside the encryption, so the others can show it
 * and the daemon cannot see it. */
#define MUTED_HOLD   2500

/* The largest packet there is -- a shared screen's fragment, sealed, behind the
 * longest token -- fits, or send_raw would drop every one of them. */
_Static_assert(TOKEN_MAX + 3 + OCX_SFRAME_OVERHEAD + OCC_SHARE_MAX_PT <= PACKET_MAX,
               "a share fragment must fit one relay packet");
_Static_assert(S2C_HDR + OCX_SFRAME_OVERHEAD + OCC_SHARE_MAX_PT <= PACKET_MAX,
               "a share fragment must fit one forwarded packet");

/* A pause on the media clock (ocv/media.h): real time, unless a test holds the
 * clock, and then until the test moves it -- never longer than `ms` of real
 * time either way. */
static void nap(int ms) { ocv_media_clock_wait_until(ocv_media_clock_us() + (int64_t)ms * 1000, ms); }

static int64_t now_ms(void) { return ocv_media_clock_us() / 1000; }

typedef struct {
    int         used;
    uint64_t    user;
    uint8_t     slot;
    occ_jitter   jb;
    ocm_opusdec *dec;
    int         level, quiet;
    int64_t     speaking_until, muted_until;
    /* Their signals (CALLS.md §5.8): until when each holds, when the hand went
     * up, and the reaction showing (index + 1, 0 none) until when. */
    int64_t     hand_until, hand_at, brb_until, react_until;
    int         react;
    uint64_t    last_ctr, last_kid;
    int         have_ctr;
    uint32_t    packets, lost, undecryptable;
    uint32_t    rep_packets, rep_lost;   /* at the last share REPORT */
    uint64_t    video_bytes;
    uint32_t    cam_rep_packets, cam_rep_lost;   /* at the last camera REPORT */
    uint64_t    cam_bytes;
} peer;

/* Someone else's camera, received (REQ-160, CALLS.md §7). The receiving half is
 * share_mu's; the decoder and the frame held for lip sync are the view thread's
 * own; what is shown is view_mu's (cam_view). */
typedef struct {
    int         used;
    uint64_t    user;
    int         on;                 /* the roster marks its camera on */
    occ_share_rx rx;
    uint32_t    gen;                /* up when it goes on or off: its decoder starts over */
    int64_t     report_ms;
    uint32_t    frames, dropped, held, errors;
} cam_rx;

/* A camera frame received whole and in order, waiting for its sender's voice
 * before it is decoded and shown (lip sync). Kept encoded: a few kilobytes
 * where a picture would be hundreds. */
#define CAM_QUEUE 16                /* over 500 ms at 30 fps: past the longest wait */
typedef struct { uint32_t aframe; int64_t since; uint8_t *data; size_t len, cap; } cam_pending;

/* What the view thread holds of one camera between frames. */
typedef struct {
    uint64_t    user;
    uint32_t    gen;
    ocm_vp9dec  *dec;
    cam_pending q[CAM_QUEUE];       /* in order, oldest at q_head */
    int         q_head, q_n;
} cam_dec;

/* A camera's newest picture, for the frontend. */
typedef struct {
    uint64_t    user;
    ocm_frame    f;
    uint32_t    seq;
    int         width, height;
} cam_pic;

/* What the camera thread makes of a captured frame before it is encoded: the
 * frame at the size it is sent, and the background blur's state. */
typedef struct {
    ocm_frame out;
    sg_blur  *blur;
} cam_out_st;

typedef struct {
    int              used;
    uint64_t         kid, user;
    uint32_t         epoch;
    ocx_sframe_key    key;
    ocx_sframe_replay rw;
    int64_t          expire_ms;   /* 0 = keep */
} rxkey;

typedef struct { uint64_t user; float gain; } volume;

struct occ_call_engine {
    occ_call_engine_opts opts;
    /* PROBE_MS, UDP_WAIT_MS, UDP_LOST_MS and TCP_PROBE_MS for this engine: the
     * defaults, or a test's shorter ones (call_timers). */
    int         probe_ms, udp_wait_ms, udp_lost_ms, tcp_probe_ms;
    char        mic_id[520], spk_id[520];
    ocs_mutex  mu;

    /* The call. */
    atomic_int  active;   /* read by the threads, set by whoever starts and stops them */
    atomic_int  stop;
    ocs_thread th_io, th_cap, th_play;
    int         sock;
    struct sockaddr_storage relay;   /* IPv4 or IPv6 (occ_call_relay_addr) */
    int         relay_len;
    uint8_t     token[TOKEN_MAX];
    size_t      token_len;
    uint64_t    self_user;
    uint8_t     slot;
    uint16_t    seq;

    /* Sending keys: the one in use and the one waiting out its grace. */
    ocx_sframe_key tx, tx_next;
    uint32_t    tx_epoch, tx_next_epoch;
    uint64_t    tx_ctr;
    int64_t     tx_next_at;

    rxkey       rx[MAX_RXKEYS];
    peer        peers[MAX_PEERS];
    uint32_t    epoch;

    volume      vols[64];
    int         n_vols;

    atomic_int  muted, ptt, ns, reopen_mic, reopen_spk;
    /* This device's signals: OCC_STATE_HAND | OCC_STATE_BRB, said in STATE;
     * `sig_dirty` sends it at once; its own reaction, and when it last sent one. */
    atomic_int  sig_flags, sig_dirty;
    int64_t     sig_sent_ms;           /* the view thread's last repeat of them */
    int64_t     hand_at_self, react_last, react_self_until;
    int         react_self;
    /* The recording gate (CALLS.md §8): set when this device came into a call
     * already being recorded, until its user acknowledges it (or the
     * recording stops); while set, no audio and no camera go out.
     * `rec_first` is set from a start until its first roster. */
    atomic_int  rec_gate, rec_first;
    atomic_int  mic_level, speaking, mic_error, spk_error, loss_pct;
    atomic_uint sent, keepalives;
    atomic_llong last_send;   /* written by every sender, read by the I/O thread */
    int64_t     last_ka;      /* the last keep-alive: the relay's echo of one proves the path */

    /* The connection transport: how to hand a packet to it (NULL when the
     * daemon offers none), whether sending goes that way now, and when the
     * relay was last heard over UDP. */
    int       (*tcp_send)(void *sctx, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len);
    void       *tcp_ctx;
    atomic_int  on_tcp;
    atomic_int  path_lost;   /* UDP worked, then went quiet for udp_lost_ms */
    int64_t     started_ms, udp_heard_ms, last_probe_ms;

    /* Screen sharing (REQ-161, CALLS.md §6). share_mu guards all of it and is taken
     * before mu, never after. */
    ocs_mutex  share_mu;
    uint64_t    sharer;            /* whose share this device shows, 0 none (REQ-161) */
    int         self_listed;       /* the daemon lists this device among the sharers */
    int         share_want;        /* this device asked to share */
    int         share_confirmed;   /* ...and the daemon named it */
    int         share_taken;       /* someone else took over */
    int         share_error;       /* OCV_CAP_* opening or reading the source */
    char        share_dev[256];
    int         share_max_w, share_max_h;
    int         share_thread;      /* th_share was started and not yet joined */
    atomic_int  share_stop;
    ocs_thread th_share, th_view;
    occ_share_tx stx;
    occ_share_rx srx;
    uint32_t    rx_gen;            /* bumped when the sharer changes: the decoder starts over */
    int         share_w, share_h, share_fps_now;
    int64_t     report_ms;
    uint32_t    view_errors;

    /* Drawing on the share (CALLS.md §6.10), under share_mu. */
    occ_strokes strokes;           /* on the share this device watches */
    occ_strokes my_strokes;        /* on its own share, which may go on beside that one */
    int         draw_allowed;      /* the sharer's say, as last heard; on until told */
    int         draw_mine;         /* as the sharer: whether drawing is allowed */
    int64_t     draw_state_ms;     /* when this sharer last said so */
    uint64_t    draw_who;          /* who last drew, for the sharer */
    int64_t     draw_who_ms;

    /* The newest decoded frame of someone else's share, for the frontend. */
    ocs_mutex  view_mu;
    /* heard_mu: the transcript's tap on the microphone (occ_call_engine_set_heard). */
    ocs_mutex  heard_mu;
    occ_heard_fn heard;
    void      *heard_ctx;
    ocm_frame    view;
    uint32_t    view_seq, view_frame_no;

    /* This device's camera (REQ-160, CALLS.md §7), guarded by share_mu as the
     * share is: it goes once the roster marks it on. */
    int         cam_want;          /* this device asked to send its camera */
    int         cam_confirmed;     /* ...and the roster marks it on */
    int         cam_error;         /* OCV_CAP_* opening or reading the camera */
    char        cam_dev[256];
    int         cam_max_w, cam_max_h, cam_max_fps;
    int         cam_thread;        /* th_cam was started and not yet joined */
    atomic_int  cam_stop;
    ocs_thread th_cam;
    atomic_int  cam_blur;          /* the background's blur, an OCC_BLUR_* (occ_call_engine_camera_blur) */
    cam_out_st  cam_out;           /* the camera thread's: what goes out */
    occ_share_tx ctx;               /* this device's camera, sent */
    int         cam_w, cam_h, cam_fps, cam_fps_now, cam_step;
    /* Everyone else's, and whose this device takes (occ_call_engine_camera_subscribe). */
    cam_rx      cams[MAX_PEERS];
    int         sub_all, n_subs;
    uint64_t    subs[MAX_PEERS];
    /* The audio frame being captured and its time, for stamping camera frames. */
    atomic_uint mic_frame;
    atomic_llong mic_pts_us;
    /* view_mu: this device's own camera as captured (the preview), and the
     * others' newest pictures. */
    ocm_frame    self_view;
    uint32_t    self_seq;
    cam_pic     cam_view[MAX_PEERS];
};

/* --- the seam ------------------------------------------------------------------ */

static int  m_start(void *ctx, const char *host, uint16_t port, const uint8_t *token, size_t token_len,
                    uint64_t self_user, uint8_t self_slot);
static void m_roster(void *ctx, uint32_t epoch, const ocw_call_part *parts, int n);
static void m_tx_key(void *ctx, uint32_t epoch, uint8_t slot, const uint8_t key[OCC_CALL_KEY_LEN]);
static void m_rx_key(void *ctx, uint64_t user, uint8_t slot, uint32_t epoch, const uint8_t key[OCC_CALL_KEY_LEN]);
static void m_stop(void *ctx);
static void m_sharer(void *ctx, uint64_t user);
static void m_tcp(void *ctx, int (*send)(void *, uint16_t, uint8_t, const uint8_t *, size_t), void *sctx);
static void m_rx_tcp(void *ctx, uint64_t sender, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len);

static int m_lost(void *ctx);

static void m_sharing(void *ctx, int on);
static const occ_call_media MEDIA = { m_start, m_roster, m_tx_key, m_rx_key, m_stop, m_sharer, OCW_CALL_CODEC_VP9,
                                     m_tcp, m_rx_tcp, m_lost, m_sharing };
const occ_call_media *occ_call_engine_media(void) { return &MEDIA; }

static uint64_t kid_of(uint32_t epoch, uint8_t slot) { return ((uint64_t)epoch << 8) | slot; }

/* --- sending -------------------------------------------------------------------- */

/* One datagram to the relay, by UDP whatever the transport: a probe. */
static void send_udp(occ_call_engine *e, const uint8_t *payload, size_t len) {
    if (e->sock < 0) return;                     /* no UDP at all: the call is on TCP */
    uint8_t pkt[PACKET_MAX];
    if (e->token_len + 3 + len > sizeof pkt) return;
    memcpy(pkt, e->token, e->token_len);
    pkt[e->token_len] = (uint8_t)(e->seq >> 8);
    pkt[e->token_len + 1] = (uint8_t)e->seq;
    pkt[e->token_len + 2] = OCW_CALL_STREAM_AUDIO;
    e->seq++;
    if (len) memcpy(pkt + e->token_len + 3, payload, len);
    sendto(e->sock, (const char *)pkt, (int)(e->token_len + 3 + len), 0,
           (const struct sockaddr *)&e->relay, e->relay_len);
}

/* One packet to the relay on `stream`, by the transport in use. Called with mu
 * held: the sequence number and last_send are the call's, shared by every
 * sender. */
static void send_raw(occ_call_engine *e, uint8_t stream, const uint8_t *payload, size_t len) {
    if (atomic_load(&e->on_tcp) && e->tcp_send) {
        e->tcp_send(e->tcp_ctx, e->seq++, stream, payload, len);
        e->last_send = now_ms();
        return;
    }
    if (e->sock < 0) return;
    uint8_t pkt[PACKET_MAX];
    if (e->token_len + 3 + len > sizeof pkt) return;
    memcpy(pkt, e->token, e->token_len);
    pkt[e->token_len] = (uint8_t)(e->seq >> 8);
    pkt[e->token_len + 1] = (uint8_t)e->seq;
    pkt[e->token_len + 2] = stream;
    e->seq++;
    if (len) memcpy(pkt + e->token_len + 3, payload, len);
    sendto(e->sock, (const char *)pkt, (int)(e->token_len + 3 + len), 0,
           (const struct sockaddr *)&e->relay, e->relay_len);
    e->last_send = now_ms();
}

/* A keep-alive is an empty payload: the relay needs only the token to know the
 * sender is still there, and an empty packet says nothing to anyone. */
static void send_keepalive(occ_call_engine *e) {
    ocs_mutex_lock(&e->mu);
    send_raw(e, OCW_CALL_STREAM_AUDIO, NULL, 0);
    ocs_mutex_unlock(&e->mu);
    e->last_ka = now_ms();
    atomic_fetch_add(&e->keepalives, 1);
}

/* One packet's plaintext -- its type first -- sealed under the sending key, with
 * the stream it goes on authenticated as the metadata, so the relay, which reads
 * it in the clear, cannot relabel it. One counter for every type and stream: it
 * restarts with every key, and a key is never reused (CALLS.md §5.4). */
static int send_on(occ_call_engine *e, uint8_t stream, const uint8_t *pt, size_t n) {
    uint8_t ct[PACKET_MAX];
    size_t ctlen = 0;
    ocs_mutex_lock(&e->mu);
    int64_t t = now_ms();
    if (e->tx_next.ready && t >= e->tx_next_at) {
        ocx_sframe_key_wipe(&e->tx);
        e->tx = e->tx_next;
        e->tx_epoch = e->tx_next_epoch;
        e->tx_ctr = 0;
        memset(&e->tx_next, 0, sizeof e->tx_next);
    }
    int ok = e->tx.ready && (e->sock >= 0 || atomic_load(&e->on_tcp)) &&
             ocx_sframe_encrypt(&e->tx, e->tx_ctr, &stream, 1, pt, n, ct, sizeof ct, &ctlen) == 0;
    if (ok) e->tx_ctr++;
    if (ok) send_raw(e, stream, ct, ctlen);
    ocs_mutex_unlock(&e->mu);
    return ok;
}

/* The stream a plaintext goes on: a shared screen's fragments on the share's,
 * everything else -- audio, state, the viewers' control packets -- on audio. */
static uint8_t stream_of(uint8_t type) {
    return type == OCC_CALLPKT_VIDEO ? OCW_CALL_STREAM_SHARE :
           type == OCC_CALLPKT_CAMERA ? OCW_CALL_STREAM_CAMERA : OCW_CALL_STREAM_AUDIO;
}

static int send_pt(occ_call_engine *e, const uint8_t *pt, size_t n) {
    return send_on(e, stream_of(pt[0]), pt, n);
}

/* One Opus frame: type ‖ frame number ‖ packet. */
static void send_frame(occ_call_engine *e, uint32_t frame, const uint8_t *opus, int n) {
    uint8_t pt[5 + OCM_OPUS_MAX_PACKET];
    pt[0] = OCC_CALLPKT_AUDIO;
    pt[1] = (uint8_t)(frame >> 24); pt[2] = (uint8_t)(frame >> 16);
    pt[3] = (uint8_t)(frame >> 8);  pt[4] = (uint8_t)frame;
    memcpy(pt + 5, opus, (size_t)n);
    if (send_pt(e, pt, 5 + (size_t)n)) atomic_fetch_add(&e->sent, 1);
}

static uint8_t state_flags(occ_call_engine *e);   /* this device's STATE: muted, and its signals */

static void send_state(occ_call_engine *e, uint8_t flags) {
    uint8_t pt[2] = { OCC_CALLPKT_STATE, flags };
    send_pt(e, pt, sizeof pt);
}

/* The share code's packets, sealed and sent like any other. */
static void share_emit(void *ctx, const uint8_t *pt, size_t len) { send_pt(ctx, pt, len); }

/* --- receiving ------------------------------------------------------------------ */

static peer *peer_of(occ_call_engine *e, uint64_t user) {
    for (int i = 0; i < MAX_PEERS; i++) if (e->peers[i].used && e->peers[i].user == user) return &e->peers[i];
    return NULL;
}

/* Someone's camera; share_mu held. */
static cam_rx *cam_of(occ_call_engine *e, uint64_t user) {
    for (int i = 0; i < MAX_PEERS; i++) if (e->cams[i].used && e->cams[i].user == user) return &e->cams[i];
    return NULL;
}

static rxkey *rxkey_of(occ_call_engine *e, uint64_t kid) {
    for (int i = 0; i < MAX_RXKEYS; i++) if (e->rx[i].used && e->rx[i].kid == kid) return &e->rx[i];
    return NULL;
}

static void rxkey_drop(rxkey *k) {
    ocx_sframe_key_wipe(&k->key);
    memset(k, 0, sizeof *k);
}

static void on_packet(occ_call_engine *e, const uint8_t *pkt, size_t n) {
    if (n <= S2C_HDR) return;               /* a keep-alive, or nothing */
    uint64_t sender = 0;
    for (int i = 0; i < 8; i++) sender = (sender << 8) | pkt[i];
    uint8_t stream = pkt[10];
    const uint8_t *ct = pkt + S2C_HDR;
    size_t ctlen = n - S2C_HDR;
    uint64_t kid, ctr;
    size_t hl;
    if (ocx_sframe_header_decode(ct, ctlen, &kid, &ctr, &hl) != 0) return;
    ocs_mutex_lock(&e->mu);
    peer *p = peer_of(e, sender);
    rxkey *k = rxkey_of(e, kid);
    /* The KID must name a key this sender gave us: the relay says who sent it,
     * and a key belongs to one sender (CALLS.md §5.6). */
    if (!p || !k || k->user != sender || !ocx_sframe_replay_ok(&k->rw, ctr)) {
        if (p) p->undecryptable++;
        ocs_mutex_unlock(&e->mu);
        return;
    }
    uint8_t pt[PACKET_MAX];
    size_t ptlen = 0;
    uint64_t got_ctr = 0;
    if (ocx_sframe_decrypt(&k->key, &stream, 1, ct, ctlen, pt, sizeof pt, &ptlen, &got_ctr) != 0 || ptlen < 2) {
        p->undecryptable++;
        ocs_mutex_unlock(&e->mu);
        return;
    }
    if (stream_of(pt[0]) != stream) {
        /* Authentic, but on another stream than its type's: a sender's camera
         * would pass the receivers' subscriptions on the audio stream. */
        p->undecryptable++;
        ocs_mutex_unlock(&e->mu);
        return;
    }
    ocx_sframe_replay_mark(&k->rw, got_ctr);
    /* Loss, from the authenticated counter: a gap in it is packets that never
     * came (a gap in frame numbers alone may be DTX). */
    if (p->have_ctr && p->last_kid == kid && got_ctr > p->last_ctr + 1) p->lost += (uint32_t)(got_ctr - p->last_ctr - 1);
    if (!p->have_ctr || p->last_kid != kid || got_ctr > p->last_ctr) { p->last_ctr = got_ctr; p->last_kid = kid; }
    p->have_ctr = 1;
    p->packets++;
    /* This sender has moved to this key: its older ones go once what was in
     * flight has had time to land. */
    for (int i = 0; i < MAX_RXKEYS; i++)
        if (e->rx[i].used && e->rx[i].user == sender && e->rx[i].epoch < k->epoch && !e->rx[i].expire_ms)
            e->rx[i].expire_ms = now_ms() + RETIRE_MS;
    if (pt[0] == OCC_CALLPKT_STATE) {
        int64_t t = now_ms();
        p->muted_until = pt[1] & OCC_STATE_MUTED ? t + MUTED_HOLD : 0;
        /* A hand stays up while it is said, and keeps when it went up. */
        if (pt[1] & OCC_STATE_HAND) { if (p->hand_until <= t) p->hand_at = t; p->hand_until = t + OCC_SIGNAL_HOLD_MS; }
        else p->hand_until = p->hand_at = 0;
        p->brb_until = pt[1] & OCC_STATE_BRB ? t + OCC_SIGNAL_HOLD_MS : 0;
    } else if (pt[0] == OCC_CALLPKT_REACT) {
        int ri = occ_react_decode(pt, ptlen);
        if (ri >= 0) { p->react = ri + 1; p->react_until = now_ms() + OCC_REACT_SHOW_MS; }
    } else if (pt[0] == OCC_CALLPKT_AUDIO && ptlen > 5) {
        uint32_t frame = ((uint32_t)pt[1] << 24) | ((uint32_t)pt[2] << 16) | ((uint32_t)pt[3] << 8) | pt[4];
        p->muted_until = 0;                          /* audio: not muted, whatever came before */
        occ_jb_put(&p->jb, frame, pt + 5, ptlen - 5, now_ms());
    } else if (pt[0] == OCC_CALLPKT_VIDEO) {
        p->video_bytes += ptlen;
    } else if (pt[0] == OCC_CALLPKT_CAMERA) {
        p->cam_bytes += ptlen;
    }
    ocs_mutex_unlock(&e->mu);
    /* A share's packets are handled outside mu: share_mu comes first. */
    if (pt[0] == OCC_CALLPKT_VIDEO) {
        ocs_mutex_lock(&e->share_mu);
        if (sender == e->sharer && sender != e->self_user) occ_share_rx_put(&e->srx, pt + 1, ptlen - 1, now_ms());
        ocs_mutex_unlock(&e->share_mu);
    } else if (pt[0] == OCC_CALLPKT_CAMERA) {
        ocs_mutex_lock(&e->share_mu);
        cam_rx *c = cam_of(e, sender);
        if (c && c->on) occ_share_rx_put(&c->rx, pt + 1, ptlen - 1, now_ms());
        ocs_mutex_unlock(&e->share_mu);
    } else if (pt[0] == OCC_CALLPKT_STROKE) {
        /* Drawing on the share: the sharer's say on it, or a viewer's stroke. */
        occ_stroke_pkt sp;
        if (occ_stroke_decode(pt, ptlen, &sp) == 0) {
            ocs_mutex_lock(&e->share_mu);
            if (sp.sharer && sp.sharer == e->self_user) {
                if (sp.n && sender != e->self_user && e->share_confirmed && e->draw_mine) {
                    occ_strokes_add(&e->my_strokes, sender, &sp, (uint64_t)now_ms());
                    e->draw_who = sender;
                    e->draw_who_ms = now_ms();
                }
            } else if (sp.sharer && sp.sharer == e->sharer) {
                if (sender == e->sharer && (sp.flags & OCC_STROKE_STATE)) {
                    e->draw_allowed = (sp.flags & OCC_STROKE_ALLOW) != 0;
                    if (!e->draw_allowed || (sp.flags & OCC_STROKE_CLEAR)) occ_strokes_clear(&e->strokes);
                } else if (sp.n && sender != e->sharer && e->draw_allowed) {
                    occ_strokes_add(&e->strokes, sender, &sp, (uint64_t)now_ms());
                }
            }
            ocs_mutex_unlock(&e->share_mu);
        }
    } else if (pt[0] == OCC_CALLPKT_CONTROL) {
        ocs_mutex_lock(&e->share_mu);
        if (occ_share_ctl_pkt(pt + 1, ptlen - 1) == OCC_CALLPKT_CAMERA) {
            if (e->cam_confirmed) occ_share_tx_control(&e->ctx, sender, pt + 1, ptlen - 1, now_ms(), share_emit, e);
        } else if (e->share_confirmed) {
            occ_share_tx_control(&e->stx, sender, pt + 1, ptlen - 1, now_ms(), share_emit, e);
        }
        ocs_mutex_unlock(&e->share_mu);
    }
}

/* How a relay's name is looked up: the system's resolver, or the one a test
 * gave (occ_call_set_resolver). */
static occ_call_resolver g_resolver;
static void *g_resolver_ctx;

void occ_call_set_resolver(occ_call_resolver fn, void *ctx) {
    g_resolver = fn;
    g_resolver_ctx = ctx;
}

/* `host` in `family` from the system's resolver: 0 with `*ss`/`*len`, or -1. */
static int system_lookup(const char *host, int family, struct sockaddr_storage *ss, int *len) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
    memset(ss, 0, sizeof *ss);
    memcpy(ss, res->ai_addr, res->ai_addrlen);
    *len = (int)res->ai_addrlen;
    freeaddrinfo(res);
    return 0;
}

int occ_call_relay_addr(const char *host, uint16_t port, struct sockaddr_storage *ss, int *len) {
    if (!host || !host[0] || !ss || !len || !port) return -1;
    /* An address is used as it is, never looked up. */
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, host, &a4) == 1) {
        memset(ss, 0, sizeof *ss);
        struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
        s4->sin_family = AF_INET; s4->sin_addr = a4; s4->sin_port = htons(port);
        *len = (int)sizeof *s4;
        return 0;
    }
    if (inet_pton(AF_INET6, host, &a6) == 1) {
        memset(ss, 0, sizeof *ss);
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
        s6->sin6_family = AF_INET6; s6->sin6_addr = a6; s6->sin6_port = htons(port);
        *len = (int)sizeof *s6;
        return 0;
    }
    static const int families[2] = { AF_INET, AF_INET6 };
    for (int f = 0; f < 2; f++) {
        int got = g_resolver ? g_resolver(g_resolver_ctx, host, families[f], ss, len)
                             : system_lookup(host, families[f], ss, len);
        if (got != 0) continue;
        if (ss->ss_family == AF_INET6) ((struct sockaddr_in6 *)ss)->sin6_port = htons(port);
        else                           ((struct sockaddr_in *)ss)->sin_port = htons(port);
        return 0;
    }
    return -1;
}

/* How long the socket is waited on before the timers are looked at. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
enum { IO_POLL_MS = 1 };    /* a step of the held clock waits for this thread */
#else
enum { IO_POLL_MS = 20 };
#endif

static void *io_main(void *arg) {
    occ_call_engine *e = arg;
    uint8_t pkt[PACKET_MAX + 64];
    int64_t last_sweep = now_ms();
    send_keepalive(e);          /* the relay learns this address before anyone speaks */
    e->last_probe_ms = now_ms();
    while (!atomic_load(&e->stop)) {
        if (e->sock < 0) nap(20);                /* TCP only: nothing to poll */
        else if (ocn_poll(e->sock, 0, IO_POLL_MS) > 0) {
            for (;;) {
                int n = (int)recv(e->sock, (char *)pkt, (int)sizeof pkt, 0);
                if (n <= 0) break;
                /* Anything from the relay, its keepalive echo included, says
                 * UDP gets through both ways. */
                e->udp_heard_ms = now_ms();
                if (atomic_exchange(&e->on_tcp, 0)) e->last_send = 0;   /* back on UDP: say so now */
                on_packet(e, pkt, (size_t)n);
            }
        }
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
        else ocv_media_idle_harness();           /* nothing has come */
#endif
        int64_t t = now_ms();
        int tcp = atomic_load(&e->on_tcp);
        if (e->udp_heard_ms && t - e->udp_heard_ms >= e->udp_lost_ms) atomic_store(&e->path_lost, 1);
        if (!tcp && e->tcp_send) {
            int64_t since = e->udp_heard_ms ? e->udp_heard_ms : e->started_ms;
            if (t - since >= (e->udp_heard_ms ? e->udp_lost_ms : e->udp_wait_ms)) {
                atomic_store(&e->on_tcp, 1);
                e->last_send = 0;   /* the first keepalive by the connection goes now */
                tcp = 1;
            }
        }
        if (!e->udp_heard_ms && !tcp && t - e->last_probe_ms >= e->probe_ms) {
            e->last_probe_ms = t;
            send_keepalive(e);
        } else if (tcp && t - e->last_probe_ms >= e->tcp_probe_ms) {
            e->last_probe_ms = t;
            ocs_mutex_lock(&e->mu);
            send_udp(e, NULL, 0);
            ocs_mutex_unlock(&e->mu);
        }
        /* And, talking or not, three in every udp_lost_ms: the relay answers a
         * keep-alive to its sender, and that answer is what says the path still
         * works when nobody else is sending -- someone talking alone, or to
         * people who are silent, would otherwise hear nothing and think the
         * path lost. */
        int64_t echo_every = e->udp_lost_ms / 3 < KEEPALIVE_MS ? e->udp_lost_ms / 3 : KEEPALIVE_MS;
        if (t - e->last_send >= KEEPALIVE_MS || t - e->last_ka >= echo_every) send_keepalive(e);
        if (t - last_sweep >= 1000) {
            last_sweep = t;
            ocs_mutex_lock(&e->mu);
            uint32_t pk = 0, lost = 0;
            for (int i = 0; i < MAX_RXKEYS; i++)
                if (e->rx[i].used && e->rx[i].expire_ms && t >= e->rx[i].expire_ms) rxkey_drop(&e->rx[i]);
            for (int i = 0; i < MAX_PEERS; i++) if (e->peers[i].used) { pk += e->peers[i].packets; lost += e->peers[i].lost; }
            ocs_mutex_unlock(&e->mu);
            /* The encoder's FEC follows the loss the others' packets show on the
             * way here -- the nearest measure this end has of the way there. */
            int pct = pk + lost ? (int)((lost * 100u) / (pk + lost)) : 0;
            atomic_store(&e->loss_pct, pct);
        }
    }
    return NULL;
}

/* --- capture: microphone -> canceller -> preprocessor -> gate -> Opus ---------- */

static int peak(const int16_t *s, int n) {
    int p = 0;
    for (int i = 0; i < n; i++) { int v = s[i] < 0 ? -s[i] : s[i]; if (v > p) p = v; }
    return p > 32767 ? 32767 : p;
}

static void *capture_main(void *arg) {
    occ_call_engine *e = arg;
    ocv_audio_dev *mic = NULL;
    const ocv_audio_processor *proc = &ocv_processor_speex;
    void *ps = proc->open(OCM_VOICE_RATE, FRAME);
    if (!ps) { proc = &ocv_processor_none; ps = proc->open(OCM_VOICE_RATE, FRAME); }
    SpeexPreprocessState *pre = speex_preprocess_state_init(FRAME, OCM_VOICE_RATE);
    if (pre) {
        int on = 1, off = 0, ns_db = -25;
        float agc_level = 8000.0f;          /* about -12 dBFS peak for speech */
        speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_DENOISE, &on);
        speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &ns_db);
        speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_AGC, &on);
        speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_AGC_LEVEL, &agc_level);
        /* Not its voice-activity detector: speexdsp's own warning calls it "a
         * hack pending a complete rewrite". Speaking is judged by level below. */
        /* The residual-echo suppressor stays off, as it does for voice input: in
         * the ERLE harness's double-talk it took the voice with the echo. */
        speex_preprocess_ctl(pre, SPEEX_PREPROCESS_SET_DEREVERB, &off);
    }
    ocm_opusenc *enc = ocm_opusenc_open_voice(KBPS);
    int16_t frame[FRAME], ref[FRAME];
    uint8_t opus[OCM_OPUS_MAX_PACKET];
    size_t have = 0;
    int64_t frame_pts = 0, next_tick = now_ms();
    uint32_t frame_no = 0;
    int loss_told = -1;
    int64_t last_state = 0;
    atomic_store(&e->reopen_mic, 1);
    while (!atomic_load(&e->stop)) {
        if (!e->opts.source && atomic_exchange(&e->reopen_mic, 0)) {
            if (mic) ocv_audio_close(mic);
            int err = 0;
            mic = ocv_audio_capture_open(e->mic_id[0] ? e->mic_id : NULL, OCM_VOICE_RATE, 1, &err);
            atomic_store(&e->mic_error, mic ? 0 : err);
            have = 0;
        }
        if (e->opts.source) {
            int64_t t = now_ms();
            if (t < next_tick) { nap((int)(next_tick - t)); continue; }
            next_tick += 20;
            e->opts.source(e->opts.io_ctx, frame, FRAME);
            frame_pts = ocv_media_clock_us();
        } else if (mic) {
            int64_t pts = 0;
            size_t got = ocv_audio_capture_read(mic, frame + have, FRAME - have, &pts);
            if (got == 0) { nap(5); continue; }
            if (have == 0) frame_pts = pts;
            have += got;
            if (have < FRAME) continue;
            have = 0;
        } else {
            nap(20);                          /* no microphone: listening only */
            continue;
        }
        /* The call's own sound out first -- it plays through the device layer,
         * so the reference holds it -- then noise and level. */
        ocv_audio_reference(frame_pts, ref, FRAME);
        proc->process(ps, frame, ref, FRAME);
        if (pre && atomic_load(&e->ns)) speex_preprocess_run(pre, frame);
        int lvl = peak(frame, FRAME);
        atomic_store(&e->mic_level, lvl);
        uint32_t f = frame_no++;
        /* What a camera frame captured now is stamped with (lip sync). */
        atomic_store(&e->mic_pts_us, frame_pts);
        atomic_store(&e->mic_frame, f);
        int open = (!atomic_load(&e->muted) || atomic_load(&e->ptt)) && !atomic_load(&e->rec_gate);
#ifdef OC_HARNESS
        /* The test tone, once echo cancelling and noise suppression have
         * adapted to the far end's sound as the network delivered it, sits near
         * the line: any sound with the microphone open is speech, as the
         * level beside it is any sound. */
        atomic_store(&e->speaking, open && lvl > 0);
#else
        atomic_store(&e->speaking, open && lvl > SPEAK_LEVEL);
#endif
        /* The transcript hears what the call sends, and nothing while muted. */
        ocs_mutex_lock(&e->heard_mu);
        if (e->heard) e->heard(e->heard_ctx, open ? frame : NULL);
        ocs_mutex_unlock(&e->heard_mu);
        if (!open) {
            int64_t t = now_ms();
            if (t - last_state >= 1000) {
                send_state(e, (uint8_t)(OCC_STATE_MUTED | atomic_load(&e->sig_flags)));
                last_state = t;
            }
            continue;
        }
        if (!enc) continue;
        int pct = atomic_load(&e->loss_pct);
        if (pct != loss_told) { ocm_opusenc_set_loss(enc, pct < 5 ? 5 : pct); loss_told = pct; }
        int n = ocm_opusenc_encode_voice(enc, frame, opus, sizeof opus);
        if (n > 2) send_frame(e, f, opus, n);    /* 2 bytes or fewer: DTX silence */
    }
    if (mic) ocv_audio_close(mic);
    ocm_opusenc_close(enc);
    if (pre) speex_preprocess_state_destroy(pre);
    proc->close(ps);
    return NULL;
}

/* --- playout: jitter buffers -> decoders -> volumes -> mix -> speaker ----------- */

static float gain_of(const occ_call_engine *e, uint64_t user) {
    for (int i = 0; i < e->n_vols; i++) if (e->vols[i].user == user) return e->vols[i].gain;
    return 1.0f;
}

/* Sum with headroom, then a soft knee above -3 dBFS instead of clipping, so a
 * room full of people talking at once gets quieter rather than distorted. */
static int16_t limit(int32_t x) {
    const int32_t knee = 23000;
    int32_t a = x < 0 ? -x : x;
    if (a > knee) {
        int32_t over = a - knee, room = 32767 - knee;
        a = knee + (int32_t)((int64_t)room * over / (over + room));
    }
    return (int16_t)(x < 0 ? -a : a);
}

static void mix_frame(occ_call_engine *e, int16_t *out) {
    int32_t acc[FRAME];
    int16_t pcm[FRAME];
    memset(acc, 0, sizeof acc);
    ocs_mutex_lock(&e->mu);
    int64_t t = now_ms();
    for (int i = 0; i < MAX_PEERS; i++) {
        peer *p = &e->peers[i];
        if (!p->used || !p->dec) continue;
        const uint8_t *d; size_t len;
        int what = occ_jb_get(&p->jb, p->quiet, &d, &len);
        int n = -1;
        if (what == OCC_JB_PACKET)   n = ocm_opusdec_decode_frame(p->dec, d, len, 0, pcm, FRAME);
        else if (what == OCC_JB_FEC) n = ocm_opusdec_decode_frame(p->dec, d, len, 1, pcm, FRAME);
        else if (what == OCC_JB_PLC) n = ocm_opusdec_decode_frame(p->dec, NULL, 0, 0, pcm, FRAME);
        if (n != FRAME) { p->level = 0; p->quiet = 1; continue; }
        int lvl = peak(pcm, FRAME);
        p->level = lvl;
        p->quiet = lvl < SPEAK_LEVEL / 3;
        if (lvl > SPEAK_LEVEL && what == OCC_JB_PACKET) p->speaking_until = t + SPEAK_HOLD;
        float g = gain_of(e, p->user);
        for (int k = 0; k < FRAME; k++) acc[k] += (int32_t)(pcm[k] * g);
    }
    ocs_mutex_unlock(&e->mu);
    for (int k = 0; k < FRAME; k++) out[k] = limit(acc[k]);
}

static void *play_main(void *arg) {
    occ_call_engine *e = arg;
    ocv_audio_dev *spk = NULL;
    int16_t out[FRAME];
    int64_t next_tick = now_ms();
    atomic_store(&e->reopen_spk, 1);
    while (!atomic_load(&e->stop)) {
        if (!e->opts.sink && atomic_exchange(&e->reopen_spk, 0)) {
            if (spk) ocv_audio_close(spk);
            int err = 0;
            spk = ocv_audio_playback_open(e->spk_id[0] ? e->spk_id : NULL, OCM_VOICE_RATE, 1, &err);
            atomic_store(&e->spk_error, spk ? 0 : err);
        }
        if (e->opts.sink) {
            int64_t t = now_ms();
            if (t < next_tick) { nap((int)(next_tick - t)); continue; }
            next_tick += 20;
            mix_frame(e, out);
            e->opts.sink(e->opts.io_ctx, out, FRAME);
            continue;
        }
        /* The device's consumption is the clock: keep 60 ms queued ahead of it
         * and make a frame whenever it drops below. */
        if (!spk) { mix_frame(e, out); nap(20); continue; }
        if (ocv_audio_playback_queued(spk) >= 3 * FRAME) { nap(5); continue; }
        mix_frame(e, out);
        ocv_audio_playback_write(spk, out, FRAME);
    }
    if (spk) ocv_audio_close(spk);
    return NULL;
}

/* --- sharing a screen: capture -> still? -> fit -> VP9 -> fragments --------------- */

typedef struct { occ_call_engine *e; int w, h; } share_ctx;

static void share_packet(void *ctx, const ocm_packet *pk) {
    share_ctx *sc = ctx;
    occ_call_engine *e = sc->e;
    ocs_mutex_lock(&e->share_mu);
    occ_share_tx_frame(&e->stx, pk->data, pk->len, pk->keyframe, sc->w, sc->h, now_ms(), share_emit, e);
    ocs_mutex_unlock(&e->share_mu);
}

static void *share_main(void *arg) {
    occ_call_engine *e = arg;
    ocs_mutex_lock(&e->share_mu);
    char dev[256];
    snprintf(dev, sizeof dev, "%s", e->share_dev);
    int mw = e->share_max_w, mh = e->share_max_h;
    ocs_mutex_unlock(&e->share_mu);
    int err = 0;
    ocv_capture *cap = ocv_capture_open_screen(dev, mw, mh, OCC_SHARE_FPS, &err);
    if (cap && (err = ocv_capture_start(cap)) != OCV_CAP_OK) { ocv_capture_close(cap); cap = NULL; }
    if (!cap) {
        ocs_mutex_lock(&e->share_mu);
        e->share_error = err ? err : OCV_CAP_FAILED;
        e->share_want = 0;
        ocs_mutex_unlock(&e->share_mu);
        return NULL;
    }
    ocm_vp9enc *enc = NULL;
    ocm_frame scaled = { 0 };
    share_ctx sc = { e, 0, 0 };
    int small = 0, was_confirmed = 0, sent_in_sec = 0;
    uint64_t last_hash = 0;
    int64_t last_sent = 0, sec_at = now_ms();
    while (!atomic_load(&e->share_stop) && !atomic_load(&e->stop)) {
        ocm_frame f;
        int rc = ocv_capture_next(cap, &f, 100);
        if (rc < 0) {
            ocs_mutex_lock(&e->share_mu);
            e->share_error = rc;
            ocs_mutex_unlock(&e->share_mu);
            break;
        }
        int64_t t = now_ms();
        if (t - sec_at >= 1000) {
            ocs_mutex_lock(&e->share_mu);
            e->share_fps_now = sent_in_sec;
            ocs_mutex_unlock(&e->share_mu);
            sent_in_sec = 0;
            sec_at = t;
        }
        if (rc == 0) continue;
        ocs_mutex_lock(&e->share_mu);
        int confirmed = e->share_confirmed;
        if (confirmed && !was_confirmed) occ_share_tx_restart(&e->stx, t);
        int want_key = confirmed && occ_share_tx_want_keyframe(&e->stx, t);
        int kbps = confirmed ? occ_share_tx_kbps(&e->stx, t) : OCC_SHARE_KBPS_START;
        ocs_mutex_unlock(&e->share_mu);
        if (!confirmed) { was_confirmed = 0; continue; }   /* the daemon has not named us yet */
        /* A still screen goes twice a second -- what arrives sharpens, and a
         * frame lost to a still screen is soon replaced -- a moving one at the
         * capture's rate. */
        uint64_t h = occ_share_frame_hash((const uint8_t *const *)f.plane, f.stride, f.width, f.height);
        if (was_confirmed && !want_key && h == last_hash && t - last_sent < OCC_SHARE_STILL_MS) continue;
        int w, hh;
        occ_share_pick_size(f.width, f.height, kbps, &small, &w, &hh);
        if (!enc || w != sc.w || hh != sc.h) {
            ocm_vp9enc_close(enc);
            ocv_frame_free(&scaled);
            enc = ocm_vp9enc_open_share(w, hh, (unsigned)kbps);
            if (!enc || ((w != f.width || hh != f.height) && ocv_frame_alloc(&scaled, w, hh) != 0)) {
                ocm_vp9enc_close(enc);
                enc = NULL;
                break;
            }
            sc.w = w; sc.h = hh;
            want_key = 1;
            ocs_mutex_lock(&e->share_mu);
            e->share_w = w; e->share_h = hh;
            ocs_mutex_unlock(&e->share_mu);
        }
        const ocm_frame *in = &f;
        if (w != f.width || hh != f.height) {
            ocv_i420_fit(&f, &scaled);
            scaled.pts_us = f.pts_us;
            in = &scaled;
        }
        ocm_vp9enc_set_bitrate(enc, (unsigned)kbps);
        if (ocm_vp9enc_encode(enc, in, want_key, share_packet, &sc) != 0) break;
        was_confirmed = 1;
        last_hash = h;
        last_sent = t;
        sent_in_sec++;
    }
    ocm_vp9enc_close(enc);
    ocv_frame_free(&scaled);
    ocv_capture_close(cap);
    ocs_mutex_lock(&e->share_mu);
    e->share_fps_now = 0;
    ocs_mutex_unlock(&e->share_mu);
    return NULL;
}

/* Join the share thread, if there is one. Not with share_mu held. */
static void share_join(occ_call_engine *e) {
    ocs_mutex_lock(&e->share_mu);
    int running = e->share_thread;
    e->share_thread = 0;
    ocs_mutex_unlock(&e->share_mu);
    if (!running) return;
    atomic_store(&e->share_stop, 1);
    ocs_thread_join(e->th_share);
    atomic_store(&e->share_stop, 0);
}

/* --- sending this device's camera: capture -> ladder -> VP9 -> fragments ----------- */

typedef struct { occ_call_engine *e; int w, h; uint32_t aframe; uint8_t *buf; size_t cap; } cam_ctx;

static void cam_packet(void *ctx, const ocm_packet *pk) {
    cam_ctx *cc = ctx;
    occ_call_engine *e = cc->e;
    if (OCC_CAM_PREFIX + pk->len > cc->cap) {
        uint8_t *nb = realloc(cc->buf, OCC_CAM_PREFIX + pk->len);
        if (!nb) return;
        cc->buf = nb; cc->cap = OCC_CAM_PREFIX + pk->len;
    }
    size_t n = occ_cam_frame_put(cc->buf, cc->aframe, pk->data, pk->len);
    ocs_mutex_lock(&e->share_mu);
    occ_share_tx_frame(&e->ctx, cc->buf, n, pk->keyframe, cc->w, cc->h, now_ms(), share_emit, e);
    ocs_mutex_unlock(&e->share_mu);
}

/* The audio frame this device was capturing at `pts_us`: the number its voice
 * carries, so a receiver can show the picture with the voice (lip sync). */
static uint32_t aframe_at(occ_call_engine *e, int64_t pts_us) {
    int64_t mic_pts = atomic_load(&e->mic_pts_us);
    uint32_t f = atomic_load(&e->mic_frame);
    if (!mic_pts) return f;
    int64_t d = pts_us - mic_pts;
    return f + (uint32_t)(int32_t)(d >= 0 ? d / 20000 : -((-d + 19999) / 20000));
}

static void self_view_set(occ_call_engine *e, const ocm_frame *f) {
    ocs_mutex_lock(&e->view_mu);
    if (!f) {
        ocv_frame_free(&e->self_view);
        memset(&e->self_view, 0, sizeof e->self_view);
    } else {
        if (e->self_view.width != f->width || e->self_view.height != f->height) {
            ocv_frame_free(&e->self_view);
            if (ocv_frame_alloc(&e->self_view, f->width, f->height) != 0) memset(&e->self_view, 0, sizeof e->self_view);
        }
        if (e->self_view.width) ocv_frame_copy(&e->self_view, f);
    }
    e->self_seq++;
    ocs_mutex_unlock(&e->view_mu);
}

static void cam_out_free(cam_out_st *st) {
    ocv_frame_free(&st->out);
    memset(&st->out, 0, sizeof st->out);
    sg_blur_free(st->blur);
    st->blur = NULL;
}

/* A captured frame as it goes out at w x h: fitted to that size and, with the
 * blur on, a copy of it with the background blurred (REQ-428, CALLS.md §7.9), which is
 * then the preview too; the frame itself when it is that size and the blur is
 * off. The capture's frame is never written. NULL when memory ran out. Only
 * the camera thread (or, with none running, a test) calls this. */
static const ocm_frame *cam_frame_out(occ_call_engine *e, const ocm_frame *f, int w, int h) {
    cam_out_st *st = &e->cam_out;
    int blur = atomic_load(&e->cam_blur);
    if (!blur && st->blur) {
        sg_blur_free(st->blur);                   /* its model's memory, back while it is off */
        st->blur = NULL;
    }
    if (!blur && w == f->width && h == f->height) return f;
    if (st->out.width != w || st->out.height != h) {
        ocv_frame_free(&st->out);
        if (ocv_frame_alloc(&st->out, w, h) != 0) {
            memset(&st->out, 0, sizeof st->out);
            return NULL;
        }
    }
    if (w != f->width || h != f->height) ocv_i420_fit(f, &st->out);
    else ocv_frame_copy(&st->out, f);
    st->out.pts_us = f->pts_us;
    if (blur) {
        if (!st->blur) st->blur = sg_blur_new(sg_model_builtin());
        /* without the model the frame goes out as it is, never unblurred by
         * surprise in the preview: the preview is what goes out */
        if (st->blur)
            sg_blur_i420(st->blur, st->out.plane[0], st->out.stride[0], st->out.plane[1], st->out.stride[1],
                         st->out.plane[2], st->out.stride[2], w, h, blur, NULL);
        self_view_set(e, &st->out);
    }
    return &st->out;
}

static void *cam_main(void *arg) {
    occ_call_engine *e = arg;
    ocs_mutex_lock(&e->share_mu);
    char dev[256];
    snprintf(dev, sizeof dev, "%s", e->cam_dev);
    int mw = e->cam_max_w, mh = e->cam_max_h, mfps = e->cam_max_fps;
    ocs_mutex_unlock(&e->share_mu);
    int err = 0;
    ocv_capture *cap = ocv_capture_open(dev[0] ? dev : NULL, mw, mh, mfps, &err);
    if (cap && (err = ocv_capture_start(cap)) != OCV_CAP_OK) { ocv_capture_close(cap); cap = NULL; }
    if (!cap) {
        ocs_mutex_lock(&e->share_mu);
        e->cam_error = err ? err : OCV_CAP_FAILED;
        e->cam_want = 0;
        ocs_mutex_unlock(&e->share_mu);
        return NULL;
    }
    ocm_vp9enc *enc = NULL;
    cam_ctx cc = { e, 0, 0, 0, NULL, 0 };
    occ_cam_ladder ladder;
    occ_cam_ladder_init(&ladder, now_ms());
    int was_confirmed = 0, sent_in_sec = 0;
    int64_t last_sent = 0, sec_at = now_ms();
    while (!atomic_load(&e->cam_stop) && !atomic_load(&e->stop)) {
        ocm_frame f;
        int rc = ocv_capture_next(cap, &f, 100);
        if (rc < 0) {
            ocs_mutex_lock(&e->share_mu);
            e->cam_error = rc;
            ocs_mutex_unlock(&e->share_mu);
            break;
        }
        int64_t t = now_ms();
        if (t - sec_at >= 1000) {
            ocs_mutex_lock(&e->share_mu);
            e->cam_fps_now = sent_in_sec;
            ocs_mutex_unlock(&e->share_mu);
            sent_in_sec = 0;
            sec_at = t;
        }
        if (rc == 0) continue;
        int blur = atomic_load(&e->cam_blur);
        if (!blur) self_view_set(e, &f);              /* the preview, whatever goes out */
        ocs_mutex_lock(&e->share_mu);
        int confirmed = e->cam_confirmed;
        if (confirmed && !was_confirmed) { occ_share_tx_restart(&e->ctx, t); occ_cam_ladder_init(&ladder, t); }
        int want_key = confirmed && occ_share_tx_want_keyframe(&e->ctx, t);
        int kbps = confirmed ? occ_share_tx_kbps(&e->ctx, t) : OCC_CAM_KBPS_START;
        ocs_mutex_unlock(&e->share_mu);
        if (!confirmed || atomic_load(&e->rec_gate)) {
            /* the roster does not mark it on yet, or the recording is not
             * acknowledged: nothing out, but the preview, blurred as it would go */
            if (blur) cam_frame_out(e, &f, f.width, f.height);
            was_confirmed = 0;
            continue;
        }
        int w, h, fps;
        int step = occ_cam_ladder_pick(&ladder, kbps, t, f.width, f.height, mw, mh, mfps, &w, &h, &fps);
        /* The step's frame rate: a frame no sooner than its interval allows,
         * less a few ms for the capture's own timing. */
        if (was_confirmed && !want_key && t - last_sent < 1000 / fps - 5) continue;
        if (!enc || w != cc.w || h != cc.h) {
            ocm_vp9enc_close(enc);
            enc = ocm_vp9enc_open_camera(w, h, 30, (unsigned)kbps);
            if (!enc) {
                ocm_vp9enc_close(enc);
                enc = NULL;
                ocs_mutex_lock(&e->share_mu);
                e->cam_error = OCV_CAP_FAILED;
                ocs_mutex_unlock(&e->share_mu);
                break;
            }
            cc.w = w; cc.h = h;
            want_key = 1;
        }
        ocs_mutex_lock(&e->share_mu);
        e->cam_w = w; e->cam_h = h; e->cam_fps = fps; e->cam_step = step;
        ocs_mutex_unlock(&e->share_mu);
        const ocm_frame *in = cam_frame_out(e, &f, w, h);
        if (!in) {
            ocs_mutex_lock(&e->share_mu);
            e->cam_error = OCV_CAP_FAILED;
            ocs_mutex_unlock(&e->share_mu);
            break;
        }
        cc.aframe = aframe_at(e, f.pts_us);
        ocm_vp9enc_set_bitrate(enc, (unsigned)kbps);
        if (ocm_vp9enc_encode(enc, in, want_key, cam_packet, &cc) != 0) break;
        was_confirmed = 1;
        last_sent = t;
        sent_in_sec++;
    }
    ocm_vp9enc_close(enc);
    cam_out_free(&e->cam_out);
    free(cc.buf);
    ocv_capture_close(cap);                            /* the camera is released at once */
    self_view_set(e, NULL);
    ocs_mutex_lock(&e->share_mu);
    e->cam_fps_now = 0;
    ocs_mutex_unlock(&e->share_mu);
    return NULL;
}

/* Join the camera thread, if there is one. Not with share_mu held. */
static void cam_join(occ_call_engine *e) {
    ocs_mutex_lock(&e->share_mu);
    int running = e->cam_thread;
    e->cam_thread = 0;
    ocs_mutex_unlock(&e->share_mu);
    if (!running) return;
    atomic_store(&e->cam_stop, 1);
    ocs_thread_join(e->th_cam);
    atomic_store(&e->cam_stop, 0);
}

/* --- watching someone's share: fragments -> frames -> VP9 -> the frontend ---------- */

static void view_clear(occ_call_engine *e) {
    ocs_mutex_lock(&e->view_mu);
    ocv_frame_free(&e->view);
    memset(&e->view, 0, sizeof e->view);
    e->view_seq++;
    ocs_mutex_unlock(&e->view_mu);
}

/* --- watching the others' cameras: fragments -> frames -> VP9 -> lip sync ---------- */

/* Whether this device takes `user`'s camera; share_mu held. */
static int subscribed(const occ_call_engine *e, uint64_t user) {
    if (e->sub_all) return 1;
    for (int i = 0; i < e->n_subs; i++) if (e->subs[i] == user) return 1;
    return 0;
}

/* Publish `f` as `user`'s newest picture in slot `i`, or (f NULL) say it is gone. */
static void cam_publish(occ_call_engine *e, int i, uint64_t user, const ocm_frame *f) {
    ocs_mutex_lock(&e->view_mu);
    cam_pic *v = &e->cam_view[i];
    if (v->user != user || !f) {
        ocv_frame_free(&v->f);
        memset(&v->f, 0, sizeof v->f);
        v->width = v->height = 0;
    }
    v->user = user;
    if (f) {
        if (v->f.width != f->width || v->f.height != f->height) {
            ocv_frame_free(&v->f);
            if (ocv_frame_alloc(&v->f, f->width, f->height) != 0) memset(&v->f, 0, sizeof v->f);
        }
        if (v->f.width) { ocv_frame_copy(&v->f, f); v->width = f->width; v->height = f->height; }
    }
    v->seq++;
    ocs_mutex_unlock(&e->view_mu);
}

/* What of `user`'s voice is playing here: nonzero while it is, with the last
 * frame played. */
static int voice_of(occ_call_engine *e, uint64_t user, uint32_t *played) {
    ocs_mutex_lock(&e->mu);
    peer *p = peer_of(e, user);
    int voice = p && p->jb.started && !p->jb.idle;
    *played = p ? p->jb.play - 1 : 0;
    ocs_mutex_unlock(&e->mu);
    return voice;
}

static void cam_dec_reset(cam_dec *d) {
    if (d->dec) ocm_vp9dec_close(d->dec);
    for (int i = 0; i < CAM_QUEUE; i++) free(d->q[i].data);
    memset(d, 0, sizeof *d);
}

/* Decode the oldest waiting frame, and show it unless `show` is 0 -- a frame too
 * late to show is still decoded, for the frames after it. 1 shown, 0 not, -1 the
 * decoder failed. */
static int cam_take(occ_call_engine *e, int i, cam_dec *d, int show) {
    cam_pending *f = &d->q[d->q_head];
    d->q_head = (d->q_head + 1) % CAM_QUEUE;
    d->q_n--;
    const uint8_t *vp9; size_t vn; uint32_t aframe;
    if (occ_cam_frame_get(f->data, f->len, &aframe, &vp9, &vn) != 0) return -1;
    if (!d->dec && !(d->dec = ocm_vp9dec_open())) return -1;
    ocm_frame out;
    int rc = ocm_vp9dec_decode(d->dec, vp9, vn, 0, &out);
    if (rc < 0) return -1;
    if (rc == 0 && show) { cam_publish(e, i, d->user, &out); return 1; }
    return 0;
}

/* One camera's turn in the view thread: ask for what is missing, report, queue
 * what has come in order, and decode and show each frame when its sender's voice
 * reaches it. Called and returns without share_mu. */
static void cam_view_one(occ_call_engine *e, int i, cam_dec *d, int64_t t) {
    ocs_mutex_lock(&e->share_mu);
    cam_rx *c = &e->cams[i];
    int live = c->used && c->on && subscribed(e, c->user);
    if (!live || d->user != c->user || d->gen != c->gen) {
        int had = d->dec != NULL || d->q_n;
        uint64_t was = d->user;
        cam_dec_reset(d);
        if (live) { d->user = c->user; d->gen = c->gen; }
        ocs_mutex_unlock(&e->share_mu);
        if (had && !live) cam_publish(e, i, was, NULL);
        if (!live) return;
        ocs_mutex_lock(&e->share_mu);
    }
    uint64_t user = c->user;
    occ_share_rx_poll(&c->rx, t, share_emit, e);
    if (t - c->report_ms >= OCC_SHARE_REPORT_MS) {
        /* Loss over every type this sender sends, by its SFrame counter, and the
         * camera's own bytes. */
        int permille = 0;
        uint32_t kbps = 0;
        int64_t span = c->report_ms ? t - c->report_ms : OCC_SHARE_REPORT_MS;
        ocs_mutex_lock(&e->mu);
        peer *p = peer_of(e, user);
        if (p) {
            uint32_t got = p->packets - p->cam_rep_packets, lost = p->lost - p->cam_rep_lost;
            permille = got + lost ? (int)(lost * 1000u / (got + lost)) : 0;
            kbps = (uint32_t)(p->cam_bytes * 8 / (uint64_t)(span > 0 ? span : 1));
            p->cam_rep_packets = p->packets;
            p->cam_rep_lost = p->lost;
            p->cam_bytes = 0;
        }
        ocs_mutex_unlock(&e->mu);
        uint8_t pkt[OCC_SHARE_CTL_MAX];
        if (p) share_emit(e, pkt, occ_share_ctl_report(pkt, OCC_CALLPKT_CAMERA, user, permille, kbps));
        c->report_ms = t;
    }
    uint32_t gen = c->gen;
    int shown = 0, dropped = 0, held = 0, failed = 0;
    for (;;) {
        const uint8_t *data; size_t len; int key, w, h; uint32_t fno;
        if (!occ_share_rx_next(&c->rx, &data, &len, &key, &w, &h, &fno)) break;
        uint32_t aframe; const uint8_t *vp9; size_t vn;
        if (occ_cam_frame_get(data, len, &aframe, &vp9, &vn) != 0) { failed = 1; break; }
        ocs_mutex_unlock(&e->share_mu);
        /* Full: the oldest goes now, shown, to make room. */
        if (d->q_n == CAM_QUEUE) {
            int r = cam_take(e, i, d, 1);
            if (r < 0) failed = 1; else shown += r;
        }
        ocs_mutex_lock(&e->share_mu);
        if (failed || gen != c->gen) break;
        cam_pending *f = &d->q[(d->q_head + d->q_n) % CAM_QUEUE];
        if (len > f->cap) {
            uint8_t *nb = realloc(f->data, len);
            if (!nb) break;
            f->data = nb; f->cap = len;
        }
        memcpy(f->data, data, len);
        f->len = len;
        f->aframe = aframe;
        f->since = t;
        d->q_n++;
    }
    ocs_mutex_unlock(&e->share_mu);
    /* Show what the voice has reached, oldest first; a frame ahead of it waits,
     * and those after it with it. */
    uint32_t played = 0;
    int voice = d->q_n ? voice_of(e, user, &played) : 0;
    while (d->q_n && !failed) {
        cam_pending *f = &d->q[d->q_head];
        int what = occ_cam_sync(f->aframe, voice, played, t - f->since);
        if (what == OCC_CAM_HOLD) break;
        int waited = t > f->since;
        int r = cam_take(e, i, d, what == OCC_CAM_SHOW);
        if (r < 0) failed = 1;
        else if (r) { shown++; held += waited; }
        else dropped++;
    }
    ocs_mutex_lock(&e->share_mu);
    if (gen == c->gen) {
        c->frames += (uint32_t)shown;
        c->dropped += (uint32_t)dropped;
        c->held += (uint32_t)held;
        if (failed) {
            c->errors++;
            occ_share_rx_need_key(&c->rx);
            /* What waits depends on what failed: nothing of it decodes now. */
            while (d->q_n) { d->q_head = (d->q_head + 1) % CAM_QUEUE; d->q_n--; }
            if (d->dec) { ocm_vp9dec_close(d->dec); d->dec = NULL; }
        }
    }
    ocs_mutex_unlock(&e->share_mu);
}

static void *view_main(void *arg) {
    occ_call_engine *e = arg;
    ocm_vp9dec *dec = NULL;
    uint32_t gen = 0;
    uint8_t *buf = NULL;
    size_t cap = 0;
    cam_dec *cd = calloc(MAX_PEERS, sizeof *cd);
    while (!atomic_load(&e->stop)) {
        nap(5);
        int64_t t = now_ms();
        for (int i = 0; cd && i < MAX_PEERS; i++) cam_view_one(e, i, &cd[i], t);
        /* A hand up or be right back, said about once a second while it holds,
         * whatever the microphone is doing (CALLS.md §5.8). */
        if (e->active && atomic_load(&e->sig_flags) && t - e->sig_sent_ms >= 1000) {
            e->sig_sent_ms = t;
            send_state(e, state_flags(e));
        }
        ocs_mutex_lock(&e->share_mu);
        uint64_t sharer = e->sharer;
        /* This device's share: its say on drawing, every OCC_STROKE_STATE_MS, so
         * whoever joins later hears it. */
        uint8_t dpkt[OCC_STROKE_PKT_MAX];
        size_t dn = 0;
        if (e->share_confirmed && t - e->draw_state_ms >= OCC_STROKE_STATE_MS) {
            occ_stroke_pkt sp;
            memset(&sp, 0, sizeof sp);
            sp.sharer = e->self_user;
            sp.flags = (uint8_t)(OCC_STROKE_STATE | (e->draw_mine ? OCC_STROKE_ALLOW : 0));
            dn = occ_stroke_encode(&sp, dpkt, sizeof dpkt);
            e->draw_state_ms = t;
        }
        if (!sharer || sharer == e->self_user) {
            ocs_mutex_unlock(&e->share_mu);
            if (dn) send_pt(e, dpkt, dn);
            if (dec) { ocm_vp9dec_close(dec); dec = NULL; }
            continue;
        }
        if (dec && gen != e->rx_gen) { ocm_vp9dec_close(dec); dec = NULL; }
        gen = e->rx_gen;
        occ_share_rx_poll(&e->srx, t, share_emit, e);
        if (t - e->report_ms >= OCC_SHARE_REPORT_MS) {
            /* What arrived from the sharer since the last report, by its SFrame
             * counter -- every type shares it, so a gap is loss of any of them. */
            int permille = 0;
            uint32_t kbps = 0;
            ocs_mutex_lock(&e->mu);
            peer *p = peer_of(e, sharer);
            if (p) {
                uint32_t got = p->packets - p->rep_packets, lost = p->lost - p->rep_lost;
                permille = got + lost ? (int)(lost * 1000u / (got + lost)) : 0;
                kbps = (uint32_t)(p->video_bytes * 8 / (uint64_t)(t - e->report_ms > 0 ? t - e->report_ms : 1));
                p->rep_packets = p->packets;
                p->rep_lost = p->lost;
                p->video_bytes = 0;
            }
            ocs_mutex_unlock(&e->mu);
            uint8_t pkt[OCC_SHARE_CTL_MAX];
            if (p) share_emit(e, pkt, occ_share_ctl_report(pkt, OCC_CALLPKT_VIDEO, sharer, permille, kbps));
            e->report_ms = t;
        }
        for (;;) {
            const uint8_t *d; size_t len; int key, w, h; uint32_t fno;
            if (!occ_share_rx_next(&e->srx, &d, &len, &key, &w, &h, &fno)) break;
            if (len > cap) {
                uint8_t *nb = realloc(buf, len);
                if (!nb) break;
                buf = nb; cap = len;
            }
            memcpy(buf, d, len);
            ocs_mutex_unlock(&e->share_mu);
            if (!dec) dec = ocm_vp9dec_open();
            ocm_frame out;
            int rc = dec ? ocm_vp9dec_decode(dec, buf, len, 0, &out) : -1;
            if (rc == 0) {
                ocs_mutex_lock(&e->view_mu);
                if (e->view.width != out.width || e->view.height != out.height) {
                    ocv_frame_free(&e->view);
                    if (ocv_frame_alloc(&e->view, out.width, out.height) != 0) memset(&e->view, 0, sizeof e->view);
                }
                if (e->view.width) {
                    ocv_frame_copy(&e->view, &out);
                    e->view_seq++;
                    e->view_frame_no = fno;
                }
                ocs_mutex_unlock(&e->view_mu);
            }
            ocs_mutex_lock(&e->share_mu);
            if (gen != e->rx_gen) break;               /* someone else shares now */
            if (rc < 0) { e->view_errors++; occ_share_rx_need_key(&e->srx); break; }
        }
        ocs_mutex_unlock(&e->share_mu);
    }
    if (dec) ocm_vp9dec_close(dec);
    for (int i = 0; cd && i < MAX_PEERS; i++) cam_dec_reset(&cd[i]);
    free(cd);
    free(buf);
    return NULL;
}

static void m_sharer(void *ctx, uint64_t user) {
    occ_call_engine *e = ctx;
    ocs_mutex_lock(&e->share_mu);
    int changed = user != e->sharer;
    if (changed) {
        e->sharer = user;
        occ_share_rx_free(&e->srx);
        occ_share_rx_init(&e->srx, user);
        occ_strokes_clear(&e->strokes);        /* another share: nothing drawn on it yet */
        e->draw_allowed = 1;
        if (user) e->srx.plis++;                  /* the keyframe asked for below */
        e->rx_gen++;
        e->report_ms = 0;
    }
    ocs_mutex_unlock(&e->share_mu);
    if (!changed) return;
    view_clear(e);
    /* Another share to show: from its next keyframe, asked for now rather
     * than after a wait for one (CALLS.md §6.5). */
    if (user) {
        uint8_t pkt[OCC_SHARE_CTL_MAX];
        size_t n = occ_share_ctl_pli(pkt, OCC_CALLPKT_VIDEO, user);
        if (n) share_emit(e, pkt, n);
    }
}

static void m_sharing(void *ctx, int on) {
    occ_call_engine *e = ctx;
    ocs_mutex_lock(&e->share_mu);
    e->self_listed = on;
    if (e->share_want) {
        if (on && !e->share_confirmed) { e->share_confirmed = 1; e->draw_state_ms = 0; }
        else if (!on && e->share_confirmed) {
            /* The daemon no longer lists it: this device stops. */
            e->share_confirmed = 0;
            e->share_want = 0;
            e->share_taken = 1;
            atomic_store(&e->share_stop, 1);
        }
    }
    ocs_mutex_unlock(&e->share_mu);
}

/* --- the seam's calls ------------------------------------------------------------- */

static void stop_threads(occ_call_engine *e) {
    share_join(e);          /* even between calls: a share started as one ended */
    cam_join(e);            /* and a camera */
    if (!e->active) return;
    atomic_store(&e->stop, 1);
    ocs_thread_join(e->th_io);
    ocs_thread_join(e->th_cap);
    ocs_thread_join(e->th_play);
    ocs_thread_join(e->th_view);
    ocn_closesock(e->sock);
    e->sock = -1;
    e->active = 0;
    atomic_store(&e->sig_flags, 0);           /* a hand, be right back: this call's, not the next */
    e->hand_at_self = 0;
}

static void forget_call(occ_call_engine *e) {
    for (int i = 0; i < MAX_RXKEYS; i++) if (e->rx[i].used) rxkey_drop(&e->rx[i]);
    for (int i = 0; i < MAX_PEERS; i++) {
        if (e->peers[i].dec) ocm_opusdec_close(e->peers[i].dec);
        memset(&e->peers[i], 0, sizeof e->peers[i]);
    }
    ocx_sframe_key_wipe(&e->tx);
    ocx_sframe_key_wipe(&e->tx_next);
    e->tx_epoch = e->tx_next_epoch = 0;
    e->tx_ctr = 0;
    e->epoch = 0;
    memset(e->token, 0, sizeof e->token);
}

/* Out of the call: nobody is sharing, and this device is not. Not with share_mu
 * held; the threads are stopped. */
static void forget_share(occ_call_engine *e) {
    ocs_mutex_lock(&e->share_mu);
    e->sharer = 0;
    e->share_want = e->share_confirmed = 0;
    occ_share_rx_free(&e->srx);
    occ_share_rx_init(&e->srx, 0);
    occ_strokes_clear(&e->strokes);
    occ_strokes_clear(&e->my_strokes);
    e->draw_allowed = 1;
    e->draw_who = 0;
    e->rx_gen++;
    e->share_fps_now = 0;
    /* And the cameras: this device's is off -- a rejoin or a new call starts
     * with it off, as the daemon's roster does -- and nobody else's is had. */
    e->cam_want = e->cam_confirmed = 0;
    e->cam_fps_now = 0;
    for (int i = 0; i < MAX_PEERS; i++) {
        if (e->cams[i].used) occ_share_rx_free(&e->cams[i].rx);
        memset(&e->cams[i], 0, sizeof e->cams[i]);
    }
    e->sub_all = 1;
    e->n_subs = 0;
    ocs_mutex_unlock(&e->share_mu);
    view_clear(e);
    ocs_mutex_lock(&e->view_mu);
    for (int i = 0; i < MAX_PEERS; i++) {
        ocv_frame_free(&e->cam_view[i].f);
        memset(&e->cam_view[i], 0, sizeof e->cam_view[i]);
    }
    ocs_mutex_unlock(&e->view_mu);
}

static int m_start(void *ctx, const char *host, uint16_t port, const uint8_t *token, size_t token_len,
                   uint64_t self_user, uint8_t self_slot) {
    occ_call_engine *e = ctx;
    stop_threads(e);
    ocs_mutex_lock(&e->mu);
    forget_call(e);
    ocs_mutex_unlock(&e->mu);
    forget_share(e);
    atomic_store(&e->rec_gate, 0);
    atomic_store(&e->rec_first, 1);
    if (!host || !token || token_len == 0 || token_len > sizeof e->token || !port) return -1;

    ocn_sock_startup();
    /* UDP to the relay, IPv4 first and IPv6 when that is what the host is. With
     * no UDP at all -- no address of either family, or no socket -- the call
     * goes by the connection instead, when the client offers that, rather than
     * not at all. */
    int s = occ_engine_relay_socket(host, port, &e->relay, &e->relay_len);
    if (s < 0 && !e->tcp_send) return -1;
    e->sock = s;
    memcpy(e->token, token, token_len);
    e->token_len = token_len;
    e->self_user = self_user;
    e->slot = self_slot;
    ocs_mutex_lock(&e->share_mu);
    e->stx.self = self_user;
    e->ctx.self = self_user;
    ocs_mutex_unlock(&e->share_mu);
    e->seq = 0;
    e->last_send = 0;
    e->last_ka = 0;
    e->started_ms = now_ms();
    e->udp_heard_ms = 0;
    atomic_store(&e->path_lost, 0);
    atomic_store(&e->on_tcp, s < 0);             /* no UDP: on the connection from the start */
    atomic_store(&e->stop, 0);
    atomic_store(&e->sent, 0);
    atomic_store(&e->keepalives, 0);
    atomic_store(&e->loss_pct, 0);
    if (ocv_media_thread_create(&e->th_io, io_main, e) != 0) { ocn_closesock(s); e->sock = -1; return -1; }
    if (ocv_media_thread_create(&e->th_cap, capture_main, e) != 0) {
        atomic_store(&e->stop, 1); ocs_thread_join(e->th_io); ocn_closesock(s); e->sock = -1; return -1;
    }
    if (ocv_media_thread_create(&e->th_play, play_main, e) != 0) {
        atomic_store(&e->stop, 1); ocs_thread_join(e->th_io); ocs_thread_join(e->th_cap);
        ocn_closesock(s); e->sock = -1; return -1;
    }
    if (ocv_media_thread_create(&e->th_view, view_main, e) != 0) {
        atomic_store(&e->stop, 1); ocs_thread_join(e->th_io); ocs_thread_join(e->th_cap);
        ocs_thread_join(e->th_play); ocn_closesock(s); e->sock = -1; return -1;
    }
    e->active = 1;
    return 0;
}

static void m_tcp(void *ctx, int (*send)(void *, uint16_t, uint8_t, const uint8_t *, size_t), void *sctx) {
    occ_call_engine *e = ctx;
    ocs_mutex_lock(&e->mu);
    e->tcp_send = send;
    e->tcp_ctx = sctx;
    ocs_mutex_unlock(&e->mu);
}

/* A packet the relay sent by the connection: the same bytes a datagram carries. */
static void m_rx_tcp(void *ctx, uint64_t sender, uint16_t seq, uint8_t stream, const uint8_t *ct, size_t len) {
    occ_call_engine *e = ctx;
    uint8_t pkt[PACKET_MAX + S2C_HDR];
    if (len + S2C_HDR > sizeof pkt) return;
    for (int i = 0; i < 8; i++) pkt[i] = (uint8_t)(sender >> (56 - 8 * i));
    pkt[8] = (uint8_t)(seq >> 8); pkt[9] = (uint8_t)seq;
    pkt[10] = stream;
    if (len) memcpy(pkt + S2C_HDR, ct, len);
    on_packet(e, pkt, S2C_HDR + len);
}

/* UDP worked and has gone quiet: the path has most likely moved. */
static int m_lost(void *ctx) {
    occ_call_engine *e = ctx;
    return atomic_load(&e->path_lost);
}

static void m_roster(void *ctx, uint32_t epoch, const ocw_call_part *parts, int n) {
    occ_call_engine *e = ctx;
    uint64_t gone[MAX_PEERS];
    int n_gone = 0;
    /* Recorded when the Recorder is in it. Coming into a call that is: gated
     * until acknowledged. Recording started later: a notice, not a gate. Not
     * recorded any more: nothing to acknowledge. */
    int recorded = 0;
    for (int k = 0; k < n; k++) if (parts[k].flags & OCW_CALL_PART_RECORDER) recorded = 1;
    if (atomic_exchange(&e->rec_first, 0)) atomic_store(&e->rec_gate, recorded);
    else if (!recorded) atomic_store(&e->rec_gate, 0);
    ocs_mutex_lock(&e->mu);
    e->epoch = epoch;
    /* Forget whoever left, with every key they gave; welcome whoever came. */
    for (int i = 0; i < MAX_PEERS; i++) {
        peer *p = &e->peers[i];
        if (!p->used) continue;
        int here = 0;
        for (int k = 0; k < n; k++) if (parts[k].user_id == p->user) here = 1;
        if (here) continue;
        for (int r = 0; r < MAX_RXKEYS; r++) if (e->rx[r].used && e->rx[r].user == p->user) rxkey_drop(&e->rx[r]);
        gone[n_gone++] = p->user;
        if (p->dec) ocm_opusdec_close(p->dec);
        memset(p, 0, sizeof *p);
    }
    for (int k = 0; k < n; k++) {
        if (parts[k].user_id == e->self_user) continue;
        peer *p = peer_of(e, parts[k].user_id);
        if (!p) {
            for (int i = 0; i < MAX_PEERS && !p; i++) if (!e->peers[i].used) p = &e->peers[i];
            if (!p) continue;
            memset(p, 0, sizeof *p);
            p->used = 1;
            p->user = parts[k].user_id;
            p->quiet = 1;
            occ_jb_init(&p->jb);
            p->dec = ocm_opusdec_open_rate(OCM_VOICE_RATE);
        }
        p->slot = parts[k].slot;
    }
    ocs_mutex_unlock(&e->mu);
    /* Whoever left no longer holds a share's or a camera's bitrate down. The
     * roster marks whose cameras are on: one that goes on is received from its
     * next keyframe, one that goes off is gone. This device's own goes out once
     * the roster marks it. */
    ocs_mutex_lock(&e->share_mu);
    for (int i = 0; i < n_gone; i++) { occ_share_tx_forget(&e->stx, gone[i]); occ_share_tx_forget(&e->ctx, gone[i]); }
    for (int i = 0; i < MAX_PEERS; i++) {
        cam_rx *c = &e->cams[i];
        if (!c->used) continue;
        int here = 0;
        for (int k = 0; k < n; k++) if (parts[k].user_id == c->user) here = 1;
        if (here) continue;
        occ_share_rx_free(&c->rx);
        memset(c, 0, sizeof *c);
    }
    for (int k = 0; k < n; k++) {
        int on = (parts[k].flags & OCW_CALL_PART_CAMERA) != 0;
        if (parts[k].user_id == e->self_user) { e->cam_confirmed = e->cam_want && on; continue; }
        cam_rx *c = cam_of(e, parts[k].user_id);
        if (!c) {
            for (int i = 0; i < MAX_PEERS && !c; i++) if (!e->cams[i].used) c = &e->cams[i];
            if (!c) continue;
            memset(c, 0, sizeof *c);
            c->used = 1;
            c->user = parts[k].user_id;
            occ_share_rx_init_camera(&c->rx, c->user);
        }
        if (c->on != on) {
            c->on = on;
            occ_share_rx_free(&c->rx);
            occ_share_rx_init_camera(&c->rx, c->user);
            c->gen++;
            c->report_ms = 0;
        }
    }
    ocs_mutex_unlock(&e->share_mu);
}

static void m_tx_key(void *ctx, uint32_t epoch, uint8_t slot, const uint8_t key[OCC_CALL_KEY_LEN]) {
    occ_call_engine *e = ctx;
    ocs_mutex_lock(&e->mu);
    ocx_sframe_key k;
    if (ocx_sframe_key_init(&k, kid_of(epoch, slot), key, OCC_CALL_KEY_LEN) == 0) {
        if (!e->tx.ready) {
            /* The first key of the call: nobody has anything of ours to decrypt
             * yet, so there is nothing to wait for. */
            e->tx = k;
            e->tx_epoch = epoch;
            e->tx_ctr = 0;
        } else {
            ocx_sframe_key_wipe(&e->tx_next);
            e->tx_next = k;
            e->tx_next_epoch = epoch;
            e->tx_next_at = now_ms() + GRACE_MS;
        }
    }
    ocs_mutex_unlock(&e->mu);
}

static void m_rx_key(void *ctx, uint64_t user, uint8_t slot, uint32_t epoch, const uint8_t key[OCC_CALL_KEY_LEN]) {
    occ_call_engine *e = ctx;
    uint64_t kid = kid_of(epoch, slot);
    ocs_mutex_lock(&e->mu);
    if (!rxkey_of(e, kid) && peer_of(e, user)) {
        rxkey *r = NULL;
        for (int i = 0; i < MAX_RXKEYS && !r; i++) if (!e->rx[i].used) r = &e->rx[i];
        if (!r) {
            /* Full: the oldest key of anyone goes first. */
            for (int i = 0; i < MAX_RXKEYS; i++) if (!r || e->rx[i].epoch < r->epoch) r = &e->rx[i];
            rxkey_drop(r);
        }
        if (ocx_sframe_key_init(&r->key, kid, key, OCC_CALL_KEY_LEN) == 0) {
            r->used = 1;
            r->kid = kid;
            r->user = user;
            r->epoch = epoch;
            memset(&r->rw, 0, sizeof r->rw);
            r->expire_ms = 0;
        }
    }
    ocs_mutex_unlock(&e->mu);
}

static void m_stop(void *ctx) {
    occ_call_engine *e = ctx;
    atomic_store(&e->rec_gate, 0);
    atomic_store(&e->rec_first, 0);
    stop_threads(e);
    ocs_mutex_lock(&e->mu);
    forget_call(e);
    ocs_mutex_unlock(&e->mu);
    forget_share(e);
}

/* --- the frontend's calls ------------------------------------------------------- */

/* The transport timers, shortened for a test: OPENCHIME_DEV_CALL_TIMERS is
 * "probe:<ms>,udp_wait:<ms>,udp_lost:<ms>,tcp_probe:<ms>", any subset, read once when an
 * engine is made. Unset, the defaults above; a test of falling back to the
 * connection and back then takes a second rather than fifteen. */
static void call_timers(occ_call_engine *e) {
    e->probe_ms = PROBE_MS; e->udp_wait_ms = UDP_WAIT_MS; e->udp_lost_ms = UDP_LOST_MS;
    e->tcp_probe_ms = TCP_PROBE_MS;
    const char *v = ocs_env_dev("OPENCHIME_DEV_CALL_TIMERS");
    for (const char *p = v; p && *p; ) {
        int *dst = !strncmp(p, "probe:", 6) ? &e->probe_ms :
                   !strncmp(p, "udp_wait:", 9) ? &e->udp_wait_ms :
                   !strncmp(p, "udp_lost:", 9) ? &e->udp_lost_ms :
                   !strncmp(p, "tcp_probe:", 10) ? &e->tcp_probe_ms : NULL;
        const char *c = strchr(p, ':');
        if (dst && c) { long ms = strtol(c + 1, NULL, 10); if (ms > 0 && ms <= 60000) *dst = (int)ms; }
        p = strchr(p, ',');
        if (p) p++;
    }
}

occ_call_engine *occ_call_engine_new(const occ_call_engine_opts *o) {
    occ_call_engine *e = calloc(1, sizeof *e);
    if (e) { e->draw_allowed = 1; e->draw_mine = 1; }
    if (!e) return NULL;
    call_timers(e);
    if (o) e->opts = *o;
    e->opts.mic_id = e->opts.speaker_id = NULL;
    if (o && o->mic_id) snprintf(e->mic_id, sizeof e->mic_id, "%s", o->mic_id);
    if (o && o->speaker_id) snprintf(e->spk_id, sizeof e->spk_id, "%s", o->speaker_id);
    e->sock = -1;
    atomic_store(&e->ns, o ? o->noise_suppression : 1);
    ocs_mutex_init(&e->mu);
    ocs_mutex_init(&e->share_mu);
    ocs_mutex_init(&e->view_mu);
    ocs_mutex_init(&e->heard_mu);
    occ_share_rx_init(&e->srx, 0);
    occ_strokes_clear(&e->strokes);
    occ_strokes_clear(&e->my_strokes);
    e->draw_allowed = 1;
    e->draw_who = 0;
    e->sub_all = 1;
    if (occ_share_tx_init(&e->stx, 0) != 0 || occ_share_tx_init_camera(&e->ctx, 0) != 0) {
        occ_share_tx_free(&e->stx);
        ocs_mutex_destroy(&e->view_mu); ocs_mutex_destroy(&e->share_mu); ocs_mutex_destroy(&e->mu);
        ocs_mutex_destroy(&e->heard_mu);
        free(e);
        return NULL;
    }
    return e;
}

void occ_call_engine_free(occ_call_engine *e) {
    if (!e) return;
    m_stop(e);
    share_join(e);
    cam_join(e);
    cam_out_free(&e->cam_out);
    occ_share_tx_free(&e->stx);
    occ_share_tx_free(&e->ctx);
    occ_share_rx_free(&e->srx);
    ocv_frame_free(&e->view);
    ocv_frame_free(&e->self_view);
    for (int i = 0; i < MAX_PEERS; i++) ocv_frame_free(&e->cam_view[i].f);
    ocs_mutex_destroy(&e->view_mu);
    ocs_mutex_destroy(&e->heard_mu);
    ocs_mutex_destroy(&e->share_mu);
    ocs_mutex_destroy(&e->mu);
    free(e);
}

int occ_call_engine_share_start(occ_call_engine *e, const char *device_id, int max_w, int max_h) {
    share_join(e);
    ocs_mutex_lock(&e->share_mu);
    if (!e->active) { ocs_mutex_unlock(&e->share_mu); return -1; }
    snprintf(e->share_dev, sizeof e->share_dev, "%s", device_id ? device_id : "");
    e->share_max_w = max_w > 0 ? max_w : 1920;
    e->share_max_h = max_h > 0 ? max_h : 1080;
    e->share_want = 1;
    e->share_taken = 0;
    e->share_error = 0;
    e->share_confirmed = e->self_listed;
    occ_strokes_clear(&e->my_strokes);          /* a new share: nothing drawn on it yet */
    e->draw_state_ms = 0;
    e->draw_who = 0;
    e->share_w = e->share_h = 0;
    atomic_store(&e->share_stop, 0);
    int rc = ocv_media_thread_create(&e->th_share, share_main, e);
    if (rc == 0) e->share_thread = 1;
    else e->share_want = 0;
    ocs_mutex_unlock(&e->share_mu);
#ifdef OC_HARNESS
    ocv_media_clock_settle_harness();   /* its first picture is always taken before the daemon is asked, never sometimes */
#endif
    return rc == 0 ? 0 : -1;
}

void occ_call_engine_share_stop(occ_call_engine *e) {
    share_join(e);
    ocs_mutex_lock(&e->share_mu);
    e->share_want = e->share_confirmed = 0;
    ocs_mutex_unlock(&e->share_mu);
}

int occ_call_engine_share_frame(occ_call_engine *e, ocm_frame *dst, uint32_t *seq, uint32_t *frame_no) {
    ocs_mutex_lock(&e->view_mu);
    int rc = 0;
    if (e->view.width && *seq != e->view_seq) {
        if (dst->width != e->view.width || dst->height != e->view.height) {
            ocv_frame_free(dst);
            if (ocv_frame_alloc(dst, e->view.width, e->view.height) != 0) { ocs_mutex_unlock(&e->view_mu); return 0; }
        }
        ocv_frame_copy(dst, &e->view);
        *seq = e->view_seq;
        if (frame_no) *frame_no = e->view_frame_no;
        rc = 1;
    } else if (!e->view.width && *seq != e->view_seq) {
        *seq = e->view_seq;
        rc = -1;                                     /* nothing to show any more */
    }
    ocs_mutex_unlock(&e->view_mu);
    return rc;
}

int occ_call_engine_camera_start(occ_call_engine *e, const char *device_id, int max_w, int max_h, int max_fps) {
    cam_join(e);
    ocs_mutex_lock(&e->share_mu);
    if (!e->active) { ocs_mutex_unlock(&e->share_mu); return -1; }
    snprintf(e->cam_dev, sizeof e->cam_dev, "%s", device_id ? device_id : "");
    e->cam_max_w = max_w > 0 && max_w < 640 ? max_w : 640;
    e->cam_max_h = max_h > 0 && max_h < 480 ? max_h : 480;
    e->cam_max_fps = max_fps > 0 && max_fps < 30 ? max_fps : 30;
    e->cam_want = 1;
    e->cam_error = 0;
    e->cam_w = e->cam_h = e->cam_fps = 0;
    e->cam_step = 0;
    /* A roster already marking it on (turned off and on again quickly) counts. */
    e->cam_confirmed = 0;
    atomic_store(&e->cam_stop, 0);
    int rc = ocv_media_thread_create(&e->th_cam, cam_main, e);
    if (rc == 0) e->cam_thread = 1;
    else e->cam_want = 0;
    ocs_mutex_unlock(&e->share_mu);
#ifdef OC_HARNESS
    ocv_media_clock_settle_harness();   /* its first picture is always taken before the daemon is asked, never sometimes */
#endif
    return rc == 0 ? 0 : -1;
}

void occ_call_engine_camera_stop(occ_call_engine *e) {
    cam_join(e);
    ocs_mutex_lock(&e->share_mu);
    e->cam_want = e->cam_confirmed = 0;
    ocs_mutex_unlock(&e->share_mu);
    self_view_set(e, NULL);
}

_Static_assert((int)OCC_BLUR_LIGHT == (int)SG_BLUR_LIGHT && (int)OCC_BLUR_MEDIUM == (int)SG_BLUR_MEDIUM &&
               (int)OCC_BLUR_HEAVY == (int)SG_BLUR_HEAVY, "the engine hands its strength to segkit as it is");
void occ_call_engine_camera_blur(occ_call_engine *e, int strength) {
    atomic_store(&e->cam_blur, strength > OCC_BLUR_OFF && strength < OCC_BLUR_COUNT ? strength : OCC_BLUR_OFF);
}

#ifdef OC_TEST_SEAMS
int occ_call_engine_camera_seam_frame(occ_call_engine *e, const ocm_frame *f, int w, int h, ocm_frame *out) {
    ocs_mutex_lock(&e->share_mu);
    int running = e->cam_thread;
    ocs_mutex_unlock(&e->share_mu);
    if (running) return -1;
    if (!atomic_load(&e->cam_blur)) self_view_set(e, f);
    const ocm_frame *o = cam_frame_out(e, f, w, h);
    if (!o) return -1;
    if (out->width != w || out->height != h) {
        ocv_frame_free(out);
        if (ocv_frame_alloc(out, w, h) != 0) return -1;
    }
    ocv_frame_copy(out, o);
    return 0;
}
#endif

void occ_call_engine_camera_subscribe(occ_call_engine *e, int all, const uint64_t *users, int n) {
    ocs_mutex_lock(&e->share_mu);
    e->sub_all = all ? 1 : 0;
    e->n_subs = 0;
    for (int i = 0; !all && users && i < n && i < MAX_PEERS; i++) e->subs[e->n_subs++] = users[i];
    ocs_mutex_unlock(&e->share_mu);
}

int occ_call_engine_camera_frame(occ_call_engine *e, uint64_t user, ocm_frame *dst, uint32_t *seq) {
    ocs_mutex_lock(&e->view_mu);
    const ocm_frame *src = NULL;
    uint32_t s = 0;
    int known = 0;
    if (user == e->self_user || !user) {
        src = &e->self_view; s = e->self_seq; known = 1;
    } else {
        for (int i = 0; i < MAX_PEERS; i++)
            if (e->cam_view[i].user == user) { src = &e->cam_view[i].f; s = e->cam_view[i].seq; known = 1; break; }
    }
    int rc = 0;
    if (known && *seq != s) {
        if (src->width) {
            if (dst->width != src->width || dst->height != src->height) {
                ocv_frame_free(dst);
                if (ocv_frame_alloc(dst, src->width, src->height) != 0) { ocs_mutex_unlock(&e->view_mu); return 0; }
            }
            ocv_frame_copy(dst, src);
            rc = 1;
        } else {
            rc = -1;                                  /* no picture any more */
        }
        *seq = s;
    }
    ocs_mutex_unlock(&e->view_mu);
    return rc;
}

void occ_call_engine_set_heard(occ_call_engine *e, occ_heard_fn fn, void *ctx) {
    if (!e) return;
    ocs_mutex_lock(&e->heard_mu);
    e->heard = fn;
    e->heard_ctx = ctx;
    ocs_mutex_unlock(&e->heard_mu);
}

void occ_call_engine_set_mute(occ_call_engine *e, int muted) { atomic_store(&e->muted, muted ? 1 : 0); }
void occ_call_engine_ack_recording(occ_call_engine *e) { if (e) atomic_store(&e->rec_gate, 0); }
int  occ_call_engine_recording_gated(const occ_call_engine *e) {
    return e ? atomic_load(&((occ_call_engine *)e)->rec_gate) : 0;
}
int  occ_call_engine_muted(const occ_call_engine *e) { return atomic_load(&((occ_call_engine *)e)->muted); }
void occ_call_engine_set_ptt(occ_call_engine *e, int held) { atomic_store(&e->ptt, held ? 1 : 0); }
void occ_call_engine_set_noise_suppression(occ_call_engine *e, int on) { atomic_store(&e->ns, on ? 1 : 0); }

void occ_call_engine_set_volume(occ_call_engine *e, uint64_t user_id, float gain) {
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 2.0f) gain = 2.0f;
    ocs_mutex_lock(&e->mu);
    int i = 0;
    while (i < e->n_vols && e->vols[i].user != user_id) i++;
    if (i == e->n_vols) {
        if (e->n_vols == (int)(sizeof e->vols / sizeof e->vols[0])) i = 0;   /* full: reuse the first */
        else e->n_vols++;
    }
    e->vols[i].user = user_id;
    e->vols[i].gain = gain;
    ocs_mutex_unlock(&e->mu);
}

float occ_call_engine_volume(const occ_call_engine *e, uint64_t user_id) {
    occ_call_engine *m = (occ_call_engine *)e;
    ocs_mutex_lock(&m->mu);
    float g = gain_of(m, user_id);
    ocs_mutex_unlock(&m->mu);
    return g;
}

void occ_call_engine_set_devices(occ_call_engine *e, const char *mic_id, const char *speaker_id) {
    ocs_mutex_lock(&e->mu);
    snprintf(e->mic_id, sizeof e->mic_id, "%s", mic_id ? mic_id : "");
    snprintf(e->spk_id, sizeof e->spk_id, "%s", speaker_id ? speaker_id : "");
    ocs_mutex_unlock(&e->mu);
    atomic_store(&e->reopen_mic, 1);
    atomic_store(&e->reopen_spk, 1);
}

void occ_call_engine_stats(occ_call_engine *e, occ_call_stats *out) {
    memset(out, 0, sizeof *out);
    ocs_mutex_lock(&e->mu);
    out->active = e->active;
    out->self_user = e->self_user;
    out->slot = e->slot;
    out->epoch = e->tx.ready ? e->tx_epoch : 0;
    int64_t t = now_ms();
    for (int i = 0; i < MAX_PEERS && out->n_peers < 32; i++) {
        peer *p = &e->peers[i];
        if (!p->used) continue;
        occ_call_peer_stats *s = &out->peers[out->n_peers++];
        s->user_id = p->user;
        s->slot = p->slot;
        s->speaking = p->speaking_until > t;
        s->muted = p->muted_until > t;
        s->hand = p->hand_until > t;
        s->hand_at = s->hand ? p->hand_at : 0;
        s->brb = p->brb_until > t;
        s->react = p->react_until > t ? p->react : 0;
        s->level = p->level;
        s->keyed = rxkey_of(e, kid_of(e->epoch, p->slot)) != NULL;
        s->packets = p->packets;
        s->lost = p->lost;
        s->late = p->jb.late;
        s->fec = p->jb.fec;
        s->plc = p->jb.plc;
        s->undecryptable = p->undecryptable;
        int tm = occ_jb_target_ms(&p->jb);
        if (tm > out->target_ms) out->target_ms = tm;
    }
    ocs_mutex_unlock(&e->mu);
    out->mic_error = atomic_load(&e->mic_error);
    out->speaker_error = atomic_load(&e->spk_error);
    out->muted = atomic_load(&e->muted);
    out->rec_gate = atomic_load(&e->rec_gate);
    out->ptt = atomic_load(&e->ptt);
    out->speaking = atomic_load(&e->speaking);
    out->mic_level = atomic_load(&e->mic_level);
    out->sent = atomic_load(&e->sent);
    out->keepalives = atomic_load(&e->keepalives);
    out->transport = atomic_load(&e->on_tcp) ? 1 : 0;
    out->loss_pct = atomic_load(&e->loss_pct);
    ocs_mutex_lock(&e->share_mu);
    out->sharer = e->sharer;
    out->share_state = !e->share_want ? 0 : e->share_confirmed ? 2 : 1;
    out->share_taken = e->share_taken;
    out->share_error = e->share_error;
    out->share_width = e->share_w;
    out->share_height = e->share_h;
    out->share_fps = e->share_fps_now;
    out->share_kbps = e->stx.kbps;
    out->share_frames = e->stx.frames;
    out->share_keyframes = e->stx.keyframes;
    out->share_resent = e->stx.resent;
    out->share_nacks = e->stx.nacks;
    out->share_plis = e->stx.plis;
    out->share_reports = e->stx.reports;
    out->view_frames = e->srx.frames;
    out->view_nacks = e->srx.nacks;
    out->view_plis = e->srx.plis;
    out->view_skipped = e->srx.skipped;
    out->view_errors = e->view_errors;
    out->camera_state = !e->cam_want ? 0 : e->cam_confirmed ? 2 : 1;
    out->camera_error = e->cam_error;
    out->camera_width = e->cam_w;
    out->camera_height = e->cam_h;
    out->camera_fps = e->cam_fps_now;
    out->camera_fps_target = e->cam_fps;
    out->camera_step = e->cam_step;
    out->camera_kbps = e->ctx.kbps;
    out->camera_frames = e->ctx.frames;
    out->camera_keyframes = e->ctx.keyframes;
    out->camera_resent = e->ctx.resent;
    out->camera_reports = e->ctx.reports;
    out->subscribed_all = e->sub_all;
    for (int k = 0; k < out->n_peers; k++) {
        cam_rx *c = cam_of(e, out->peers[k].user_id);
        if (!c) continue;
        out->peers[k].camera_on = c->on;
        out->peers[k].camera_subscribed = subscribed(e, c->user);
        out->peers[k].cam_frames = c->frames;
        out->peers[k].cam_dropped = c->dropped;
        out->peers[k].cam_held = c->held;
        out->peers[k].cam_errors = c->errors;
        out->peers[k].cam_nacks = c->rx.nacks;
        out->peers[k].cam_plis = c->rx.plis;
    }
    ocs_mutex_unlock(&e->share_mu);
    ocs_mutex_lock(&e->view_mu);
    out->view_width = e->view.width;
    out->view_height = e->view.height;
    out->view_frame_no = e->view_frame_no;
    for (int k = 0; k < out->n_peers; k++)
        for (int i = 0; i < MAX_PEERS; i++)
            if (e->cam_view[i].user == out->peers[k].user_id) {
                out->peers[k].cam_width = e->cam_view[i].width;
                out->peers[k].cam_height = e->cam_view[i].height;
            }
    ocs_mutex_unlock(&e->view_mu);
}

/* ---- drawing on the share (CALLS.md §6.10) ---------------------------------------- */

int occ_call_engine_stroke_send(occ_call_engine *e, uint32_t stroke, uint8_t colour,
                                const uint16_t *x, const uint16_t *y, int n) {
    if (!e || n <= 0 || n > OCC_STROKE_MAX_PTS) return -1;
    occ_stroke_pkt sp;
    memset(&sp, 0, sizeof sp);
    uint8_t pkt[OCC_STROKE_PKT_MAX];
    ocs_mutex_lock(&e->share_mu);
    if (!e->sharer || e->sharer == e->self_user || !e->draw_allowed) { ocs_mutex_unlock(&e->share_mu); return -1; }
    sp.sharer = e->sharer;
    sp.stroke = stroke;
    sp.colour = (uint8_t)(colour % OCC_STROKE_COLOURS);
    sp.n = (uint8_t)n;
    for (int i = 0; i < n; i++) { sp.x[i] = x[i]; sp.y[i] = y[i]; }
    occ_strokes_add(&e->strokes, e->self_user, &sp, (uint64_t)now_ms());   /* one's own, at once */
    size_t len = occ_stroke_encode(&sp, pkt, sizeof pkt);
    ocs_mutex_unlock(&e->share_mu);
    return len && send_pt(e, pkt, len) ? 0 : -1;
}

void occ_call_engine_set_drawing(occ_call_engine *e, int allowed) {
    if (!e) return;
    uint8_t pkt[OCC_STROKE_PKT_MAX];
    size_t len = 0;
    ocs_mutex_lock(&e->share_mu);
    e->draw_mine = allowed ? 1 : 0;
    if (!allowed) { occ_strokes_clear(&e->my_strokes); e->draw_who = 0; }
    if (e->share_confirmed) {
        occ_stroke_pkt sp;
        memset(&sp, 0, sizeof sp);
        sp.sharer = e->self_user;
        sp.flags = (uint8_t)(OCC_STROKE_STATE | (allowed ? OCC_STROKE_ALLOW : OCC_STROKE_CLEAR));
        len = occ_stroke_encode(&sp, pkt, sizeof pkt);
        e->draw_state_ms = now_ms();
    }
    ocs_mutex_unlock(&e->share_mu);
    if (len) send_pt(e, pkt, len);
}

int occ_call_engine_drawing(occ_call_engine *e) {
    if (!e) return 0;
    ocs_mutex_lock(&e->share_mu);
    int on = e->draw_allowed;
    ocs_mutex_unlock(&e->share_mu);
    return on;
}

int occ_call_engine_my_drawing(occ_call_engine *e) {
    if (!e) return 0;
    ocs_mutex_lock(&e->share_mu);
    int on = e->draw_mine;
    ocs_mutex_unlock(&e->share_mu);
    return on;
}

static int strokes_now(occ_call_engine *e, occ_strokes *m, occ_stroke *out, int cap, uint64_t *now) {
    uint64_t t = (uint64_t)now_ms();
    if (now) *now = t;
    ocs_mutex_lock(&e->share_mu);
    occ_strokes_expire(m, t);
    int n = m->n < cap ? m->n : cap;
    memcpy(out, m->s, (size_t)n * sizeof *out);
    ocs_mutex_unlock(&e->share_mu);
    return n;
}

int occ_call_engine_strokes(occ_call_engine *e, occ_stroke *out, int cap, uint64_t *now) {
    return e && out && cap > 0 ? strokes_now(e, &e->strokes, out, cap, now) : 0;
}

int occ_call_engine_my_strokes(occ_call_engine *e, occ_stroke *out, int cap, uint64_t *now) {
    return e && out && cap > 0 ? strokes_now(e, &e->my_strokes, out, cap, now) : 0;
}

uint64_t occ_call_engine_drawer(occ_call_engine *e) {
    if (!e) return 0;
    ocs_mutex_lock(&e->share_mu);
    uint64_t who = e->draw_who && now_ms() - e->draw_who_ms < OCC_STROKE_FADE_MS ? e->draw_who : 0;
    ocs_mutex_unlock(&e->share_mu);
    return who;
}

/* ---- signals in a call (CALLS.md §5.8) -------------------------------------------- */

/* This device's STATE as it stands: muted, and its signals. */
static uint8_t state_flags(occ_call_engine *e) {
    int muted = atomic_load(&e->muted) && !atomic_load(&e->ptt);
    return (uint8_t)((muted ? OCC_STATE_MUTED : 0) | atomic_load(&e->sig_flags));
}

static void sig_set(occ_call_engine *e, int bit, int on) {
    int f = atomic_load(&e->sig_flags);
    int nf = on ? (f | bit) : (f & ~bit);
    if (nf == f) return;
    if (bit == OCC_STATE_HAND) e->hand_at_self = on ? now_ms() : 0;
    atomic_store(&e->sig_flags, nf);
    if (e->active) send_state(e, state_flags(e));   /* said at once */
}

void occ_call_engine_set_hand(occ_call_engine *e, int up) { if (e) sig_set(e, OCC_STATE_HAND, up); }
int  occ_call_engine_hand(const occ_call_engine *e) { return e && (atomic_load(&((occ_call_engine *)e)->sig_flags) & OCC_STATE_HAND); }
void occ_call_engine_set_brb(occ_call_engine *e, int on) { if (e) sig_set(e, OCC_STATE_BRB, on); }
int  occ_call_engine_brb(const occ_call_engine *e) { return e && (atomic_load(&((occ_call_engine *)e)->sig_flags) & OCC_STATE_BRB); }

int occ_call_engine_react(occ_call_engine *e, int index) {
    if (!e || index < 0 || index >= OCC_N_REACTIONS) return -1;
    uint8_t pt[2];
    ocs_mutex_lock(&e->mu);
    int64_t t = now_ms();
    int ok = e->active && occ_react_allow(&e->react_last, t);
    if (ok) { e->react_self = index + 1; e->react_self_until = t + OCC_REACT_SHOW_MS; }
    ocs_mutex_unlock(&e->mu);
    if (!ok) return -1;
    size_t n = occ_react_encode(index, pt, sizeof pt);
    return n && send_pt(e, pt, n) ? 0 : -1;
}

int occ_call_engine_react_self(occ_call_engine *e) {
    if (!e) return 0;
    ocs_mutex_lock(&e->mu);
    int r = e->react_self_until > now_ms() ? e->react_self : 0;
    ocs_mutex_unlock(&e->mu);
    return r;
}

int64_t occ_call_engine_hand_at(const occ_call_engine *e) { return e ? e->hand_at_self : 0; }
