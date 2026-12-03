/* Tests for the video message media core (REQ-162–165, ARCH-110,
 * docs/details/VIDEO-MESSAGES.md §11): the MP4 writer and reader (including a mutation
 * fuzz of the reader), the VP9 and Opus round trips, the recorder against the
 * synthetic camera and tone, and the player with the synthetic sink.
 *
 * Everything runs on the held media clock (ocv_media_clock_hold), which only
 * the tests move, with one encoder thread: the camera and the screen are read
 * as their frames fall due, and the recorder and the player are stepped
 * (ocv_recorder_step, ocv_player_step) on this thread, so what they do is
 * theirs, never the host's speed. */
#define _POSIX_C_SOURCE 200809L
#include "check.h"
#include "ocv/capture.h"
#include "ocm/codec.h"
#include "ocm/mp4.h"
#include "ocv/player.h"
#include "ocv/recorder.h"
#include "ocv/audio_dev.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What the GUI records within against a daemon on its default cap
 * (OPENCHIME_MAX_VIDEO_SIZE, 160 MiB). */
#define TEST_VIDEO_BUDGET ocv_recorder_budget(160ull * 1024 * 1024)

/* The next frame from a started capture, read the moment it falls due: the
 * held clock moved on to `due_us` first, if it is not there yet. 1, or what
 * the capture answered. */
static int next_at(ocv_capture *c, int64_t due_us, ocm_frame *f) {
    int64_t now = ocv_media_clock_us();
    if (due_us > now) ocv_media_clock_advance_us(due_us - now);
    return ocv_capture_next(c, f, 0);
}

/* ---- MP4 --------------------------------------------------------------------------- */

/* A file of recognisable fake samples: video packet i is i+1 bytes of (i & 0xFF)
 * at 30 fps with a keyframe every 10; audio packet j is 20 bytes of 0xA0|j&15. */
static int build_fake(uint8_t **out, size_t *len, uint32_t *dur, int nv, int na) {
    ocm_mp4_writer *w = ocm_mp4_writer_open(640, 360);
    if (!w) return -1;
    uint8_t buf[512];
    int vi = 0, ai = 0;
    while (vi < nv || ai < na) {
        /* Interleave by time, as the recorder does. */
        int64_t vt = (int64_t)vi * 1000000 / 30, at = (int64_t)ai * 20000;
        if (vi < nv && (ai >= na || vt <= at)) {
            memset(buf, vi & 0xFF, (size_t)vi % 400 + 1);
            if (ocm_mp4_write_video(w, buf, (size_t)vi % 400 + 1, 5000000 + vt, vi % 10 == 0) != 0) { ocm_mp4_writer_abort(w); return -1; }
            vi++;
        } else {
            memset(buf, 0xA0 | (ai & 15), 20);
            if (ocm_mp4_write_audio(w, buf, 20, 960) != 0) { ocm_mp4_writer_abort(w); return -1; }
            ai++;
        }
    }
    return ocm_mp4_writer_finish(w, out, len, dur);
}

static void test_mp4_roundtrip(void) {
    uint8_t *file = NULL; size_t len = 0; uint32_t dur = 0;
    CHECK(build_fake(&file, &len, &dur, 90, 150) == 0);
    if (!file) return;
    /* moov before mdat: ftyp, then moov at offset 28. */
    CHECK(len > 64 && memcmp(file + 4, "ftyp", 4) == 0 && memcmp(file + 28 + 4, "moov", 4) == 0);

    ocm_mp4_info info;
    CHECK(ocm_mp4_parse(file, len, &info) == 0);
    CHECK(info.width == 640 && info.height == 360);
    CHECK(info.video.present && info.video.n_samples == 90 && info.video.timescale == 90000);
    CHECK(info.audio.present && info.audio.n_samples == 150 && info.audio.timescale == 48000);
    CHECK(info.opus_channels == 1 && info.opus_preskip == 312);
    int ok = 1;
    for (uint32_t i = 0; i < info.video.n_samples; i++) {
        const ocm_mp4_sample *s = &info.video.samples[i];
        if (s->size != i % 400 + 1 || s->dts != (uint64_t)i * 3000 || s->sync != (i % 10 == 0)) ok = 0;
        for (uint32_t k = 0; k < s->size; k++) if (file[s->offset + k] != (i & 0xFF)) ok = 0;
    }
    CHECK(ok);
    ok = 1;
    for (uint32_t j = 0; j < info.audio.n_samples; j++) {
        const ocm_mp4_sample *s = &info.audio.samples[j];
        if (s->size != 20 || s->dts != (uint64_t)j * 960 || file[s->offset] != (0xA0 | (j & 15))) ok = 0;
    }
    CHECK(ok);
    /* Video lasts 90 frames = 3000 ms; audio 150×20 ms less the pre-skip. */
    CHECK(info.duration_ms == 3000 && dur == 3000);
    CHECK(ocm_mp4_keyframe_before(&info, 45 * 3000) == 40);
    CHECK(ocm_mp4_keyframe_before(&info, 0) == 0);
    ocm_mp4_info_free(&info);

    /* A first frame that is not a keyframe, and time going backwards, are refused. */
    ocm_mp4_writer *w = ocm_mp4_writer_open(64, 64);
    uint8_t b[4] = {1, 2, 3, 4};
    CHECK(ocm_mp4_write_video(w, b, 4, 0, 0) != 0);
    CHECK(ocm_mp4_write_video(w, b, 4, 100, 1) == 0);
    CHECK(ocm_mp4_write_video(w, b, 4, 50, 0) != 0);
    ocm_mp4_writer_abort(w);
    free(file);
}

/* Audio only, as a read-aloud render is: one Opus track, no video, accepted by
 * the same reader; a video writer still needs its video, an audio writer its audio. */
static void test_mp4_audio_only(void) {
    ocm_mp4_writer *w = ocm_mp4_writer_open_audio(24000);
    CHECK(w != NULL);
    if (!w) return;
    uint8_t pkt[24];
    int ok = 1;
    for (unsigned j = 0; j < 100; j++) {
        memset(pkt, (int)(0xB0 | (j & 15)), sizeof pkt);
        if (ocm_mp4_write_audio(w, pkt, 10 + j % 14, 960) != 0) ok = 0;
    }
    CHECK(ok);
    uint8_t b[4] = {1, 2, 3, 4};
    CHECK(ocm_mp4_write_video(w, b, 4, 0, 1) != 0);
    uint8_t *file = NULL; size_t len = 0; uint32_t dur = 0;
    CHECK(ocm_mp4_writer_finish(w, &file, &len, &dur) == 0);
    if (!file) return;
    ocm_mp4_info info;
    CHECK(ocm_mp4_parse(file, len, &info) == 0);
    CHECK(!info.video.present && info.width == 0);
    CHECK(info.audio.present && info.audio.n_samples == 100 && info.audio.timescale == 48000);
    CHECK(info.opus_channels == 1 && info.opus_preskip == 312);
    ok = 1;
    for (uint32_t j = 0; j < info.audio.n_samples; j++) {
        const ocm_mp4_sample *s = &info.audio.samples[j];
        if (s->size != 10 + j % 14 || s->dts != (uint64_t)j * 960 || file[s->offset] != (0xB0 | (j & 15))) ok = 0;
    }
    CHECK(ok);
    /* 100 × 20 ms less the 312-sample pre-skip (6.5 ms). */
    CHECK(info.duration_ms == 1993 && dur == 1993);
    CHECK(ocm_mp4_keyframe_before(&info, 0) == -1);
    ocm_mp4_info_free(&info);
    free(file);

    w = ocm_mp4_writer_open_audio(24000);
    CHECK(ocm_mp4_writer_finish(w, &file, &len, &dur) != 0);         /* nothing written */
    w = ocm_mp4_writer_open(64, 64);
    CHECK(ocm_mp4_write_audio(w, pkt, 20, 960) == 0);
    CHECK(ocm_mp4_writer_finish(w, &file, &len, &dur) != 0);         /* a video file with no video */
    CHECK(ocm_mp4_writer_open_audio(0) == NULL);
}

