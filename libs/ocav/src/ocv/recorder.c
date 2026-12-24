/* Recording a video message (ocv/recorder.h).
 *
 * Two threads. The capture thread pulls camera frames, keeps the latest for the
 * preview and, while recording, copies each into a bounded queue. The encode
 * thread takes frames from that queue, reads the microphone ring in 20 ms
 * blocks, encodes both and appends the samples to the MP4 writer. A full queue
 * drops the new frame rather than growing, so a slow encoder shows up as
 * dropped frames and queue depth, never as unbounded memory.
 *
 * Each thread's loop is a turn at a time (capture_take, inset_take,
 * encode_turn), so a stepped recorder (ocv_recorder_open_stepped) takes the same
 * turns on its caller's thread instead, on the media clock the caller moves. */
#define _POSIX_C_SOURCE 200809L
#include "ocv/recorder.h"
#include "ocs/env.h"
#include "ocv/capture.h"
#include "ocm/codec.h"
#include "ocm/mp4.h"
#include "ocv/processor.h"
#include "ocv/audio_dev.h"
#include "ocs/thread.h"
#include "ocs/port.h"      /* ocs_sleep_us */

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define STBI_WRITE_NO_STDIO
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include "stb_image_write.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define QUEUE_FRAMES   24                 /* ~800 ms at 30 fps */
#define BEHIND_US      500000             /* step down past this much queued */

/* The size encoded for a camera frame of cam_w×cam_h when `want_h` is asked
 * for: the camera's own size when it is no taller, else scaled down to that
 * height keeping its shape. Even dimensions throughout. */
static void encode_size(int cam_w, int cam_h, int want_h, int *w, int *h) {
    if (want_h <= 0 || cam_h <= want_h) { *w = cam_w; *h = cam_h; return; }
    *h = want_h & ~1;
    *w = (int)((long)cam_w * want_h / cam_h) & ~1;
}

/* One size down when the encoder falls behind: 1080p to 720p, 720p to 360p;
 * 360p has nowhere to go. */
static int step_height(int enc_h) { return enc_h > 720 ? 720 : enc_h > 360 ? 360 : 0; }

static void sleep_ms(int ms) { ocs_sleep_us((int64_t)ms * 1000); }

/* Timestamped audio waiting to be mixed: samples[0] was captured at pts_us. */
#define MIX_BUF (OCM_OPUS_RATE * 2)
typedef struct {
    ocv_audio_dev *dev;
    int16_t       buf[MIX_BUF];
    size_t        n;
    int64_t       pts_us;
} mix_src;

/* Where encoded samples go. */
typedef struct {
    ocv_recorder   *r;
    ocm_mp4_writer *mp4;
    int            failed;
} enc_ctx;

/* The encoder's own state, touched only by whoever takes its turns
 * (encode_turn): the encode thread, or a stepped recorder's caller. */
typedef struct {
    ocm_vp9enc  *ve;
    ocm_opusenc *oe;
    enc_ctx     e;
    ocm_frame    work, small;         /* camera size; encode size when they differ */
    int16_t     acc[OCM_OPUS_FRAME];
    size_t      acc_n;
    int         recording, enc_fps;
    int64_t     next_frame_us;
} enc_state;

struct ocv_recorder {
    ocv_capture   *cam;                  /* the camera, or the screen or window */
    ocv_audio_dev *mic;
    /* A screen recording: the camera in its box, the computer's sound. */
    int           screen, corner, source_gone;
    ocv_capture   *inset;
    ocm_frame      inset_latest, comp;   /* under mu */
    int           inset_have;
    ocs_thread   inset_thread;
    int           inset_started;
    ocv_audio_dev *loop;
    mix_src       mic_s, loop_s;        /* encode thread */
    const ocv_audio_processor *proc;
    void         *proc_state;
    int64_t       a_t;                  /* where the next mixed block starts */
    int64_t       last_video_us;
    int           width, height, fps;   /* the camera's frames */
    int           want_h;               /* the chosen quality */
    int           enc_w, enc_h;         /* what is encoded now */
    uint64_t      max_bytes;
    uint32_t      cap_ms;

    ocs_mutex    mu;
    ocs_cond     cv;
    int           quit;
    ocv_rec_state  state;
    int           stop_requested;

    /* preview (under mu) */
    ocm_frame      latest;
    uint64_t      latest_seq;

    /* frame queue (under mu): a ring of preallocated frames */
    ocm_frame      pool[QUEUE_FRAMES];
    int           q_head, q_len;
    uint64_t      dropped;

    /* recording (encode thread; status fields under mu) */
    int64_t       t0_us;                   /* the first recorded frame's capture time */
    uint32_t      elapsed_ms;
    uint32_t      frames;                  /* frames taken into the recording */
    int           stepped_down;
    int           has_audio;
    ocv_rec_result result;
    /* The microphone at 16 kHz, as it is encoded: for the transcript. */
    int16_t      *speech;
    size_t        speech_n, speech_cap;

    enc_state     enc;

    ocs_thread   cap_thread, enc_thread;
    int           threads_started;
    /* Opened with ocv_recorder_open_stepped: no threads, the caller takes the
     * turns (ocv_recorder_step); each part once it has stopped for good. */
    int           stepped, cap_done, inset_done, enc_done;
    /* An audio clip: the microphone alone, timed by the 20 ms blocks written. */
    int           audio_only, audio_thread_only;   /* the encode thread alone runs */
    uint32_t      a_blocks;
};

static uint32_t cap_from_env(uint32_t cap) {
    const char *t = ocs_env_dev("OPENCHIME_DEV_VIDEO_CAP_MS");
    if (t) {
        long v = strtol(t, NULL, 10);
        if (v > 0 && v <= (long)OCV_RECORDER_CAP_MS) return (uint32_t)v;
    }
    return cap;
}

