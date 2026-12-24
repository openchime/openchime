/* Tests for the video message's file (REQ-162-165, ARCH-110,
 * docs/details/VIDEO-MESSAGES.md §11): the MP4 writer and reader over fake
 * samples, a video message's two tracks and a read-aloud render's audio alone,
 * written and read back exactly. No codec runs there: the samples are bytes the
 * test makes. Last, an audio clip (REQ-273) recorded from the synthetic
 * microphone on the held clock and read back. (The reader under mutation is the
 * fuzzing suite's, tests/fuzzing/mp4.c.) */
#include "check.h"
#include "ocm/mp4.h"
#include "ocv/media.h"
#include "ocv/recorder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* An audio clip: the stepped recorder in its audio-only mode, the synthetic
 * microphone on the held clock. Two seconds recorded and stopped make one Opus
 * track, no video, about two seconds long, and no poster; a clip stops itself
 * at its cap; a denied microphone is said as such. */
static ocv_rec_result clip_record(uint32_t cap_ms, int64_t run_us, int stop, int *state) {
    ocv_rec_result res = {0};
    ocv_recorder_opts o = {0};
    o.audio_only = 1; o.cap_ms = cap_ms; o.max_bytes = 10u * 1024u * 1024u;
    int err = 0;
    ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
    CHECK(r != NULL && err == OCV_REC_OK);
    if (!r) return res;
    CHECK(ocv_recorder_start(r) == 0);
    ocv_recorder_step(r);
    for (int64_t t = 0; t < run_us; t += 20000) { ocv_media_clock_advance_us(20000); ocv_recorder_step(r); }
    if (stop) { ocv_recorder_stop(r); ocv_recorder_step(r); }
    ocv_rec_status st;
    ocv_recorder_status(r, &st);
    *state = st.state;
    CHECK(st.audio_only == 1 && st.has_audio == 1);
    if (st.state == OCV_REC_DONE) CHECK(ocv_recorder_take(r, &res) == 0);
    ocv_recorder_close(r);
    return res;
}

static void test_audio_clip_recorded(void) {
    setenv("OPENCHIME_DEV_AUDIO", "synthetic", 1);
    ocv_media_clock_hold();
    int state = -1;
    ocv_rec_result res = clip_record(0, 2000000, 1, &state);
    CHECK(state == OCV_REC_DONE && res.video && !res.poster && res.width == 0 && res.height == 0);
    ocm_mp4_info info;
    if (res.video) {
        CHECK(ocm_mp4_parse(res.video, res.video_len, &info) == 0);
        CHECK(!info.video.present && info.audio.present && info.opus_channels == 1);
        CHECK_IS(res.duration_ms, 1993);      /* a hundred 20 ms blocks, less Opus's pre-skip */
        ocm_mp4_info_free(&info);
    }
    ocv_rec_result_free(&res);
    /* Its cap: it stops itself, no longer than that. */
    res = clip_record(1000, 3000000, 0, &state);
    CHECK(state == OCV_REC_DONE && res.video);
    CHECK_IS(res.duration_ms, 993);
    ocv_rec_result_free(&res);
    /* A denied microphone. */
    setenv("OPENCHIME_DEV_AUDIO", "mic-denied", 1);
    ocv_recorder_opts o = {0};
    o.audio_only = 1; o.max_bytes = 1024u * 1024u;
    int err = 0;
    ocv_recorder *r = ocv_recorder_open_stepped(&o, &err);
    CHECK(r == NULL && err == OCV_REC_MIC_DENIED);
    unsetenv("OPENCHIME_DEV_AUDIO");
    ocv_media_clock_advance_us(0);
}

int run_mp4_tests(void) {
    printf("test_mp4: a video message's two tracks and an audio-only render, written and read back; an audio clip recorded\n");
    test_mp4_roundtrip();
    test_mp4_audio_only();
    test_audio_clip_recorded();
    return failures;
}