/* A read-aloud rendering plays: an audio-only file has no picture, so the player
 * runs on the audio clock alone and ends where the audio does (ARCH-111). */
static void test_player_audio_only(void) {
    setenv("OPENCHIME_DEV_AUDIO", "synthetic", 1);
    ocm_opusenc *enc = ocm_opusenc_open();
    CHECK(enc != NULL);
    if (!enc) return;
    ocm_mp4_writer *w = ocm_mp4_writer_open_audio(OCM_OPUS_RATE);
    CHECK(w != NULL);
    int16_t pcm[OCM_OPUS_FRAME];
    uint8_t pkt[OCM_OPUS_MAX_PACKET];
    int ok = 1;
    for (int f = 0; f < 15; f++) {                        /* 300 ms: the fault shows at any length */
        for (int i = 0; i < OCM_OPUS_FRAME; i++)
            pcm[i] = (int16_t)(8000 * sin(2 * M_PI * 440.0 * (f * OCM_OPUS_FRAME + i) / OCM_OPUS_RATE));
        int n = ocm_opusenc_encode(enc, pcm, pkt, sizeof pkt);
        if (n <= 0 || ocm_mp4_write_audio(w, pkt, (size_t)n, OCM_OPUS_FRAME) != 0) ok = 0;
    }
    ocm_opusenc_close(enc);
    CHECK(ok);
    uint8_t *file = NULL; size_t len = 0; uint32_t dur = 0;
    CHECK(ocm_mp4_writer_finish(w, &file, &len, &dur) == 0);
    if (!file) return;

    ocv_player *p = ocv_player_open_stepped(file, len);
    CHECK(p != NULL);
    if (p) {
        ocv_player_play(p);
        ocv_player_status st;
        /* It must REACH THE END, not merely start: the clock of an audio-only
         * file is the speaker's own count of what it has consumed, so any frame
         * handed over and not counted leaves the clock short of the duration for
         * ever. The player then stays PLAYING on a file that is long finished,
         * which is silent to every other assertion here -- and to a listener it
         * is a channel that reads one message aloud and then nothing, ever
         * (REQ-291). Two seconds of the clock, 10 ms at a time, for 300 ms of
         * audio. */
        int ended = 0;
        for (int ms = 0; ms <= 2000 && !ended; ms += 10) {
            ocv_player_step(p);
            ocv_player_status_get(p, &st);
            ended = st.state == OCV_PLAYER_ENDED;
            if (!ended) ocv_media_clock_advance_us(10000);
        }
        ocv_player_status_get(p, &st);
        CHECK(ended && st.has_audio && st.duration_ms == dur);
        CHECK(st.position_ms == dur);
        CHECK(st.state != OCV_PLAYER_ERROR);
        /* No picture, ever: a frame request is answered with nothing rather than
         * with a stale or invented one. */
        CHECK(ocv_player_frame(p, NULL, 0, NULL, NULL, NULL) == 0);
        ocv_player_close(p);
    }
    free(file);
    unsetenv("OPENCHIME_DEV_AUDIO");
}

static uint32_t rng_state = 12345;
static uint32_t rnd(void) { rng_state = rng_state * 1103515245u + 12345u; return rng_state >> 8; }

static void test_mp4_fuzz(void) {
    uint8_t *file = NULL; size_t len = 0; uint32_t dur;
    CHECK(build_fake(&file, &len, &dur, 60, 100) == 0);
    if (!file) return;
    uint8_t *m = malloc(len);
    int accepted = 0, rejected = 0;
    for (int iter = 0; iter < 3000; iter++) {
        memcpy(m, file, len);
        size_t n = len;
        int kind = iter % 4;
        if (kind == 0) {                          /* flip bytes in the header region */
            int flips = 1 + (int)(rnd() % 8);
            for (int f = 0; f < flips; f++) m[rnd() % (len < 4096 ? len : 4096)] ^= (uint8_t)(1 + rnd() % 255);
        } else if (kind == 1) {                   /* truncate */
            n = rnd() % len;
        } else if (kind == 2) {                   /* a box size set to something hostile */
            size_t at = rnd() % (len < 2048 ? len - 4 : 2044);
            uint32_t v = (rnd() % 3 == 0) ? 0xFFFFFFFFu : rnd();
            m[at] = (uint8_t)(v >> 24); m[at + 1] = (uint8_t)(v >> 16); m[at + 2] = (uint8_t)(v >> 8); m[at + 3] = (uint8_t)v;
        } else {                                  /* random bytes throughout */
            for (size_t k = 0; k < 64; k++) m[rnd() % len] = (uint8_t)rnd();
        }
        ocm_mp4_info info;
        if (ocm_mp4_parse(m, n, &info) == 0) {
            /* Whatever is accepted must be internally consistent. */
            int ok = 1;
            for (uint32_t i = 0; i < info.video.n_samples; i++)
                if (info.video.samples[i].offset + info.video.samples[i].size > n) ok = 0;
            for (uint32_t i = 0; i < info.audio.n_samples; i++)
                if (info.audio.samples[i].offset + info.audio.samples[i].size > n) ok = 0;
            CHECK(ok);
            accepted++;
            ocm_mp4_info_free(&info);
        } else {
            rejected++;
        }
    }
    CHECK(rejected > 0);
    printf("  mp4 fuzz: %d accepted, %d rejected\n", accepted, rejected);
    /* Pure noise is refused. */
    for (size_t k = 0; k < len; k++) m[k] = (uint8_t)rnd();
    ocm_mp4_info info;
    CHECK(ocm_mp4_parse(m, len, &info) != 0);
    CHECK(ocm_mp4_parse(NULL, 0, &info) != 0);
    free(m);
    free(file);
}

/* ---- codecs ------------------------------------------------------------------------ */

typedef struct { uint8_t *d[64]; size_t n[64]; int64_t pts[64]; int key[64]; int count; } pkts;