/* ---- capture -------------------------------------------------------------------- */

/* The camera of a screen recording: its next frame, if one comes within
 * `timeout_ms`, kept as the latest for the box. 1 taken, 0 none yet, -1 no more:
 * closing, or a lost camera, which keeps its last frame. */
static int inset_take(ocv_recorder *r, int timeout_ms) {
    ocm_frame f;
    int rc = ocv_capture_next(r->inset, &f, timeout_ms);
    ocs_mutex_lock(&r->mu);
    if (r->quit || rc < 0) { ocs_mutex_unlock(&r->mu); return -1; }
    if (rc == 1) {
        if (!r->inset_have || r->inset_latest.width != f.width || r->inset_latest.height != f.height) {
            ocv_frame_free(&r->inset_latest);
            r->inset_have = ocv_frame_alloc(&r->inset_latest, f.width, f.height) == 0;
        }
        if (r->inset_have) ocv_frame_copy(&r->inset_latest, &f);
    }
    ocs_mutex_unlock(&r->mu);
    return rc;
}

static void *inset_main(void *arg) {
    ocv_recorder *r = arg;
    while (inset_take(r, 100) >= 0) {}
    return NULL;
}

/* The camera's (or screen's) next frame, if one comes within `timeout_ms`: the
 * latest for the preview and, while recording, queued for the encoder. 1 taken,
 * 0 none yet, -1 no more: closing, or the source failed or went away, which the
 * state then says. */
static int capture_take(ocv_recorder *r, int timeout_ms) {
    ocm_frame f;
    int rc = ocv_capture_next(r->cam, &f, timeout_ms);
    ocs_mutex_lock(&r->mu);
    if (r->quit) { ocs_mutex_unlock(&r->mu); return -1; }
    if (rc < 0) {
        /* A window closed while it was recorded: keep what came before it,
         * as Stop would. Anything else is a failure. */
        if (rc == OCV_CAP_GONE && r->state == OCV_REC_RECORDING) {
            r->source_gone = 1;
            r->stop_requested = 1;
        } else if (r->state == OCV_REC_RECORDING || r->state == OCV_REC_PREVIEW) {
            if (rc == OCV_CAP_GONE) r->source_gone = 1;
            r->state = OCV_REC_ERROR;
        }
        ocs_cond_signal(&r->cv);
        ocs_mutex_unlock(&r->mu);
        return -1;
    }
    /* Until recording starts this is the microphone ring's only reader, and
     * discards what it reads so the ring never overflows; from RECORDING on (a
     * state never left for PREVIEW) the encoder is. The computer's sound
     * likewise. */
    if (r->state == OCV_REC_PREVIEW) {
        int16_t discard[960];
        if (r->mic) while (ocv_audio_capture_read(r->mic, discard, 960, NULL) > 0) {}
        if (r->loop) while (ocv_audio_capture_read(r->loop, discard, 960, NULL) > 0) {}
    }
    /* The camera boxed into its corner, before anyone -- preview or
     * encoder -- sees the frame. */
    if (rc == 1 && r->inset && r->inset_have && r->comp.plane[0] &&
        f.width == r->comp.width && f.height == r->comp.height) {
        ocv_frame_copy(&r->comp, &f);
        ocv_i420_inset(&r->comp, &r->inset_latest, r->corner);
        f = r->comp;
    }
    if (rc == 1 && f.width == r->width && f.height == r->height) {
        ocv_frame_copy(&r->latest, &f);
        r->latest_seq++;
        if (r->state == OCV_REC_RECORDING && !r->stop_requested) {
            if (r->q_len == QUEUE_FRAMES) {
                r->dropped++;
            } else {
                ocm_frame *slot = &r->pool[(r->q_head + r->q_len) % QUEUE_FRAMES];
                ocv_frame_copy(slot, &f);
                r->q_len++;
                ocs_cond_signal(&r->cv);
            }
        }
    }
    ocs_mutex_unlock(&r->mu);
    return rc;
}

static void *capture_main(void *arg) {
    ocv_recorder *r = arg;
    while (capture_take(r, 100) >= 0) {}
    return NULL;
}

/* ---- encoding ------------------------------------------------------------------- */

static void emit_video(void *ctx, const ocm_packet *p) {
    enc_ctx *e = ctx;
    if (ocm_mp4_write_video(e->mp4, p->data, p->len, p->pts_us, p->keyframe) != 0) e->failed = 1;
}

/* One 20 ms block of microphone audio at OCM_OPUS_RATE, kept at a third of the
 * rate -- each three samples averaged -- for the transcript. Past the
 * recording's cap there is nothing to keep. */
static void keep_speech(ocv_recorder *r, const int16_t *block) {
    enum { SPEECH_BLOCK = OCM_OPUS_FRAME / 3 };
    if (r->speech_n + SPEECH_BLOCK > r->speech_cap) {
        size_t cap = r->speech_cap ? r->speech_cap * 2 : (size_t)16000 * 60;
        size_t most = (size_t)16 * ((size_t)r->cap_ms + 2000);
        if (cap > most) cap = most;
        if (cap < r->speech_n + SPEECH_BLOCK) return;
        int16_t *n = realloc(r->speech, cap * sizeof *n);
        if (!n) return;
        r->speech = n; r->speech_cap = cap;
    }
    for (int i = 0; i < SPEECH_BLOCK; i++)
        r->speech[r->speech_n++] = (int16_t)(((int)block[3 * i] + block[3 * i + 1] + block[3 * i + 2]) / 3);
}

