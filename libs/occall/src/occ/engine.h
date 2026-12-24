/* The call's media engine (docs/details/CALLS.md §3, AUDIO.md §2-§4): the microphone
 * through the echo canceller and speexdsp's preprocessor, Opus at 16 kHz with
 * FEC and DTX, SFrame (libs/occrypt/src/ocx/sframe.h) under keys the core hands it, the
 * relay's UDP socket, a jitter buffer and decoder per sender, and the mixer that
 * plays them. It plugs into the core through occ_call_media (callsig.h): the core
 * says when a call starts, who is in it and which keys to use; the frontend says
 * mute, push to talk, volumes and devices, and reads what is going on. */
#ifndef OCC_ENGINE_H
#define OCC_ENGINE_H

#include "occ/share.h"   /* occ_stroke, OCC_REACTIONS */
#include <stddef.h>
#include <stdint.h>

#include "occ/call_media.h"
#include "ocv/media.h"

typedef struct occ_call_engine occ_call_engine;

typedef struct {
    const char *mic_id, *speaker_id;   /* NULL or "" for the defaults */
    int         noise_suppression;     /* noise suppression and automatic gain, 1 on */
    /* Tests: in place of the devices, a source the microphone reads and a sink
     * the speaker writes, each called every 20 ms of real time with
     * OCM_VOICE_FRAME samples at 16 kHz. */
    void (*source)(void *ctx, int16_t *pcm, int n);
    void (*sink)(void *ctx, const int16_t *pcm, int n);
    void  *io_ctx;
} occ_call_engine_opts;

/* The relay's UDP address for a call to `host` (the daemon's host, as the
 * connection reached it) on `port`: IPv4 first -- some networks carry UDP on
 * IPv4 only (AUDIO.md §4) -- and IPv6 when that is all the host has, as
 * an IPv6 address has. 0 with `*ss`/`*len` filled, or -1. */
struct sockaddr_storage;
int occ_call_relay_addr(const char *host, uint16_t port, struct sockaddr_storage *ss, int *len);

/* How a relay's name is looked up in `family` (AF_INET or AF_INET6): 0 with the
 * address in `*ss`/`*len`, or -1. NULL, the system's resolver, which is what
 * there is until one is given. An address is never looked up. */
typedef int (*occ_call_resolver)(void *ctx, const char *host, int family, struct sockaddr_storage *ss, int *len);
void occ_call_set_resolver(occ_call_resolver fn, void *ctx);

occ_call_engine *occ_call_engine_new(const occ_call_engine_opts *o);
/* Stops whatever is running. Remove it from the client first
 * (oca_client_set_call_media(c, NULL, NULL)). */
void occ_call_engine_free(occ_call_engine *e);
/* The seam the core drives; the context is the engine. */
const occ_call_media *occ_call_engine_media(void);

/* Muted sends no audio -- only, once a second, a packet saying it is muted,
 * encrypted like the audio -- and keep-alives. Push to talk held sends while
 * muted. */
/* Signals in a call (CALLS.md §5.8), inside the encryption: this device's
 * hand up or down, be right back on or off, said at once and while they hold;
 * a reaction (an index into OCC_REACTIONS), at most one a second -- -1 when
 * held back or not in a call. The reaction this device just sent, index + 1,
 * while it shows; when its own hand went up. */
void    occ_call_engine_set_hand(occ_call_engine *e, int up);
int     occ_call_engine_hand(const occ_call_engine *e);
void    occ_call_engine_set_brb(occ_call_engine *e, int on);
int     occ_call_engine_brb(const occ_call_engine *e);
int     occ_call_engine_react(occ_call_engine *e, int index);
int     occ_call_engine_react_self(occ_call_engine *e);
int64_t occ_call_engine_hand_at(const occ_call_engine *e);
void  occ_call_engine_set_mute(occ_call_engine *e, int muted);
/* What this device's microphone gives the call, for its transcript (CALLS.md
 * §9): each 20 ms frame (OCM_VOICE_FRAME samples at 16 kHz) after the echo
 * canceller and noise suppression, or NULL for one the call does not send
 * (muted). Called on the capture thread; `fn` NULL stops it, and once this
 * returns no call to the one before is in progress. */
typedef void (*occ_heard_fn)(void *ctx, const int16_t *frame);
void  occ_call_engine_set_heard(occ_call_engine *e, occ_heard_fn fn, void *ctx);
int   occ_call_engine_muted(const occ_call_engine *e);
void  occ_call_engine_set_ptt(occ_call_engine *e, int held);
/* The recording gate (CALLS.md §8). A device that comes into a call already
 * being recorded sends no audio and no camera -- as if muted, and the camera
 * held -- until its user acknowledges "This call is being recorded.": the
 * frontend shows that, and calls ack once they have. One already in the call
 * when recording starts is not gated; its frontend shows the notice from the
 * model's `call.recording`. The gate lifts by itself if recording stops. */