static void keep_packet(void *ctx, const ocm_packet *p) {
    pkts *k = ctx;
    if (k->count >= 64) return;
    k->d[k->count] = malloc(p->len);
    memcpy(k->d[k->count], p->data, p->len);
    k->n[k->count] = p->len; k->pts[k->count] = p->pts_us; k->key[k->count] = p->keyframe;
    k->count++;
}

static double psnr_y(const ocm_frame *a, const ocm_frame *b) {
    double se = 0;
    for (int y = 0; y < a->height; y++)
        for (int x = 0; x < a->width; x++) {
            int d = a->plane[0][y * a->stride[0] + x] - b->plane[0][y * b->stride[0] + x];
            se += d * d;
        }
    double mse = se / (a->width * a->height);
    return mse <= 0 ? 99.0 : 10.0 * log10(255.0 * 255.0 / mse);
}

/* The test camera stamps each frame at its own time, a frame period apart, as
 * a camera's sensor does -- not at whatever moment a late reader took it. A
 * reader a frame and a half behind, then on time again, must not find two
 * frames stamped half a period apart: a player shows frames by their stamps,
 * and has to drop one of two that fall due together. */
static void test_synthetic_camera_pacing(void) {
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    int err;
    ocv_capture *cam = ocv_capture_open(NULL, 320, 180, 30, &err);
    CHECK(cam != NULL && err == OCV_CAP_OK);
    if (!cam) return;
    CHECK(ocv_capture_start(cam) == OCV_CAP_OK);
    const int64_t period = 1000000 / 30;
    ocm_frame f;
    CHECK(ocv_capture_next(cam, &f, 0) == 1);                    /* the first is due at once */
    int64_t prev = f.pts_us, min_gap = INT64_MAX;
    ocv_media_clock_advance_us(period * 3 / 2);                  /* the reader, a frame and a half late */
    for (int i = 0; i < 4; i++) {
        if (next_at(cam, prev + period, &f) != 1) { CHECK(0); break; }
        if (f.pts_us - prev < min_gap) min_gap = f.pts_us - prev;
        prev = f.pts_us;
    }
    CHECK(min_gap == period);
    ocv_capture_stop(cam);
    ocv_capture_close(cam);
}

/* The screen front end paces still frames out at the frame rate, and stamps
 * each at the time it was due, as the camera does. A reader a period and a half
 * late, then on time again -- a sender's capture thread held up for a moment --
 * once got a frame stamped late and the next stamped on time, half a period
 * apart; the receiving player shows frames by their stamps and drops one of two
 * that fall due together, so a share showed fewer frames than were sent. */
static void test_screen_pacing(void) {
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    int err;
    ocv_capture *c = ocv_capture_open_screen("screen:synthetic", 640, 400, 30, &err);
    CHECK(c != NULL && err == OCV_CAP_OK);
    if (!c) return;
    CHECK(ocv_capture_start(c) == OCV_CAP_OK);
    const int64_t period = 1000000 / 30;
    ocm_frame f;
    CHECK(ocv_capture_next(c, &f, 0) == 1);                      /* the first is due at once */
    CHECK(ocv_capture_next(c, &f, 0) == 0);                      /* the next a period on, not yet */
    CHECK(next_at(c, f.pts_us + period, &f) == 1);
    int64_t prev = f.pts_us, min_gap = INT64_MAX;
    ocv_media_clock_advance_us(period * 3 / 2);                  /* the sender, held up */
    for (int i = 0; i < 4; i++) {
        if (next_at(c, prev + period, &f) != 1) { CHECK(0); break; }
        if (f.pts_us - prev < min_gap) min_gap = f.pts_us - prev;
        prev = f.pts_us;
    }
    CHECK(min_gap == period);
    /* Held up for whole periods: no burst of catch-up frames -- one frame, then
     * nothing until a period after it -- and never a stamp that goes back. */
    ocv_media_clock_advance_us(period * 4);
    int64_t before = prev;
    CHECK(ocv_capture_next(c, &f, 0) == 1 && f.pts_us > before);
    prev = f.pts_us;
    CHECK(ocv_capture_next(c, &f, 0) == 0);
    CHECK(next_at(c, prev + period, &f) == 1 && f.pts_us - prev == period);
    ocv_capture_stop(c);
    ocv_capture_close(c);
}

static void test_vp9_roundtrip(void) {
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    int err;
    ocv_capture *cam = ocv_capture_open(NULL, 1280, 720, 30, &err);
    CHECK(cam != NULL && err == OCV_CAP_OK);
    if (!cam) return;
    CHECK(ocv_capture_start(cam) == OCV_CAP_OK);
    ocm_vp9enc *enc = ocm_vp9enc_open(1280, 720, 30);
    ocm_vp9dec *dec = ocm_vp9dec_open();
    CHECK(enc && dec);
    ocm_frame src[10];
    pkts k = {0};
    int frames = 0;
    int64_t due = ocv_media_clock_us();
    for (int i = 0; i < 10; i++) {
        ocm_frame f;
        if (next_at(cam, due, &f) != 1) break;
        due = f.pts_us + 1000000 / 30;
        ocv_frame_alloc(&src[i], f.width, f.height);
        ocv_frame_copy(&src[i], &f);
        CHECK(ocm_vp9enc_encode(enc, &f, 0, keep_packet, &k) == 0);
        frames++;
    }
    CHECK(ocm_vp9enc_encode(enc, NULL, 0, keep_packet, &k) == 0);
    CHECK(frames == 10 && k.count == 10);
    CHECK(k.count > 0 && k.key[0]);
    double worst = 99;
    int order_ok = 1, first_num = -1;
    for (int i = 0; i < k.count && i < frames; i++) {
        ocm_frame out;
        CHECK(ocm_vp9dec_decode(dec, k.d[i], k.n[i], k.pts[i], &out) == 0);
        CHECK(out.width == 1280 && out.height == 720);
        double p = psnr_y(&src[i], &out);
        if (p < worst) worst = p;
        int num = ocv_capture_synthetic_frame_number(&out);
        if (i == 0) first_num = num;
        else if (num != first_num + i) order_ok = 0;
        CHECK(k.pts[i] == src[i].pts_us);
    }
    printf("  vp9 720p worst luma PSNR %.1f dB\n", worst);
    CHECK(worst > 35.0);
    CHECK(order_ok && first_num >= 0);
    for (int i = 0; i < k.count; i++) free(k.d[i]);
    for (int i = 0; i < frames; i++) ocv_frame_free(&src[i]);
    ocm_vp9enc_close(enc);
    ocm_vp9dec_close(dec);
    ocv_capture_stop(cam);
    ocv_capture_close(cam);
}

