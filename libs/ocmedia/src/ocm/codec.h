/* Thin wrappers over libvpx (VP9) and libopus for video messages (ARCH-110,
 * docs/details/VIDEO-MESSAGES.md §4) and calls (CALLS.md §6-§7). The settings live here
 * and nowhere else, so the recorder, the player and the call engine never touch
 * a library API directly. */
#ifndef OCM_CODEC_H
#define OCM_CODEC_H

#include "ocm/frame.h"
#include "ocm/opusdec.h"   /* the decoders are shared with the daemon's export (ARCH-135) */
#include "ocm/vp9dec.h"

#include <stddef.h>
#include <stdint.h>

/* ---- VP9 ------------------------------------------------------------------------ */

typedef struct ocm_vp9enc ocm_vp9enc;

/* Real-time VP9 at `fps`, CBR at a bitrate chosen for the resolution, a keyframe
 * at least every two seconds. NULL on failure. */
ocm_vp9enc *ocm_vp9enc_open(int width, int height, int fps);
/* The same, tuned for a screen (VP9E_CONTENT_SCREEN): sharp text and flat areas
 * over motion, for a recorded screen or window (REQ-162). */
ocm_vp9enc *ocm_vp9enc_open_screen(int width, int height, int fps);
/* For sharing a screen in a call (REQ-161, ARCH-87): screen-tuned, at `kbps`,
 * with frames as often or as seldom as the screen changes -- each frame's
 * duration is the time since the one before -- and keyframes only when asked
 * for, since the call's loss recovery decides when one is needed. */
ocm_vp9enc *ocm_vp9enc_open_share(int width, int height, unsigned kbps);
/* For a camera in a call (REQ-160): tuned for motion and faces, not a screen, at
 * `kbps` and up to `fps`, error resilient, each frame's duration the time since
 * the one before -- the call's rate control lowers the frame rate -- and
 * keyframes only when asked for, as a share's. */
ocm_vp9enc *ocm_vp9enc_open_camera(int width, int height, int fps, unsigned kbps);
/* The threads each encoder opened after this call encodes on: `n` (at most 8),
 * or 0 for one fewer than the machine's cores, which is what an encoder takes
 * when nothing has been set. A test sets 1, so that an encode starts no thread
 * and comes out the same on every machine. */
void       ocm_vp9enc_set_threads(int n);
/* Change the bitrate of an open encoder, from the next frame. 0, or -1. */
int        ocm_vp9enc_set_bitrate(ocm_vp9enc *e, unsigned kbps);
/* The bitrate (kbit/s) ocm_vp9enc_open picks for a resolution. */
unsigned   ocm_vp9enc_bitrate_kbps(int width, int height);

/* One encoded frame, valid until the next call on the encoder. */
typedef struct { const uint8_t *data; size_t len; int64_t pts_us; int keyframe; } ocm_packet;

/* Encode `f` (NULL flushes). `emit` is called for each packet the encoder
 * produces. Returns 0, or -1 on an encoder error. */
int  ocm_vp9enc_encode(ocm_vp9enc *e, const ocm_frame *f, int force_keyframe,
                      void (*emit)(void *ctx, const ocm_packet *p), void *ctx);
void ocm_vp9enc_close(ocm_vp9enc *e);

/* ---- Opus ----------------------------------------------------------------------- */

#define OCM_OPUS_FRAME       960          /* 20 ms at 48 kHz */
#define OCM_OPUS_MAX_PACKET  1500

typedef struct ocm_opusenc ocm_opusenc;

/* Mono, 48 kHz, VOIP, 48 kbit/s VBR. */
ocm_opusenc *ocm_opusenc_open(void);
/* The encoder's look-ahead in samples; the MP4's PreSkip must cover it. */
int  ocm_opusenc_lookahead(ocm_opusenc *e);
/* Encode exactly OCM_OPUS_FRAME samples. Returns the packet length or -1. */
int  ocm_opusenc_encode(ocm_opusenc *e, const int16_t *pcm, uint8_t *out, size_t cap);
void ocm_opusenc_close(ocm_opusenc *e);

/* ---- Opus for calls (docs/details/CALLS.md §3) --------------------------------------- */

#define OCM_VOICE_RATE   16000
#define OCM_VOICE_FRAME  320              /* 20 ms at 16 kHz */

/* Mono, 16 kHz, VOIP, `kbps` VBR, with in-band FEC and DTX. The encoder frames
 * are OCM_VOICE_FRAME samples. */
ocm_opusenc *ocm_opusenc_open_voice(int kbps);
/* Tell the encoder how much loss the network shows (0-100), which is how much
 * FEC it puts in each packet. */
void ocm_opusenc_set_loss(ocm_opusenc *e, int percent);
/* Encode OCM_VOICE_FRAME samples. Returns the packet length, or -1. With DTX a
 * packet of 2 bytes or fewer is silence the encoder need not have sent: the
 * caller does not send it. */
int  ocm_opusenc_encode_voice(ocm_opusenc *e, const int16_t *pcm, uint8_t *out, size_t cap);

#endif