void  occ_call_engine_ack_recording(occ_call_engine *e);
int   occ_call_engine_recording_gated(const occ_call_engine *e);
/* One person's volume, 0 (silent) to 2 (twice as loud); 1 is as sent. Kept for
 * that person across calls for the life of the engine. */
void  occ_call_engine_set_volume(occ_call_engine *e, uint64_t user_id, float gain);
float occ_call_engine_volume(const occ_call_engine *e, uint64_t user_id);
/* The devices: used from the next call, and at once in this one. */
void  occ_call_engine_set_devices(occ_call_engine *e, const char *mic_id, const char *speaker_id);
void  occ_call_engine_set_noise_suppression(occ_call_engine *e, int on);

/* Share a screen or window (REQ-161): `device_id` from ocv_capture_list_screens,
 * fitted inside max_w×max_h (0: 1920×1080). The source opens now; frames go out
 * once the daemon names this device the sharer, so the frontend also sends
 * oca_client_call_share(c, channel, 1). Someone else starting to share stops this
 * one (share_taken in the stats). 0, or -1 when not in a call. */
int   occ_call_engine_share_start(occ_call_engine *e, const char *device_id, int max_w, int max_h);
/* Stop sharing; the frontend also sends oca_client_call_share(c, channel, 0). */
void  occ_call_engine_share_stop(occ_call_engine *e);
/* The newest frame of someone else's share, copied into `dst` (allocated or
 * resized here; ocv_frame_free it) when it is newer than `*seq`: 1 with `*seq`
 * and `*frame_no` (the sharer's frame number) updated; 0 if nothing new; -1 once
 * the share has gone, so the frontend stops showing it. */
int   occ_call_engine_share_frame(occ_call_engine *e, ocm_frame *dst, uint32_t *seq, uint32_t *frame_no);
/* Drawing on a share (CALLS.md §6.10). A viewer's stroke `stroke`, `n` points of
 * it (at most OCC_STROKE_MAX_PTS) in the share's normalised coordinates, in
 * `colour`: kept here and sent; -1 when nobody else is sharing or the sharer
 * has drawing off. */
int      occ_call_engine_stroke_send(occ_call_engine *e, uint32_t stroke, uint8_t colour,
                                     const uint16_t *x, const uint16_t *y, int n);
/* As the sharer: allow drawing, or not (which clears every stroke); said to
 * everyone now and every OCC_STROKE_STATE_MS while sharing. On by default. */
void     occ_call_engine_set_drawing(occ_call_engine *e, int allowed);
/* Whether drawing is allowed on the share this device watches, the sharer's say
 * as heard; and on its own share, as set. */
int      occ_call_engine_drawing(occ_call_engine *e);
int      occ_call_engine_my_drawing(occ_call_engine *e);
/* The strokes to draw now on the share this device watches, at most `cap`,
 * faded ones gone; `*now` the clock occ_stroke_segs is to be asked with. And
 * those the others draw on its own share, which may go on beside that one. */
int      occ_call_engine_strokes(occ_call_engine *e, occ_stroke *out, int cap, uint64_t *now);
int      occ_call_engine_my_strokes(occ_call_engine *e, occ_stroke *out, int cap, uint64_t *now);
/* For the sharer: who drew last, while that stroke still shows; else 0. */
uint64_t occ_call_engine_drawer(occ_call_engine *e);

/* Send this device's camera (REQ-160, CALLS.md §7): `device_id` from
 * ocv_capture_list (NULL or "" for the default), at most max_w×max_h and max_fps
 * (0: 640×480 at 30, also the most) -- the platform's ceiling
 * (ocg_plat_camera_limits). The camera opens now, and its picture is the preview
 * at once (occ_call_engine_camera_frame for this device); frames go out once the
 * roster marks this device's camera on, so the frontend also sends
 * oca_client_call_camera(c, channel, 1). 0, or -1 when not in a call. */
int   occ_call_engine_camera_start(occ_call_engine *e, const char *device_id, int max_w, int max_h, int max_fps);
/* Stop sending it and release the camera at once; the frontend also sends
 * oca_client_call_camera(c, channel, 0). */
void  occ_call_engine_camera_stop(occ_call_engine *e);
/* How strongly the camera's background is blurred, weakest first. */
enum { OCC_BLUR_OFF = 0, OCC_BLUR_LIGHT, OCC_BLUR_MEDIUM, OCC_BLUR_HEAVY, OCC_BLUR_COUNT };
/* Blur the background of this device's camera (REQ-428, CALLS.md §7.9) at `strength`,
 * an OCC_BLUR_* (anything else is off), from its next frame: each frame, at the
 * size it is sent, has everything but the person blurred before it is encoded
 * (segkit), and the preview is that same frame.
 * Off, frames go out as captured and the preview is the camera as captured.
 * Off at the start; kept across camera_start and camera_stop. */