static void test_opus_roundtrip(void) {
    ocm_opusenc *e = ocm_opusenc_open();
    ocm_opusdec *d = ocm_opusdec_open(1);
    CHECK(e && d);
    if (!e || !d) { ocm_opusenc_close(e); ocm_opusdec_close(d); return; }
    int la = ocm_opusenc_lookahead(e);
    CHECK(la > 0 && la <= (int)OCM_MP4_OPUS_PRESKIP);
    enum { BLOCKS = 25 };                                   /* half a second */
    static int16_t in[BLOCKS * OCM_OPUS_FRAME], out[BLOCKS * OCM_OPUS_FRAME];
    /* A chirp, from 200 Hz up 800 Hz a second: unlike a steady tone it has only
     * one alignment. */
    for (int i = 0; i < BLOCKS * OCM_OPUS_FRAME; i++) {
        double t = (double)i / 48000;
        in[i] = (int16_t)(10000 * sin(2 * M_PI * (200.0 * t + 400.0 * t * t)));
    }
    int got = 0;
    for (int b = 0; b < BLOCKS; b++) {
        uint8_t pkt[OCM_OPUS_MAX_PACKET];
        int n = ocm_opusenc_encode(e, in + b * OCM_OPUS_FRAME, pkt, sizeof pkt);
        CHECK(n > 0);
        int m = ocm_opusdec_decode(d, pkt, (size_t)n, out + got, BLOCKS * OCM_OPUS_FRAME - got);
        CHECK(m == OCM_OPUS_FRAME);
        if (m > 0) got += m;
    }
    /* Compare after the codec's delay — searched for within the resampler's
     * phase of the look-ahead, not assumed, since the decoder's alignment is what
     * is being checked: the chirp lines up at one lag only, so a decoder out of
     * step by more leaves no lag here with the signal on it. 100 ms of settling
     * is skipped. */
    double snr = -99;
    int best_lag = -1;
    for (int lag = la - 8; lag <= la + 8; lag++) {
        double sig = 0, noise = 0;
        for (int i = 4800; i + lag < got; i++) {
            double s = in[i], r = out[i + lag];
            sig += s * s; noise += (s - r) * (s - r);
        }
        double v = 10 * log10(sig / (noise > 0 ? noise : 1));
        if (v > snr) { snr = v; best_lag = lag; }
    }
    printf("  opus lag %d (look-ahead %d)\n", best_lag, la);
    CHECK(best_lag > la - 8 && best_lag < la + 8);          /* a peak inside the search, not its edge */
    printf("  opus chirp SNR %.1f dB\n", snr);
    CHECK(snr > 10.0);
    ocm_opusenc_close(e);
    ocm_opusdec_close(d);
}

/* ---- recorder ----------------------------------------------------------------------- */

/* Whether the recorder, stepped, is in `want`. */
static int rec_state(ocv_recorder *r, ocv_rec_state want, ocv_rec_status *st) {
    ocv_recorder_step(r);
    ocv_recorder_status(r, st);
    return st->state == want;
}

/* A recording on the held media clock: the recorder stepped and the clock moved
 * one camera frame at a time, each frame taken into the recording before the
 * next, until `until` holds of the status or the recording has stopped. How
 * many frames it holds, where it stops and how its tracks end are then the
 * recorder's doing, not the host's speed. 1 when it got there. */
static int rec_sweep(ocv_recorder *r, int fps, int (*until)(const ocv_rec_status *), ocv_rec_status *st) {
    for (int i = 0; i < 100000; i++) {
        ocv_recorder_step(r);
        ocv_recorder_status(r, st);
        if (st->state != OCV_REC_RECORDING) return 1;
        if (until && until(st)) return 1;
        ocv_media_clock_advance_us(1000000 / fps);
    }
    return 0;
}
static int half_second_in(const ocv_rec_status *st) { return st->elapsed_ms >= 500; }
static int some_encoded(const ocv_rec_status *st) { return st->elapsed_ms > 0; }
static int recorded_300ms(const ocv_rec_status *st) { return st->elapsed_ms >= 300; }

/* Playback on the held media clock: the player stepped and the clock moved
 * `step_ms` at a time, until `until` holds or it has ended. 1 when it got
 * there. */
static int play_done(ocv_player *p, int (*until)(const ocv_player_status *, void *), void *ctx) {
    ocv_player_status st;
    ocv_player_status_get(p, &st);
    return st.state == OCV_PLAYER_ENDED || st.state == OCV_PLAYER_ERROR || (until && until(&st, ctx));
}
static int play_sweep(ocv_player *p, int step_ms, int (*until)(const ocv_player_status *, void *), void *ctx) {
    for (int i = 0; i < 100000; i++) {
        ocv_player_step(p);
        if (play_done(p, until, ctx)) return 1;
        ocv_media_clock_advance_us((int64_t)step_ms * 1000);
    }
    return 0;
}

/* A recording's file as a player reads it: a video track and an Opus track,
 * lasting what the recorder said it lasts, to within 50 ms. */
static int file_ok(const uint8_t *mp4, size_t len, uint32_t duration_ms) {
    ocm_mp4_info info;
    if (!mp4 || ocm_mp4_parse(mp4, len, &info) != 0) return 0;
    int ok = info.video.present && info.audio.present && info.opus_channels == 1 &&
             (info.duration_ms > duration_ms ? info.duration_ms - duration_ms : duration_ms - info.duration_ms) <= 50;
    if (!ok) printf("  the file: video %d, audio %d, %u ms against %u\n", info.video.present, info.audio.present,
                    info.duration_ms, duration_ms);
    ocm_mp4_info_free(&info);
    return ok;
}

static ocv_rec_result g_rec;          /* shared with the player tests */