/* Encode every whole 20 ms block of microphone audio waiting (a flush pads and
 * encodes the remainder too). Samples from before the first video frame are
 * discarded, so both tracks start at t0. */
static void pump_audio(ocv_recorder *r, ocm_opusenc *oe, enc_ctx *e, int16_t *acc, size_t *acc_n,
                       int flush) {
    int16_t buf[OCM_OPUS_FRAME];
    uint8_t pkt[OCM_OPUS_MAX_PACKET];
    for (;;) {
        int64_t pts;
        size_t want = OCM_OPUS_FRAME - *acc_n;
        size_t got = ocv_audio_capture_read(r->mic, buf, want, &pts);
        if (got == 0) break;
        size_t skip = 0;
        if (*acc_n == 0 && pts < r->t0_us) {
            int64_t early = (r->t0_us - pts) * OCM_OPUS_RATE / 1000000;
            skip = early >= (int64_t)got ? got : (size_t)early;
        }
        memcpy(acc + *acc_n, buf + skip, (got - skip) * sizeof *acc);
        *acc_n += got - skip;
        if (*acc_n == OCM_OPUS_FRAME) {
            keep_speech(r, acc);
            int n = ocm_opusenc_encode(oe, acc, pkt, sizeof pkt);
            if (n < 0 || ocm_mp4_write_audio(e->mp4, pkt, (size_t)n, OCM_OPUS_FRAME) != 0) e->failed = 1;
            *acc_n = 0;
            r->a_blocks++;
            /* An audio clip stops at its cap here, not a block past it. */
            if (r->audio_only && (uint64_t)r->a_blocks * 20 >= r->cap_ms) break;
        }
    }
    if (flush && *acc_n > 0) {
        memset(acc + *acc_n, 0, (OCM_OPUS_FRAME - *acc_n) * sizeof *acc);
        keep_speech(r, acc);
        int n = ocm_opusenc_encode(oe, acc, pkt, sizeof pkt);
        if (n < 0 || ocm_mp4_write_audio(e->mp4, pkt, (size_t)n, OCM_OPUS_FRAME) != 0) e->failed = 1;
        *acc_n = 0;
        r->a_blocks++;
    }
}

/* ---- the computer's sound, mixed with the microphone ------------------------ */

/* Read what is waiting into a source's buffer. A device's samples are
 * contiguous, so only an empty buffer takes a new timestamp. */
static void mix_fill(mix_src *s) {
    if (!s->dev) return;
    while (s->n < MIX_BUF) {
        int64_t pts = 0;
        size_t got = ocv_audio_capture_read(s->dev, s->buf + s->n, MIX_BUF - s->n, &pts);
        if (got == 0) break;
        if (s->n == 0) s->pts_us = pts;
        s->n += got;
    }
}

/* Drop what is older than `t`. */
static void mix_drop_before(mix_src *s, int64_t t) {
    if (s->n == 0 || s->pts_us >= t) return;
    size_t k = (size_t)((t - s->pts_us) * OCM_OPUS_RATE / 1000000);
    if (k >= s->n) { s->n = 0; return; }
    memmove(s->buf, s->buf + k, (s->n - k) * sizeof *s->buf);
    s->n -= k;
    s->pts_us += (int64_t)k * 1000000 / OCM_OPUS_RATE;
}

/* Samples available from `t` on; a stretch before the first one is silence. */
static size_t mix_avail(mix_src *s, int64_t t) {
    mix_drop_before(s, t);
    if (s->n == 0) return 0;
    size_t lead = s->pts_us > t ? (size_t)((s->pts_us - t) * OCM_OPUS_RATE / 1000000) : 0;
    return lead + s->n;
}

/* One 20 ms block from `t`: the samples there, silence where there are none. */
static void mix_take(mix_src *s, int64_t t, int16_t *out) {
    memset(out, 0, OCM_OPUS_FRAME * sizeof *out);
    mix_drop_before(s, t);
    if (s->n == 0) return;
    size_t lead = s->pts_us > t ? (size_t)((s->pts_us - t) * OCM_OPUS_RATE / 1000000) : 0;
    if (lead >= OCM_OPUS_FRAME) return;
    size_t k = OCM_OPUS_FRAME - lead < s->n ? OCM_OPUS_FRAME - lead : s->n;
    memcpy(out + lead, s->buf, k * sizeof *out);
    memmove(s->buf, s->buf + k, (s->n - k) * sizeof *s->buf);
    s->n -= k;
    s->pts_us += (int64_t)k * 1000000 / OCM_OPUS_RATE;
}

/* Mix the microphone and the computer's sound into 20 ms blocks on one
 * timeline from the first frame. The microphone is echo-cancelled against the
 * computer's sound first -- speakers heard back by the microphone would
 * otherwise be recorded twice, the second time late. A block waits for both
 * sources until it is 300 ms old, then takes silence for what never came: the
 * computer is silent by saying nothing at all. `flush` covers the last frame. */