void  occ_call_engine_camera_blur(occ_call_engine *e, int strength);
#ifdef OC_TEST_SEAMS
/* The camera loop's step for one captured frame `f` sent at w x h, with no
 * camera running: what the encoder would be given, copied into `out`
 * (allocated or resized here; ocv_frame_free it), and the preview set as the
 * loop sets it. 0, or -1 while the camera runs or memory ran out. */
int   occ_call_engine_camera_seam_frame(occ_call_engine *e, const ocm_frame *f, int w, int h, ocm_frame *out);
#endif
/* Whose cameras this device takes: every one, or the `n` named -- what the view
 * shows. The frontend also sends oca_client_call_video_sub with the same, which
 * is what stops the relay sending the rest; this stops the engine asking for
 * them and holding their rate down. Every one at the start of a call. */
void  occ_call_engine_camera_subscribe(occ_call_engine *e, int all, const uint64_t *users, int n);
/* The newest picture of `user`'s camera -- or, for this device's own user (or
 * 0), the camera as captured, unmirrored -- copied into `dst` (allocated or
 * resized here; ocv_frame_free it) when newer than `*seq`: 1 with `*seq` updated;
 * 0 if nothing new; -1 once there is no picture any more (the camera went off),
 * so the frontend shows the placeholder. Each frame is shown when its sender's
 * voice reaches it (lip sync). */
int   occ_call_engine_camera_frame(occ_call_engine *e, uint64_t user, ocm_frame *dst, uint32_t *seq);

/* What is happening, for the call view and the tests. */
typedef struct {
    uint64_t user_id;
    uint8_t  slot;
    int      speaking;          /* heard in the last 300 ms */
    int      muted;             /* has said, inside the encryption, that it is muted */
    int      hand;              /* their hand is up (CALLS.md §5.8) */
    int64_t  hand_at;           /* when it went up, by this device's clock; 0 when down */
    int      brb;               /* they said they will be right back */
    int      react;             /* the reaction showing: index into OCC_REACTIONS + 1, 0 none */
    int      level;             /* peak of the last frame played, 0-32767 */
    int      keyed;             /* a key for this person's current epoch is held */
    uint32_t packets, lost, late, fec, plc, undecryptable;
    /* Their camera. */
    int      camera_on;         /* the roster marks it on */
    int      camera_subscribed; /* this device takes it */
    int      cam_width, cam_height;     /* as last shown */
    /* Shown; dropped, too late for the voice; of those shown, how many waited
     * for it; the decoder's failures; the requests sent. */
    uint32_t cam_frames, cam_dropped, cam_held, cam_errors, cam_nacks, cam_plis;
} occ_call_peer_stats;

typedef struct {
    int      active;            /* in a call */
    uint64_t self_user;         /* who this device is in it, and its slot */
    uint8_t  slot;
    int      mic_error;         /* OCV_AUDIO_* opening the microphone, 0 fine */
    int      speaker_error;
    int      muted, ptt;
    int      rec_gate;          /* waiting for the user to acknowledge the recording */
    int      speaking;          /* this device's voice is going out */
    int      mic_level;         /* peak of the last frame captured, 0-32767 */
    uint32_t sent, keepalives;
    int      transport;         /* 0 UDP, 1 the connection (UDP cannot reach the relay) */
    uint32_t epoch;             /* of the key being sent with, 0 = none yet */
    int      loss_pct;          /* the loss told to the encoder */
    int      target_ms;         /* the largest jitter-buffer target */
    int      n_peers;
    occ_call_peer_stats peers[32];

    /* Screen sharing. */
    uint64_t sharer;            /* who the daemon says is sharing, 0 nobody */
    int      share_state;       /* this device: 0 not sharing, 1 waiting for the daemon, 2 sharing */
    int      share_taken;       /* someone took over from this device */
    int      share_error;       /* OCV_CAP_* from the source, 0 fine */
    int      share_width, share_height, share_fps, share_kbps;
    uint32_t share_frames, share_keyframes, share_resent, share_nacks, share_plis, share_reports;
    int      view_width, view_height;   /* someone else's share, as decoded */
    uint32_t view_frames, view_frame_no, view_nacks, view_plis, view_skipped, view_errors;

    /* This device's camera. */
    int      camera_state;      /* 0 off, 1 waiting for the roster, 2 sending */
    int      camera_error;      /* OCV_CAP_* from the camera, 0 fine */
    int      camera_width, camera_height, camera_fps, camera_fps_target, camera_step, camera_kbps;
    uint32_t camera_frames, camera_keyframes, camera_resent, camera_reports;
    int      subscribed_all;    /* this device takes every camera */
} occ_call_stats;

void occ_call_engine_stats(occ_call_engine *e, occ_call_stats *out);

#endif