static void test_recorder(void) {
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    setenv("OPENCHIME_DEV_AUDIO", "synthetic", 1);
    setenv("OPENCHIME_DEV_VIDEO_CAP_MS", "2200", 1);   /* past the 2 s keyframe: the poster and the slow decoder need it */
    ocv_recorder_opts o = { .width = 640, .height = 360, .fps = 30, .max_bytes = TEST_VIDEO_BUDGET };
    int err;
    ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
    CHECK(r != NULL && err == OCV_REC_OK);
    if (!r) return;

    ocv_rec_status st;
    ocv_recorder_status(r, &st);
    CHECK(st.state == OCV_REC_PREVIEW && st.cap_ms == 2200 && st.has_audio);
    static uint8_t bgra[640 * 360 * 4];                     /* preview only: nothing recorded */
    int w, h; uint64_t seq = 0;
    CHECK(ocv_recorder_preview(r, bgra, sizeof bgra, &w, &h, &seq) == 1 && w == 640 && h == 360);
    CHECK(ocv_recorder_preview(r, bgra, sizeof bgra, &w, &h, &seq) == 0);   /* nothing newer yet */
    CHECK(ocv_recorder_preview(r, bgra, 16, &w, &h, &(uint64_t){0}) == -1);

    CHECK(ocv_recorder_start(r) == 0);
    CHECK(ocv_recorder_start(r) != 0);
    /* The cap stops it without a stop call. */
    CHECK(rec_sweep(r, 30, NULL, &st));
    CHECK(rec_state(r, OCV_REC_DONE, &st));
    CHECK(st.dropped_frames == 0);                          /* every frame taken as it came */
    CHECK(ocv_recorder_take(r, &g_rec) == 0);
    ocv_recorder_close(r);

    printf("  recorded %u ms, %zu bytes, poster %zu bytes\n", g_rec.duration_ms, g_rec.video_len, g_rec.poster_len);
    CHECK(g_rec.video && g_rec.poster);
    CHECK(g_rec.width == 640 && g_rec.height == 360);
    CHECK(g_rec.duration_ms >= 2200);                       /* not stopped early */
    CHECK(g_rec.duration_ms <= 2200 + 40);                  /* nor late: within the last frame */
    CHECK(g_rec.poster_len > 2 && g_rec.poster[0] == 0xFF && g_rec.poster[1] == 0xD8);

    ocm_mp4_info info;
    CHECK(g_rec.video && ocm_mp4_parse(g_rec.video, g_rec.video_len, &info) == 0);
    if (g_rec.video && info.video.present) {
        uint64_t vms = info.video.duration * 1000 / info.video.timescale;
        uint64_t ams = info.audio.present ? (info.audio.duration - info.opus_preskip) * 1000 / 48000 : 0;
        printf("  video track %llu ms, audio track %llu ms, %u frames\n", (unsigned long long)vms,
               (unsigned long long)ams, info.video.n_samples);
        CHECK(info.audio.present);
        /* Every frame of 2.2 s the camera made is in it, and its tracks end
         * together: the clock was moved a frame at a time (rec_sweep). */
        CHECK(llabs((long long)vms - (long long)ams) < 40 + 20);   /* within a frame and an Opus block */
        CHECK(info.video.n_samples == 67);                  /* 0 to 2.2 s at 30 fps */
        CHECK(info.video.samples[0].sync);
        int k = ocv_recorder_poster_index(&info);
        CHECK(k >= 0 && info.video.samples[k].sync);
        CHECK(k > 0 && info.video.samples[k].dts >= info.video.timescale);
        ocm_mp4_info_free(&info);
    }
    CHECK(file_ok(g_rec.video, g_rec.video_len, g_rec.duration_ms));

    /* Stopping early. */
    setenv("OPENCHIME_DEV_VIDEO_CAP_MS", "300000", 1);
    r = ocv_recorder_open_stepped(&o, &err);
    CHECK(r != NULL);
    if (r) {
        CHECK(ocv_recorder_start(r) == 0);
        /* Stopped once half a second is recorded: what is kept is that, not
         * the five-minute cap. */
        CHECK(rec_sweep(r, 30, half_second_in, &st) && st.elapsed_ms >= 500);
        ocv_recorder_stop(r);
        uint32_t at_stop = st.elapsed_ms;
        CHECK(rec_state(r, OCV_REC_DONE, &st));
        ocv_rec_result res;
        CHECK(ocv_recorder_take(r, &res) == 0);
        CHECK(res.duration_ms >= at_stop);
        CHECK(res.duration_ms <= at_stop + 40);                 /* the last frame's span */
        CHECK(ocv_recorder_take(r, &res) != 0 || (ocv_rec_result_free(&res), 0));
        ocv_rec_result_free(&res);
        ocv_recorder_close(r);
    }
    /* The budget comes from the daemon's cap: 5 MiB short of it, a
     * thirty-second short of a small one, and no recording at all with none. */
    CHECK(ocv_recorder_budget(160ull * 1024 * 1024) == 155ull * 1024 * 1024);
    CHECK(ocv_recorder_budget(3200) == 3100);
    CHECK(ocv_recorder_budget(0) == 0);
    {
        ocv_recorder_opts on = o;
        on.max_bytes = 0;
        int e0 = 0;
        CHECK(ocv_recorder_open_stepped(&on, &e0) == NULL && e0 == OCV_REC_FAILED);
    }
    /* The byte budget stops a recording before the length cap does, so a take
     * can never outgrow the daemon's video cap. */
    {
        ocv_recorder_opts ob = o;
        ob.max_bytes = 40000;
        r = ocv_recorder_open_stepped(&ob, &err);
        CHECK(r != NULL);
        if (r) {
            CHECK(ocv_recorder_start(r) == 0);
            CHECK(rec_sweep(r, 30, NULL, &st));
            CHECK(rec_state(r, OCV_REC_DONE, &st));
            ocv_rec_result res;
            CHECK(ocv_recorder_take(r, &res) == 0);
            printf("  byte budget: %u ms, %zu bytes\n", res.duration_ms, res.video_len);
            CHECK(res.duration_ms < 60000 && res.video_len >= 40000 && res.video_len < 40000 + 60000);
            ocv_rec_result_free(&res);
            ocv_recorder_close(r);
        }
    }
    /* Closing mid-recording leaves nothing behind (ASan checks the leak). */
    r = ocv_recorder_open_stepped(&o, &err);
    if (r) {
        CHECK(ocv_recorder_start(r) == 0 && rec_state(r, OCV_REC_RECORDING, &st));
        CHECK(rec_sweep(r, 30, some_encoded, &st) && st.state == OCV_REC_RECORDING);
        ocv_recorder_close(r);
    }

    /* The OS blocks the camera. */
    setenv("OPENCHIME_DEV_CAPTURE", "denied", 1);
    r = ocv_recorder_open_stepped(&o, &err);
    CHECK(r == NULL && err == OCV_REC_CAMERA_DENIED);
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    unsetenv("OPENCHIME_DEV_VIDEO_CAP_MS");
}

/* ---- player ------------------------------------------------------------------------- */

static int seeked(const ocv_player_status *st, void *ctx) { return st->seeks > *(const uint64_t *)ctx; }
static int reached_frame(const ocv_player_status *st, void *ctx) {
    uint32_t k2_ms = *(const uint32_t *)ctx;
    return k2_ms > 0 && st->frame_ms >= k2_ms;
}