static void pump_mix(ocv_recorder *r, ocm_opusenc *oe, enc_ctx *e, int flush) {
    int16_t mic[OCM_OPUS_FRAME], loop[OCM_OPUS_FRAME], mix[OCM_OPUS_FRAME];
    uint8_t pkt[OCM_OPUS_MAX_PACKET];
    mix_fill(&r->mic_s);
    mix_fill(&r->loop_s);
    for (;;) {
        int64_t t = r->a_t, now = ocv_media_clock_us();
        if (flush) {
            if (t > r->last_video_us) break;
        } else {
            int late = now - t > 300000;
            if (r->mic_s.dev && mix_avail(&r->mic_s, t) < OCM_OPUS_FRAME && !late) break;
            if (r->loop_s.dev && mix_avail(&r->loop_s, t) < OCM_OPUS_FRAME && !late) break;
            if (now - t < 20000) break;                   /* not yet happened */
        }
        mix_take(&r->mic_s, t, mic);
        mix_take(&r->loop_s, t, loop);
        if (r->mic_s.dev && r->loop_s.dev && r->proc_state)
            r->proc->process(r->proc_state, mic, loop, OCM_OPUS_FRAME);
        if (r->mic_s.dev) keep_speech(r, mic);          /* the person, not the computer's sound */
        for (int i = 0; i < OCM_OPUS_FRAME; i++) {
            int v = (r->mic_s.dev ? mic[i] : 0) + loop[i];
            mix[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        int n = ocm_opusenc_encode(oe, mix, pkt, sizeof pkt);
        if (n < 0 || ocm_mp4_write_audio(e->mp4, pkt, (size_t)n, OCM_OPUS_FRAME) != 0) { e->failed = 1; return; }
        r->a_t += (int64_t)OCM_OPUS_FRAME * 1000000 / OCM_OPUS_RATE;
    }
}

static void pump(ocv_recorder *r, ocm_opusenc *oe, enc_ctx *e, int16_t *acc, size_t *acc_n, int flush) {
    if (r->loop) pump_mix(r, oe, e, flush);
    else if (r->mic) pump_audio(r, oe, e, acc, acc_n, flush);
}

/* What a turn of the encoder leaves to do: take another at once; nothing until
 * recording starts; wait a moment for a frame, audio drained meanwhile; or
 * nothing ever again (done, failed, or the recorder closing). */
enum { ENC_AGAIN, ENC_IDLE, ENC_WAIT, ENC_END };

static int encode_fail(ocv_recorder *r) {
    ocs_mutex_lock(&r->mu);
    r->state = OCV_REC_ERROR;
    ocs_cond_signal(&r->cv);
    ocs_mutex_unlock(&r->mu);
    return ENC_END;
}

/* One turn of the encoder: start the encoders when recording has just started,
 * else encode the next queued frame and the audio up to it, and finish the
 * file once a stop, the length cap or the byte budget says so. */
/* An audio clip's turn: the microphone's blocks since the start, timed by
 * themselves, until a stop, the cap or the byte budget; then the file. */
static int encode_turn_audio(ocv_recorder *r) {
    enc_state *s = &r->enc;
    if (!s->recording) {
        ocs_mutex_unlock(&r->mu);
        s->oe = ocm_opusenc_open();
        s->e.r = r;
        s->e.mp4 = ocm_mp4_writer_open_audio(OCM_OPUS_RATE);
        if (!s->oe || !s->e.mp4) return encode_fail(r);
        /* What was said before Record is not kept: all that is waiting now. */
        int16_t before[960];
        while (ocv_audio_capture_read(r->mic, before, 960, NULL) > 0) {}
        r->t0_us = INT64_MIN;
        r->a_blocks = 0;
        s->acc_n = 0;
        s->recording = 1;
        return ENC_AGAIN;
    }
    int finishing = r->stop_requested;
    ocs_mutex_unlock(&r->mu);
    uint32_t before = r->a_blocks;
    pump_audio(r, s->oe, &s->e, s->acc, &s->acc_n, 0);
    if (s->e.failed) return encode_fail(r);
    uint32_t elapsed = r->a_blocks * 20;
    ocs_mutex_lock(&r->mu); r->elapsed_ms = elapsed; ocs_mutex_unlock(&r->mu);
    if (elapsed >= r->cap_ms || ocm_mp4_writer_bytes(s->e.mp4) >= r->max_bytes) {
        finishing = 1;
        ocs_mutex_lock(&r->mu); r->stop_requested = 1; ocs_mutex_unlock(&r->mu);
    }
    if (!finishing) return r->a_blocks != before ? ENC_AGAIN : ENC_WAIT;
    ocs_mutex_lock(&r->mu);
    if (r->state == OCV_REC_RECORDING) r->state = OCV_REC_FINISHING;
    ocs_mutex_unlock(&r->mu);
    if (elapsed < r->cap_ms) pump_audio(r, s->oe, &s->e, s->acc, &s->acc_n, 1);
    if (s->e.failed || r->a_blocks == 0) return encode_fail(r);   /* stopped before any sound */
    ocv_rec_result res = {0};
    int rc = ocm_mp4_writer_finish(s->e.mp4, &res.video, &res.video_len, &res.duration_ms);
    s->e.mp4 = NULL;
    if (rc != 0) return encode_fail(r);
    ocs_mutex_lock(&r->mu);
    r->result = res;
    r->state = OCV_REC_DONE;
    ocs_cond_signal(&r->cv);
    ocs_mutex_unlock(&r->mu);
    return ENC_END;
}

static int encode_turn(ocv_recorder *r) {
    enc_state *s = &r->enc;
    ocs_mutex_lock(&r->mu);
    if (r->quit) { ocs_mutex_unlock(&r->mu); return ENC_END; }
    if (r->state != OCV_REC_RECORDING && r->state != OCV_REC_FINISHING) { ocs_mutex_unlock(&r->mu); return ENC_IDLE; }
    if (r->audio_only) return encode_turn_audio(r);   /* it unlocks */

    if (!s->recording) {
        /* Recording just started. */
        ocs_mutex_unlock(&r->mu);
        int ew, eh;
        encode_size(r->width, r->height, r->want_h, &ew, &eh);
        s->enc_fps = r->fps;
        ocv_frame_free(&s->small);
        if ((ew != r->width || eh != r->height) && ocv_frame_alloc(&s->small, ew, eh) != 0) return encode_fail(r);
        s->ve = r->screen ? ocm_vp9enc_open_screen(ew, eh, s->enc_fps) : ocm_vp9enc_open(ew, eh, s->enc_fps);
        s->oe = r->mic || r->loop ? ocm_opusenc_open() : NULL;
        s->e.r = r;
        s->e.mp4 = ocm_mp4_writer_open(ew, eh);
        if (!s->ve || ((r->mic || r->loop) && !s->oe) || !s->e.mp4) return encode_fail(r);
        ocs_mutex_lock(&r->mu); r->enc_w = ew; r->enc_h = eh; ocs_mutex_unlock(&r->mu);
        s->next_frame_us = 0;
        s->recording = 1;
        r->t0_us = 0;
        return ENC_AGAIN;
    }

    int have = r->q_len > 0;
    int finishing = r->stop_requested;
    int64_t behind = 0;
    if (have) {
        ocm_frame *slot = &r->pool[r->q_head];
        ocv_frame_copy(&s->work, slot);
        behind = r->pool[(r->q_head + r->q_len - 1) % QUEUE_FRAMES].pts_us - slot->pts_us;
        r->q_head = (r->q_head + 1) % QUEUE_FRAMES;
        r->q_len--;
    }
    if (!have && !finishing) {
        /* No frame yet; audio keeps draining meanwhile. */
        ocs_mutex_unlock(&r->mu);
        if (r->t0_us) pump(r, s->oe, &s->e, s->acc, &s->acc_n, 0);
        return s->e.failed ? encode_fail(r) : ENC_WAIT;
    }
    ocs_mutex_unlock(&r->mu);

    if (have) {
        ocm_frame *work = &s->work;
        if (!r->t0_us) {
            r->t0_us = work->pts_us;
            r->a_t = work->pts_us;
            /* Drop microphone samples from before the first frame. */
            pump(r, s->oe, &s->e, s->acc, &s->acc_n, 0);
        }
        uint32_t elapsed = (uint32_t)((work->pts_us - r->t0_us) / 1000);
        if (elapsed >= r->cap_ms || ocm_mp4_writer_bytes(s->e.mp4) >= r->max_bytes) {
            /* The length cap, or the byte budget that keeps the file under
             * the daemon's video cap — whichever comes first. */
            finishing = 1;
            ocs_mutex_lock(&r->mu); r->stop_requested = 1; ocs_mutex_unlock(&r->mu);
        } else {
            /* Falling behind: restart the encoder a size smaller, once. The
             * new encoder's first frame is a keyframe carrying the new size. */
            int sh = step_height(r->enc_h);
            if (!r->stepped_down && behind > BEHIND_US && sh) {
                ocm_vp9enc_encode(s->ve, NULL, 0, emit_video, &s->e);
                ocm_vp9enc_close(s->ve);
                int ew, eh;
                encode_size(r->width, r->height, sh, &ew, &eh);
                s->enc_fps = sh <= 360 ? 24 : r->fps;
                s->ve = r->screen ? ocm_vp9enc_open_screen(ew, eh, s->enc_fps) : ocm_vp9enc_open(ew, eh, s->enc_fps);
                ocv_frame_free(&s->small);
                if (!s->ve || ocv_frame_alloc(&s->small, ew, eh) != 0) return encode_fail(r);
                ocs_mutex_lock(&r->mu); r->stepped_down = 1; r->enc_w = ew; r->enc_h = eh; ocs_mutex_unlock(&r->mu);
            }
            /* A lower rate than the camera's: skip frames to it. */
            if (work->pts_us >= s->next_frame_us) {
                if (s->enc_fps < r->fps) s->next_frame_us = work->pts_us + 1000000 / s->enc_fps - 2000;
                const ocm_frame *in = work;
                if (s->small.plane[0]) { ocv_i420_scale(work, &s->small); in = &s->small; }
                if (ocm_vp9enc_encode(s->ve, in, 0, emit_video, &s->e) != 0) return encode_fail(r);
            }
            ocs_mutex_lock(&r->mu); r->elapsed_ms = elapsed; r->frames++; ocs_mutex_unlock(&r->mu);
        }
        r->last_video_us = work->pts_us;
        pump(r, s->oe, &s->e, s->acc, &s->acc_n, 0);
        if (s->e.failed) return encode_fail(r);
    }

    if (finishing) {
        ocs_mutex_lock(&r->mu);
        if (r->state == OCV_REC_RECORDING) r->state = OCV_REC_FINISHING;
        r->q_len = 0;                                   /* frames past the stop are not recorded */
        ocs_mutex_unlock(&r->mu);
        if (!r->t0_us) return encode_fail(r);           /* stopped before any frame */
        ocm_vp9enc_encode(s->ve, NULL, 0, emit_video, &s->e);
        pump(r, s->oe, &s->e, s->acc, &s->acc_n, 1);
        if (s->e.failed) return encode_fail(r);
        ocv_rec_result res = {0};
        int rc = ocm_mp4_writer_finish(s->e.mp4, &res.video, &res.video_len, &res.duration_ms);
        s->e.mp4 = NULL;
        if (rc != 0) return encode_fail(r);
        if (ocv_recorder_poster_jpeg(res.video, res.video_len, &res.poster, &res.poster_len,
                                    &res.width, &res.height) != 0) {
            ocv_rec_result_free(&res);
            return encode_fail(r);
        }
        /* The track's declared size: what recording started at. */
        encode_size(r->width, r->height, r->want_h, &res.width, &res.height);
        if (r->speech_n) { res.speech = r->speech; res.speech_samples = r->speech_n; r->speech = NULL; r->speech_n = r->speech_cap = 0; }
        ocs_mutex_lock(&r->mu);
        r->result = res;
        r->state = OCV_REC_DONE;
        ocs_cond_signal(&r->cv);
        ocs_mutex_unlock(&r->mu);
        return ENC_END;
    }
    return ENC_AGAIN;
}

/* Release what the encoder holds; again is nothing. */
static void encode_end(ocv_recorder *r) {
    enc_state *s = &r->enc;
    ocm_mp4_writer_abort(s->e.mp4);
    ocm_vp9enc_close(s->ve);
    ocm_opusenc_close(s->oe);
    s->e.mp4 = NULL;
    s->ve = NULL;
    s->oe = NULL;
    ocv_frame_free(&s->work);
    ocv_frame_free(&s->small);
}

static void *encode_main(void *arg) {
    ocv_recorder *r = arg;
    for (;;) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
        /* A turn at a time, so a step of the held clock can wait for it. */
        int t = encode_turn(r);
        if (t == ENC_END) break;
        if (t != ENC_AGAIN) { ocv_media_idle_harness(); sleep_ms(1); }
#else
        ocs_mutex_lock(&r->mu);
        while (!r->quit && r->state != OCV_REC_RECORDING && r->state != OCV_REC_FINISHING)
            ocs_cond_wait(&r->cv, &r->mu);
        ocs_mutex_unlock(&r->mu);
        int t = encode_turn(r);
        if (t == ENC_END) break;
        if (t == ENC_WAIT) sleep_ms(5);
#endif
    }
    encode_end(r);
    return NULL;
}


/* ---- public ------------------------------------------------------------------------ */

static ocv_recorder *recorder_open(const ocv_recorder_opts *opts, int *err, int stepped) {
    int dummy;
    if (!err) err = &dummy;
    ocv_recorder_opts o = opts ? *opts : (ocv_recorder_opts){0};
    /* No budget is no daemon cap known: nothing is recorded that could be refused. */
    if (!o.max_bytes) { *err = OCV_REC_FAILED; return NULL; }
    int want_h = o.height > 0 ? o.height : 720;
    int want_w = o.width > 0 ? o.width : (want_h * 16 / 9) & ~1;
    int fps = o.fps > 0 ? o.fps : 30;

    ocv_recorder *r = calloc(1, sizeof *r);
    if (!r) { *err = OCV_REC_FAILED; return NULL; }
    ocs_mutex_init(&r->mu);
    ocs_cond_init(&r->cv);
    r->cap_ms = cap_from_env(o.cap_ms ? o.cap_ms : OCV_RECORDER_CAP_MS);
    r->fps = fps;
    r->want_h = want_h;
    r->max_bytes = o.max_bytes;

    if (o.audio_only) {
        /* An audio clip: the microphone, required, and nothing else. */
        r->audio_only = 1;
        int aerr = 0;
        r->mic = ocv_audio_capture_open(o.mic_id, OCM_OPUS_RATE, 1, &aerr);
        if (!r->mic) {
            *err = aerr == OCV_AUDIO_DENIED ? OCV_REC_MIC_DENIED : aerr == OCV_AUDIO_BUSY ? OCV_REC_MIC_BUSY : OCV_REC_MIC_NODEVICE;
            ocv_recorder_close(r);
            return NULL;
        }
        r->has_audio = 1;
        r->state = OCV_REC_PREVIEW;
        if (stepped) { r->stepped = 1; r->cap_done = 1; *err = OCV_REC_OK; return r; }
        if (ocv_media_thread_create(&r->enc_thread, encode_main, r) != 0) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
        r->audio_thread_only = 1;
        *err = OCV_REC_OK;
        return r;
    }
    int cerr;
    r->screen = o.screen_id && *o.screen_id;
    r->corner = o.corner >= OCV_CORNER_BR && o.corner <= OCV_CORNER_TL ? o.corner : OCV_CORNER_BR;
    if (r->screen) {
        r->cam = ocv_capture_open_screen(o.screen_id, want_w, want_h, fps, &cerr);
        if (!r->cam) {
            *err = cerr == OCV_CAP_DENIED ? OCV_REC_SCREEN_DENIED : cerr == OCV_CAP_NODEVICE ? OCV_REC_SCREEN_UNSUPPORTED
                 : cerr == OCV_CAP_GONE ? OCV_REC_SCREEN_GONE : OCV_REC_FAILED;
            ocv_recorder_close(r);
            return NULL;
        }
        if (o.with_camera) {
            /* The box is a fifth of the width: a small camera frame is plenty. */
            r->inset = ocv_capture_open(o.camera_id, 640, 360, fps, &cerr);
            if (!r->inset) {
                *err = cerr == OCV_CAP_DENIED ? OCV_REC_CAMERA_DENIED : cerr == OCV_CAP_NODEVICE ? OCV_REC_CAMERA_NODEVICE
                     : cerr == OCV_CAP_BUSY ? OCV_REC_CAMERA_BUSY : OCV_REC_FAILED;
                ocv_recorder_close(r);
                return NULL;
            }
            if (ocv_capture_start(r->inset) != OCV_CAP_OK) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
        }
    } else {
        r->cam = ocv_capture_open(o.camera_id, want_w, want_h, fps, &cerr);
        if (!r->cam) {
            *err = cerr == OCV_CAP_DENIED ? OCV_REC_CAMERA_DENIED : cerr == OCV_CAP_NODEVICE ? OCV_REC_CAMERA_NODEVICE
                 : cerr == OCV_CAP_BUSY ? OCV_REC_CAMERA_BUSY : OCV_REC_FAILED;
            ocv_recorder_close(r);
            return NULL;
        }
    }
    if (ocv_capture_start(r->cam) != OCV_CAP_OK) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
    /* The backend reports its real size with the first frame. */
    ocm_frame first;
    int rc = 0;
    for (int tries = 0; tries < 30 && rc == 0; tries++) rc = ocv_capture_next(r->cam, &first, 100);
    if (rc != 1) {
        if (rc == 0) ocv_capture_set_detail(r->screen ? "no frame from the screen within 3 s"
                                                     : "no frame from the camera within 3 s");
        *err = rc == OCV_CAP_DENIED ? (r->screen ? OCV_REC_SCREEN_DENIED : OCV_REC_CAMERA_DENIED)
             : rc == OCV_CAP_GONE ? OCV_REC_SCREEN_GONE : OCV_REC_FAILED;
        ocv_recorder_close(r);
        return NULL;
    }
    r->width = first.width; r->height = first.height;
    if (ocv_frame_alloc(&r->latest, r->width, r->height) != 0) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
    if (r->inset && ocv_frame_alloc(&r->comp, r->width, r->height) != 0) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
    for (int i = 0; i < QUEUE_FRAMES; i++)
        if (ocv_frame_alloc(&r->pool[i], r->width, r->height) != 0) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
    if (ocv_frame_alloc(&r->enc.work, r->width, r->height) != 0) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
    ocv_frame_copy(&r->latest, &first);
    r->latest_seq = 1;

    int aerr;
    r->mic = ocv_audio_capture_open(o.mic_id, OCM_OPUS_RATE, 1, &aerr);
    if (!r->mic && aerr == OCV_AUDIO_DENIED) { *err = OCV_REC_MIC_DENIED; ocv_recorder_close(r); return NULL; }
    if (!r->mic && aerr == OCV_AUDIO_BUSY) { *err = OCV_REC_MIC_BUSY; ocv_recorder_close(r); return NULL; }
    /* The computer's sound, when asked for. A machine that cannot give it records
     * without it rather than not at all, as with no microphone. */
    if (r->screen && o.computer_sound) {
        r->loop = ocv_audio_loopback_open(NULL, OCM_OPUS_RATE, 1, &aerr);
        r->mic_s.dev = r->mic;
        r->loop_s.dev = r->loop;
        if (r->loop && r->mic) {
            r->proc = &ocv_processor_speex_48k;
            r->proc_state = r->proc->open(OCM_OPUS_RATE, OCM_OPUS_FRAME);
        }
    }
    r->has_audio = r->mic != NULL || r->loop != NULL;

    r->state = OCV_REC_PREVIEW;
    if (stepped) {
        r->stepped = 1;
        *err = OCV_REC_OK;
        return r;
    }
    if (r->inset) {
        if (ocv_media_thread_create(&r->inset_thread, inset_main, r) != 0) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
        r->inset_started = 1;
    }
    if (ocv_media_thread_create(&r->cap_thread, capture_main, r) != 0) { *err = OCV_REC_FAILED; ocv_recorder_close(r); return NULL; }
    if (ocv_media_thread_create(&r->enc_thread, encode_main, r) != 0) {
        ocs_mutex_lock(&r->mu); r->quit = 1; ocs_mutex_unlock(&r->mu);
        ocs_thread_join(r->cap_thread);
        *err = OCV_REC_FAILED;
        ocv_recorder_close(r);
        return NULL;
    }
    r->threads_started = 1;
    *err = OCV_REC_OK;
    return r;
}

ocv_recorder *ocv_recorder_open(const ocv_recorder_opts *opts, int *err) { return recorder_open(opts, err, 0); }

ocv_recorder *ocv_recorder_open_stepped(const ocv_recorder_opts *opts, int *err) { return recorder_open(opts, err, 1); }

void ocv_recorder_step(ocv_recorder *r) {
    if (!r->stepped) return;
    for (;;) {
        /* The box's camera first, so the frame taken next carries its latest. */
        while (r->inset && !r->inset_done) {
            int rc = inset_take(r, 0);
            if (rc < 0) r->inset_done = 1;
            if (rc != 1) break;
        }
        int took = 0;
        if (!r->cap_done) {
            int rc = capture_take(r, 0);
            if (rc < 0) r->cap_done = 1;
            took = rc == 1;
        }
        int t = ENC_IDLE;
        if (!r->enc_done) {
            t = encode_turn(r);
            if (t == ENC_END) { r->enc_done = 1; encode_end(r); }
        }
        if (!took && t != ENC_AGAIN) break;
    }
}

int ocv_recorder_preview(ocv_recorder *r, uint8_t *bgra, size_t cap, int *w, int *h, uint64_t *seq) {
    ocs_mutex_lock(&r->mu);
    *w = r->width; *h = r->height;
    int rc = 0;
    if (r->latest_seq != *seq) {
        if (cap < (size_t)r->width * (size_t)r->height * 4) {
            rc = -1;
        } else {
            ocv_i420_to_bgra(&r->latest, bgra, r->width * 4);
            *seq = r->latest_seq;
            rc = 1;
        }
    }
    ocs_mutex_unlock(&r->mu);
    return rc;
}

int ocv_recorder_start(ocv_recorder *r) {
    ocs_mutex_lock(&r->mu);
    int ok = r->state == OCV_REC_PREVIEW;
    if (ok) {
        r->state = OCV_REC_RECORDING;
        r->stop_requested = 0;
        r->q_len = 0;
        r->elapsed_ms = 0;
        r->frames = 0;
        ocs_cond_signal(&r->cv);
    }
    ocs_mutex_unlock(&r->mu);
    return ok ? 0 : -1;
}

void ocv_recorder_stop(ocv_recorder *r) {
    ocs_mutex_lock(&r->mu);
    if (r->state == OCV_REC_RECORDING) r->stop_requested = 1;
    ocs_cond_signal(&r->cv);
    ocs_mutex_unlock(&r->mu);
}

void ocv_recorder_status(ocv_recorder *r, ocv_rec_status *st) {
    ocs_mutex_lock(&r->mu);
    st->state = r->state;
    st->elapsed_ms = r->elapsed_ms;
    st->frames = r->frames;
    st->cap_ms = r->cap_ms;
    st->level = r->mic ? ocv_audio_level(r->mic) : 0;
    st->has_audio = r->has_audio;
    st->stepped_down = r->stepped_down;
    st->enc_width = r->enc_w;
    st->enc_height = r->enc_h;
    st->dropped_frames = r->dropped;
    st->screen = r->screen;
    st->computer_sound = r->loop != NULL;
    st->source_gone = r->source_gone;
    st->audio_only = r->audio_only;
    ocs_mutex_unlock(&r->mu);
}

int ocv_recorder_take(ocv_recorder *r, ocv_rec_result *out) {
    ocs_mutex_lock(&r->mu);
    int ok = r->state == OCV_REC_DONE && r->result.video;
    if (ok) { *out = r->result; memset(&r->result, 0, sizeof r->result); }
    ocs_mutex_unlock(&r->mu);
    return ok ? 0 : -1;
}

void ocv_recorder_close(ocv_recorder *r) {
    if (!r) return;
    if (r->threads_started || r->inset_started || r->audio_thread_only) {
        ocs_mutex_lock(&r->mu);
        r->quit = 1;
        ocs_cond_signal(&r->cv);
        ocs_mutex_unlock(&r->mu);
        if (r->threads_started) {
            ocs_thread_join(r->cap_thread);
            ocs_thread_join(r->enc_thread);
        }
        if (r->audio_thread_only) ocs_thread_join(r->enc_thread);
        if (r->inset_started) ocs_thread_join(r->inset_thread);
    }
    encode_end(r);
    if (r->cam) { ocv_capture_stop(r->cam); ocv_capture_close(r->cam); }
    if (r->inset) { ocv_capture_stop(r->inset); ocv_capture_close(r->inset); }
    ocv_audio_close(r->mic);
    ocv_audio_close(r->loop);
    if (r->proc_state) r->proc->close(r->proc_state);
    ocv_frame_free(&r->inset_latest);
    ocv_frame_free(&r->comp);
    ocv_frame_free(&r->latest);
    for (int i = 0; i < QUEUE_FRAMES; i++) ocv_frame_free(&r->pool[i]);
    ocv_rec_result_free(&r->result);
    free(r->speech);
    ocs_mutex_destroy(&r->mu);
    ocs_cond_destroy(&r->cv);
    free(r);
}

void ocv_rec_result_free(ocv_rec_result *res) {
    if (!res) return;
    free(res->video); free(res->poster); free(res->speech);
    memset(res, 0, sizeof *res);
}

/* ---- the poster ---------------------------------------------------------------------- */

int ocv_recorder_poster_index(const ocm_mp4_info *info) {
    const ocm_mp4_track *v = &info->video;
    int first = -1;
    for (uint32_t i = 0; i < v->n_samples; i++) {
        if (!v->samples[i].sync) continue;
        if (first < 0) first = (int)i;
        if (v->samples[i].dts >= v->timescale) return (int)i;
    }
    return first;
}

typedef struct { uint8_t *d; size_t n, cap; int bad; } jbuf;

static void jpeg_sink(void *ctx, void *data, int size) {
    jbuf *b = ctx;
    if (b->bad || size <= 0) return;
    if (b->n + (size_t)size > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 65536;
        while (cap < b->n + (size_t)size) cap *= 2;
        uint8_t *d = realloc(b->d, cap);
        if (!d) { b->bad = 1; return; }
        b->d = d; b->cap = cap;
    }
    memcpy(b->d + b->n, data, (size_t)size);
    b->n += (size_t)size;
}

int ocv_recorder_poster_jpeg(const uint8_t *mp4, size_t len, uint8_t **jpeg, size_t *jpeg_len,
                            int *width, int *height) {
    *jpeg = NULL; *jpeg_len = 0;
    ocm_mp4_info info;
    if (ocm_mp4_parse(mp4, len, &info) != 0) return -1;
    int idx = ocv_recorder_poster_index(&info);
    int rc = -1;
    ocm_vp9dec *d = idx >= 0 ? ocm_vp9dec_open() : NULL;
    uint8_t *rgb = NULL;
    if (d) {
        const ocm_mp4_sample *s = &info.video.samples[idx];
        ocm_frame f;
        if (ocm_vp9dec_decode(d, mp4 + s->offset, s->size, 0, &f) == 0) {
            size_t px = (size_t)f.width * (size_t)f.height;
            rgb = malloc(px * 4);
            if (rgb) {
                ocv_i420_to_bgra(&f, rgb, f.width * 4);
                /* BGRA to RGB in place. */
                for (size_t i = 0; i < px; i++) {
                    uint8_t b = rgb[4 * i], g = rgb[4 * i + 1], rr = rgb[4 * i + 2];
                    rgb[3 * i] = rr; rgb[3 * i + 1] = g; rgb[3 * i + 2] = b;
                }
                jbuf out = {0};
                if (stbi_write_jpg_to_func(jpeg_sink, &out, f.width, f.height, 3, rgb, 82) && !out.bad) {
                    *jpeg = out.d; *jpeg_len = out.n;
                    if (width) *width = f.width;
                    if (height) *height = f.height;
                    rc = 0;
                } else {
                    free(out.d);
                }
            }
        }
    }
    free(rgb);
    ocm_vp9dec_close(d);
    ocm_mp4_info_free(&info);
    return rc;
}