static void test_player(void) {
    if (!g_rec.video) return;
    setenv("OPENCHIME_DEV_AUDIO", "synthetic", 1);
    ocv_player *p = ocv_player_open_stepped(g_rec.video, g_rec.video_len);
    CHECK(p != NULL);
    if (!p) return;
    ocv_player_status st;
    ocv_player_status_get(p, &st);
    CHECK(st.presented >= 1);                               /* opened: the first frame shown */
    CHECK(st.state == OCV_PLAYER_PAUSED && st.duration_ms == g_rec.duration_ms && st.has_audio);
    CHECK(st.presented == 1);                               /* the first frame, shown paused */
    static uint8_t bgra[640 * 360 * 4];
    int w, h; uint64_t seq = 0;
    CHECK(ocv_player_frame(p, bgra, sizeof bgra, &w, &h, &seq) == 1 && w == 640 && h == 360);

    ocm_mp4_info info;
    uint32_t n_frames = 0;
    if (ocm_mp4_parse(g_rec.video, g_rec.video_len, &info) == 0) { n_frames = info.video.n_samples; }

    ocv_player_play(p);
    ocv_player_step(p);
    ocv_player_status_get(p, &st);
    CHECK(st.state == OCV_PLAYER_PLAYING);
    CHECK(play_sweep(p, 10, NULL, NULL));
    ocv_player_status_get(p, &st);
    CHECK(st.state == OCV_PLAYER_ENDED);
    printf("  played: presented %llu, dropped %llu of %u\n", (unsigned long long)st.presented,
           (unsigned long long)st.dropped, n_frames);
    CHECK(st.presented + st.dropped == n_frames);
    /* A decoder that keeps up drops none to keep the clock. */
    CHECK(st.dropped == 0);
    CHECK(st.position_ms == st.duration_ms);

    /* A seek lands on the keyframe at or before the target. */
    uint64_t seeks = st.seeks;
    ocv_player_seek(p, 2100);
    ocv_player_step(p);
    ocv_player_status_get(p, &st);
    CHECK(st.seeks == seeks + 1);
    int k = ocm_mp4_keyframe_before(&info, 2100 * 90);
    CHECK(k >= 0 && st.position_ms == (uint32_t)(info.video.samples[k].dts / 90));
    CHECK(st.state == OCV_PLAYER_PAUSED);

    /* A decoder slower than the frame rate drops frames rather than falling
     * behind: once the clock passes the next keyframe, the frames shown jump to it. */
    seeks = st.seeks;
    ocv_player_test_decode_delay(p, 60);
    ocv_player_seek(p, 0);
    CHECK(play_sweep(p, 10, seeked, &seeks));               /* its keyframe takes the slow decoder 60 ms */
    ocv_player_status_get(p, &st);
    uint64_t before_p = st.presented, before_d = st.dropped;
    int k2 = ocm_mp4_keyframe_before(&info, 2200 * 90);
    uint32_t k2_ms = k2 >= 0 ? (uint32_t)(info.video.samples[k2].dts / 90) : 0;
    ocv_player_play(p);
    /* Until the picture reaches the second keyframe (or the file ends): with
     * the decoder this slow -- its time passes on the clock too -- it can get
     * there only by dropping frames. */
    ocv_player_step(p);
    ocv_player_status_get(p, &st);
    CHECK(st.state == OCV_PLAYER_PLAYING);
    CHECK(play_sweep(p, 10, reached_frame, &k2_ms));
    ocv_player_status_get(p, &st);
    printf("  slow decoder: clock %u ms, frame %u ms, keyframe %u ms, dropped %llu\n", st.position_ms,
           st.frame_ms, k2_ms, (unsigned long long)(st.dropped - before_d));
    CHECK(st.dropped > before_d);
    CHECK(st.presented > before_p);
    CHECK(k2_ms > 0);                                       /* a second keyframe: the recording's every frame */
    CHECK(st.position_ms >= st.frame_ms);                   /* the clock follows the audio, ahead of the picture */
    CHECK(st.frame_ms >= k2_ms);                            /* and the picture caught up */
    ocv_player_close(p);
    ocm_mp4_info_free(&info);
}

/* ---- screen recording (REQ-162) ------------------------------------------------------ */

/* A frame's box, a view into it, the camera box's geometry. */
static void test_i420_view(void) {
    ocm_frame f, v;
    CHECK(ocv_frame_alloc(&f, 64, 48) == 0);
    ocv_i420_fill(&f, 16, 128, 128);
    CHECK(ocv_i420_view(&f, 3, 0, 8, 8, &v) != 0);          /* odd position */
    CHECK(ocv_i420_view(&f, 0, 0, 7, 8, &v) != 0);          /* odd size */
    CHECK(ocv_i420_view(&f, 60, 0, 8, 8, &v) != 0);         /* outside */
    CHECK(ocv_i420_view(&f, 56, 40, 8, 8, &v) == 0);        /* the last whole box */
    ocv_i420_fill(&v, 200, 90, 160);
    int inside = 1, outside = 1;
    for (int y = 0; y < 48; y++)
        for (int x = 0; x < 64; x++) {
            int in = x >= 56 && y >= 40, val = f.plane[0][y * f.stride[0] + x];
            if (in && val != 200) inside = 0;
            if (!in && val != 16) outside = 0;
        }
    CHECK(inside && outside);
    CHECK(f.plane[1][20 * f.stride[1] + 28] == 90 && f.plane[2][20 * f.stride[2] + 28] == 160);
    CHECK(f.plane[1][19 * f.stride[1] + 27] == 128);
    ocv_frame_free(&f);

    /* A fifth of the width, the camera's shape, 2% in from the chosen corner. */
    int x, y, w, h;
    ocv_inset_rect(1920, 1080, 640, 360, OCV_CORNER_BR, &x, &y, &w, &h);
    CHECK(w == 384 && h == 216 && x == 1920 - 38 - 384 && y == 1080 - 38 - 216);
    ocv_inset_rect(1920, 1080, 640, 360, OCV_CORNER_TL, &x, &y, &w, &h);
    CHECK(x == 38 && y == 38);
    ocv_inset_rect(1920, 1080, 640, 360, OCV_CORNER_TR, &x, &y, &w, &h);
    CHECK(x == 1920 - 38 - 384 && y == 38);
    ocv_inset_rect(1920, 1080, 640, 360, OCV_CORNER_BL, &x, &y, &w, &h);
    CHECK(x == 38 && y == 1080 - 38 - 216);
    /* A tall camera on a short frame is held to half the frame's height, and
     * everything stays even (a box must be a view). */
    ocv_inset_rect(1152, 720, 480, 640, OCV_CORNER_BR, &x, &y, &w, &h);
    CHECK(h <= 360 && !((x | y | w | h) & 1) && x + w <= 1152 && y + h <= 720);
}

/* The frames of a recording made on the held clock: every one the source made
 * over the span, each a period after the one before -- never closer, which is
 * a pacing defect, and never further apart, which is a frame lost or a stop.
 * In the track's timescale a period is timescale / fps, to within the tick the
 * stamps round to. */
static void check_frame_spacing(const ocm_mp4_track *v, int fps, uint32_t span_ms) {
    uint32_t want = span_ms * (uint32_t)fps / 1000;
    uint64_t period = v->timescale / (uint32_t)fps;
    printf("  %u frames in %u ms, asked for %d fps\n", v->n_samples, span_ms, fps);
    CHECK(v->n_samples >= want && v->n_samples <= want + 1);
    uint32_t off = 0;
    for (uint32_t i = 1; i < v->n_samples; i++) {
        uint64_t g = v->samples[i].dts - v->samples[i - 1].dts;
        if (v->samples[i].dts <= v->samples[i - 1].dts || g + 1 < period || g > period + 1) off++;
    }
    CHECK(off == 0);
}

/* Decode the video frame at sample `k` (from the keyframe before it) into `out`. */
static int decode_video_at(const uint8_t *mp4, const ocm_mp4_info *info, uint32_t k, ocm_frame *out) {
    int key = ocm_mp4_keyframe_before(info, info->video.samples[k].dts);
    if (key < 0) return -1;
    ocm_vp9dec *dec = ocm_vp9dec_open();
    if (!dec) return -1;
    int ok = -1;
    for (uint32_t i = (uint32_t)key; i <= k; i++) {
        ocm_frame f;
        const ocm_mp4_sample *s = &info->video.samples[i];
        if (ocm_vp9dec_decode(dec, mp4 + s->offset, s->size, (int64_t)i, &f) != 0) break;
        if (i == k && ocv_frame_alloc(out, f.width, f.height) == 0) { ocv_frame_copy(out, &f); ok = 0; }
    }
    ocm_vp9dec_close(dec);
    return ok;
}

/* How colourful a rectangle is: the mean distance of its chroma from grey. */
static double chroma_in(const ocm_frame *f, int x, int y, int w, int h) {
    double sum = 0;
    int n = 0;
    for (int j = y / 2; j < (y + h) / 2; j++)
        for (int i = x / 2; i < (x + w) / 2; i++) {
            sum += abs(f->plane[1][j * f->stride[1] + i] - 128) + abs(f->plane[2][j * f->stride[2] + i] - 128);
            n++;
        }
    return n ? sum / n : 0;
}

/* The whole audio track, decoded, pre-skip removed. */
static int16_t *decode_audio(const uint8_t *mp4, const ocm_mp4_info *info, size_t *n_out) {
    *n_out = 0;
    if (!info->audio.present) return NULL;
    size_t cap = (size_t)info->audio.n_samples * 960 + 960;
    int16_t *pcm = malloc(cap * sizeof *pcm);
    ocm_opusdec *d = ocm_opusdec_open(1);
    if (!pcm || !d) { free(pcm); ocm_opusdec_close(d); return NULL; }
    size_t n = 0;
    for (uint32_t i = 0; i < info->audio.n_samples; i++) {
        const ocm_mp4_sample *s = &info->audio.samples[i];
        int got = ocm_opusdec_decode(d, mp4 + s->offset, s->size, pcm + n, (int)(cap - n));
        if (got > 0) n += (size_t)got;
    }
    ocm_opusdec_close(d);
    size_t skip = info->opus_preskip < n ? info->opus_preskip : n;
    memmove(pcm, pcm + skip, (n - skip) * sizeof *pcm);
    *n_out = n - skip;
    return pcm;
}

/* The amplitude of one frequency in a stretch of samples (Goertzel). */
static double tone_amp(const int16_t *x, size_t n, double hz) {
    double w = 2 * 3.141592653589793 * hz / 48000.0, c = 2 * cos(w), s1 = 0, s2 = 0;
    for (size_t i = 0; i < n; i++) { double s0 = x[i] + c * s1 - s2; s2 = s1; s1 = s0; }
    double re = s1 - s2 * cos(w), im = s2 * sin(w);
    return 2.0 * sqrt(re * re + im * im) / (double)n;
}

static void test_screen_recording(void) {
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    setenv("OPENCHIME_DEV_AUDIO", "synthetic", 1);
    /* The microphone hears the computer's sound back, 20 ms late at half strength:
     * a room, on a machine with speakers. */
    setenv("OPENCHIME_DEV_MIC_ECHO", "1", 1);
    /* ...and the narrator draws breath before speaking, as a person does: half
     * a second from when the microphone opens, so the recording, which starts a
     * frame or so later, opens on the computer's sound alone. See below. */
    setenv("OPENCHIME_DEV_MIC_LEAD_MS", "500", 1);
    setenv("OPENCHIME_DEV_VIDEO_CAP_MS", "1500", 1);

    /* One recording, the camera in the top-left corner -- not the default, so a
     * recorder that ignored the choice would put it in the wrong place. Where
     * each corner's box goes is test_i420_view's (ocv_inset_rect, all four); what
     * this adds is that the recorder draws it where it was asked to. */
    for (int corner = OCV_CORNER_TL; corner <= OCV_CORNER_TL; corner++) {
        ocv_recorder_opts o = { .max_bytes = TEST_VIDEO_BUDGET, .height = 720, .fps = 30, .screen_id = "screen:synthetic",
                               .with_camera = 1, .corner = corner, .computer_sound = 1 };
        int err;
        ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
        CHECK(r != NULL && err == OCV_REC_OK);
        if (!r) continue;
        ocv_rec_status st;
        ocv_recorder_status(r, &st);
        CHECK(st.screen && st.computer_sound && st.has_audio);
        CHECK(ocv_recorder_start(r) == 0);
        CHECK(rec_sweep(r, 30, NULL, &st));
        CHECK(rec_state(r, OCV_REC_DONE, &st));
        ocv_rec_result res = {0};
        CHECK(ocv_recorder_take(r, &res) == 0);
        ocv_recorder_close(r);
        /* A 16:10 screen fitted inside 1280×720. */
        CHECK(res.width == 1152 && res.height == 720);
        /* It must not stop EARLY -- that would lose what was being recorded. */
        CHECK(res.duration_ms >= 1500);
        ocm_mp4_info info;
        if (!res.video || ocm_mp4_parse(res.video, res.video_len, &info) != 0) { CHECK(0); ocv_rec_result_free(&res); continue; }
        /* Every frame at the rate, though the screen changed five times a second. */
        check_frame_spacing(&info.video, 30, res.duration_ms);
        ocm_frame f;
        if (decode_video_at(res.video, &info, info.video.n_samples / 2, &f) == 0) {
            int x, y, w, h;
            ocv_inset_rect(f.width, f.height, 640, 360, corner, &x, &y, &w, &h);
            double box = chroma_in(&f, x + 8, y + 8, w - 16, h - 16);
            double page = chroma_in(&f, f.width / 2 - 100, f.height / 2 - 60, 200, 120);
            /* The opposite corner, where no box is. */
            int ox, oy, ow, oh;
            ocv_inset_rect(f.width, f.height, 640, 360, corner ^ 3, &ox, &oy, &ow, &oh);
            double away = chroma_in(&f, ox + 8, oy + 8, ow - 16, oh - 16);
            printf("  corner %d: box chroma %.1f, page %.1f, opposite corner %.1f\n", corner, box, page, away);
            CHECK(box > 40.0);                          /* the camera's colour bars */
            CHECK(page < 4.0 && away < 4.0);            /* the grey page */
            ocv_frame_free(&f);
        } else {
            CHECK(0);
        }
        /* Sound: the computer's once, the voice whole, over the last second, with
         * the narrator talking over the computer throughout it.
         *
         * The canceller learns the room from the computer's sound heard back
         * while nobody speaks, then holds what it learned through the talking.
         * Made to learn it UNDER the talking instead -- the narrator speaking
         * from the first sample, which is what this test once did -- it settles
         * wherever a steady tone over another steady tone happens to leave it:
         * the same signals through the same canceller, offline, gave the
         * computer's sound 0.64-1.57 of its level over 1440 starting phases,
         * past 1.26 (no canceller at all) now and then, and past any bound worth
         * asserting 0.35% of the time. With a pause first, the same sweep gave
         * 1.001-1.002 from a pause of a fifth of a second. Speech pauses, so the
         * pause is what a recording gets; the narrator takes one here too, and the
         * computer's sound must then come out once, the voice whole.
         *
         * The pause runs from when the microphone opens, not from when the
         * recording starts (the recorder reads and discards it until then), so
         * that the voice starts after the recording does is checked rather than
         * assumed: on the held clock the recording starts a frame after the
         * microphone opens, so the narrator starts a frame short of the pause in. */
        size_t n = 0;
        int16_t *pcm = decode_audio(res.video, &info, &n);
        if (pcm && n > 48000) {
            size_t onset = 0;
            while (onset + 960 <= n && tone_amp(pcm + onset, 960, 440) < 8000 * 0.5) onset += 960;
            printf("  corner %d: the narrator starts %zu ms in\n", corner, onset / 48);
            CHECK(onset >= 48000 / 5);                /* a fifth of a second of the room first */
            const int16_t *tail = pcm + n - 48000;
            CHECK(onset <= (size_t)(tail - pcm));     /* ...and talks through the last second */
            double a440 = tone_amp(tail, 48000, 440), a660 = tone_amp(tail, 48000, 660);
            printf("  corner %d: 440 Hz %.0f (mic 8000), 660 Hz %.0f (computer 6000)\n", corner, a440, a660);
            CHECK(a440 > 8000 * 0.9 && a440 < 8000 * 1.1);
            CHECK(a660 > 6000 * 0.9 && a660 < 6000 * 1.1);
        } else {
            CHECK(0);
        }
        free(pcm);
        CHECK(file_ok(res.video, res.video_len, res.duration_ms));
        ocm_mp4_info_free(&info);
        ocv_rec_result_free(&res);
    }
    /* The recording above plays the computer's sound back into the microphone
     * too (OPENCHIME_DEV_MIC_ECHO), and asserts the computer's sound comes out
     * once, while the narrator talks over it: the echo-only case is the easier
     * one, and an uncancelled echo (~1.26 times the level) fails that check
     * already. */
    unsetenv("OPENCHIME_DEV_MIC_LEAD_MS");
    setenv("OPENCHIME_DEV_VIDEO_CAP_MS", "1200", 1);   /* the last second is what is heard */
    unsetenv("OPENCHIME_DEV_MIC_ECHO");

    /* A window, no camera, no computer sound: no box anywhere, the microphone only. */
    {
        ocv_recorder_opts o = { .max_bytes = TEST_VIDEO_BUDGET, .height = 720, .fps = 30, .screen_id = "window:synthetic" };
        int err;
        ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
        CHECK(r != NULL);
        if (r) {
            ocv_rec_status st;
            CHECK(ocv_recorder_start(r) == 0);
            CHECK(rec_sweep(r, 30, NULL, &st));
            CHECK(rec_state(r, OCV_REC_DONE, &st));
            CHECK(!st.computer_sound);
            ocv_rec_result res = {0};
            CHECK(ocv_recorder_take(r, &res) == 0);
            ocv_recorder_close(r);
            ocm_mp4_info info;
            if (res.video && ocm_mp4_parse(res.video, res.video_len, &info) == 0) {
                ocm_frame f;
                if (decode_video_at(res.video, &info, info.video.n_samples / 2, &f) == 0) {
                    double all = chroma_in(&f, 0, 0, f.width, f.height);
                    printf("  window, no camera: chroma %.1f\n", all);
                    CHECK(all < 4.0);
                    ocv_frame_free(&f);
                }
                size_t n = 0;
                int16_t *pcm = decode_audio(res.video, &info, &n);
                if (pcm && n > 48000) {
                    const int16_t *tail = pcm + n - 48000;
                    printf("  window, microphone only: 440 Hz %.0f, 660 Hz %.0f\n",
                           tone_amp(tail, 48000, 440), tone_amp(tail, 48000, 660));
                    CHECK(tone_amp(tail, 48000, 440) > 6000 && tone_amp(tail, 48000, 660) < 500);
                }
                free(pcm);
                ocm_mp4_info_free(&info);
            }
            ocv_rec_result_free(&res);
        }
    }

    /* The window closes mid-recording: what came before it is kept. It closes
     * once the recorder has recorded 300 ms by its own clock, not at a time
     * counted from open, so a slow start cannot eat into what there is to keep. */
    setenv("OPENCHIME_DEV_VIDEO_CAP_MS", "300000", 1);
    {
        ocv_recorder_opts o = { .max_bytes = TEST_VIDEO_BUDGET, .height = 720, .fps = 30, .screen_id = "window:synthetic" };
        int err;
        ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
        CHECK(r != NULL);
        if (r) {
            ocv_rec_status st;
            CHECK(ocv_recorder_start(r) == 0);
            CHECK(rec_sweep(r, 30, recorded_300ms, &st));
            CHECK(st.state == OCV_REC_RECORDING && st.elapsed_ms >= 300);
            uint32_t recorded = st.elapsed_ms;
            ocv_capture_synthetic_screen_go_away();
            CHECK(rec_state(r, OCV_REC_DONE, &st));          /* at the next step, the clock not moved */
            CHECK(st.source_gone);
            ocv_rec_result res = {0};
            CHECK(ocv_recorder_take(r, &res) == 0);
            printf("  window gone after %u ms recorded: kept %u ms\n", recorded, res.duration_ms);
            /* It ends with the window, not at the 300 s cap: at the last frame
             * recorded, every frame before it encoded. */
            CHECK(res.duration_ms >= recorded);
            CHECK(res.duration_ms <= recorded + 40);
            ocv_rec_result_free(&res);
            ocv_recorder_close(r);
        }
    }
    /* Gone before anything was captured: refused as that. */
    setenv("OPENCHIME_DEV_SCREEN_GONE_MS", "0", 1);
    {
        ocv_recorder_opts o = { .max_bytes = TEST_VIDEO_BUDGET, .height = 720, .screen_id = "window:synthetic" };
        int err;
        ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
        CHECK(r == NULL && err == OCV_REC_SCREEN_GONE);
        if (r) ocv_recorder_close(r);
    }
    unsetenv("OPENCHIME_DEV_SCREEN_GONE_MS");
    /* The system refuses the capture. */
    setenv("OPENCHIME_DEV_CAPTURE", "denied", 1);
    {
        ocv_recorder_opts o = { .max_bytes = TEST_VIDEO_BUDGET, .height = 720, .screen_id = "screen:synthetic" };
        int err;
        ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
        CHECK(r == NULL && err == OCV_REC_SCREEN_DENIED);
        if (r) ocv_recorder_close(r);
    }
    setenv("OPENCHIME_DEV_CAPTURE", "synthetic", 1);
    unsetenv("OPENCHIME_DEV_VIDEO_CAP_MS");
}

int run_media_tests(void) {
    printf("media:\n");
    ocv_media_clock_hold();
    ocm_vp9enc_set_threads(1);
    test_mp4_roundtrip();
    test_mp4_audio_only();
    test_player_audio_only();
    test_mp4_fuzz();
    test_synthetic_camera_pacing();
    test_screen_pacing();
    test_vp9_roundtrip();
    test_opus_roundtrip();
    test_recorder();
    test_i420_view();
    test_screen_recording();
    test_player();
    ocv_rec_result_free(&g_rec);
    unsetenv("OPENCHIME_DEV_CAPTURE");
    unsetenv("OPENCHIME_DEV_AUDIO");
    ocm_vp9enc_set_threads(0);
    ocv_media_clock_advance_us(0);
    return failures;
}
