/* One read-aloud render (tts_render.h). */
#define _POSIX_C_SOURCE 200809L
#include "ocd/tts_render.h"

#include "ocm/mp4.h"
#include "oct/speakable.h"

#include <opus/opus.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void seterr(char *err, size_t cap, const char *fmt, ...) {
    if (!err || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

#define MAX_SEGMENTS 256

ocd_tts_status ocd_tts_render(const ocd_tts_engine *e, void *engine, const char *text, int voice,
                            uint8_t **mp4, size_t *len, uint32_t *duration_ms,
                            char *err, size_t errcap) {
    *mp4 = NULL;
    *len = 0;
    *duration_ms = 0;
    if (!e || !engine || !text || voice < 0 || voice >= e->voices) { seterr(err, errcap, "bad render request"); return OCD_TTS_FAILED; }
    unsigned rate = e->rate;
    if (rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != 48000) {
        seterr(err, errcap, "engine rate %u is not an Opus rate", rate);
        return OCD_TTS_FAILED;
    }
    /* A 20 ms packet is `frame` input samples and always 960 at the file's 48 kHz. */
    int frame = (int)(rate / 50);

    int oerr;
    OpusEncoder *enc = opus_encoder_create((opus_int32)rate, 1, OPUS_APPLICATION_AUDIO, &oerr);
    if (oerr != OPUS_OK || !enc) { seterr(err, errcap, "opus encoder: %s", opus_strerror(oerr)); return OCD_TTS_FAILED; }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(OCD_TTS_BITRATE));
    opus_encoder_ctl(enc, OPUS_SET_VBR(1));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(10));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    /* The file's pre-skip is fixed; the encoder's look-ahead, scaled to 48 kHz,
     * must be what it covers or the start would be clipped or delayed. */
    opus_int32 lookahead = 0;
    opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&lookahead));
    if ((uint32_t)lookahead * (48000u / rate) != OCM_MP4_OPUS_PRESKIP) {
        seterr(err, errcap, "opus look-ahead %d does not match the file's pre-skip", (int)lookahead);
        opus_encoder_destroy(enc);
        return OCD_TTS_FAILED;
    }
    ocm_mp4_writer *w = ocm_mp4_writer_open_audio(rate);
    if (!w) { opus_encoder_destroy(enc); seterr(err, errcap, "out of memory"); return OCD_TTS_FAILED; }

    size_t tlen = strlen(text), starts[MAX_SEGMENTS], lens[MAX_SEGMENTS];
    int segs = oct_speakable_segments(text, tlen, OCD_TTS_SEGMENT_CHARS, starts, lens, MAX_SEGMENTS);
    float *pending = malloc((size_t)frame * sizeof *pending);   /* samples short of a whole packet */
    opus_int16 *pcm16 = malloc((size_t)frame * sizeof *pcm16);
    unsigned char packet[1500];
    size_t npend = 0;
    int said = 0;
    ocd_tts_status st = OCD_TTS_OK;
    if (!pending || !pcm16) { seterr(err, errcap, "out of memory"); st = OCD_TTS_FAILED; }

    for (int s = 0; s < segs && st == OCD_TTS_OK; s++) {
        char *seg = malloc(lens[s] + 1);
        if (!seg) { seterr(err, errcap, "out of memory"); st = OCD_TTS_FAILED; break; }
        memcpy(seg, text + starts[s], lens[s]);
        seg[lens[s]] = '\0';
        float *pcm = NULL;
        size_t n = 0;
        int r = e->say(engine, seg, voice, &pcm, &n, err, errcap);
        free(seg);
        if (r < 0) { st = OCD_TTS_FAILED; free(pcm); break; }
        if (r > 0 || n == 0) { free(pcm); continue; }
        said = 1;
        /* Feed the segment's samples into whole packets, carrying the remainder. */
        for (size_t i = 0; i < n && st == OCD_TTS_OK;) {
            size_t take = (size_t)frame - npend;
            if (take > n - i) take = n - i;
            memcpy(pending + npend, pcm + i, take * sizeof *pcm);
            npend += take;
            i += take;
            if (npend == (size_t)frame) {
                for (int k = 0; k < frame; k++) {
                    float v = pending[k] * 32767.0f;
                    pcm16[k] = (opus_int16)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
                }
                opus_int32 bytes = opus_encode(enc, pcm16, frame, packet, sizeof packet);
                if (bytes < 0 || ocm_mp4_write_audio(w, packet, (size_t)bytes, 960) != 0) {
                    seterr(err, errcap, "encoding failed");
                    st = OCD_TTS_FAILED;
                }
                npend = 0;
            }
        }
        free(pcm);
    }
    /* The last partial packet, padded with silence, then enough silence to push
     * the look-ahead's worth of real audio out of the encoder. */
    if (st == OCD_TTS_OK && said) {
        int flush_packets = (npend ? 1 : 0) + 1;
        for (int f = 0; f < flush_packets && st == OCD_TTS_OK; f++) {
            for (int k = 0; k < frame; k++) {
                float v = (size_t)k < npend ? pending[k] * 32767.0f : 0.0f;
                pcm16[k] = (opus_int16)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
            }
            npend = 0;
            opus_int32 bytes = opus_encode(enc, pcm16, frame, packet, sizeof packet);
            if (bytes < 0 || ocm_mp4_write_audio(w, packet, (size_t)bytes, 960) != 0) {
                seterr(err, errcap, "encoding failed");
                st = OCD_TTS_FAILED;
            }
        }
    }
    free(pending);
    free(pcm16);
    opus_encoder_destroy(enc);

    if (st == OCD_TTS_OK && !said) st = OCD_TTS_NOTHING;
    if (st != OCD_TTS_OK) { ocm_mp4_writer_abort(w); return st; }
    if (ocm_mp4_writer_finish(w, mp4, len, duration_ms) != 0) { seterr(err, errcap, "writing the file failed"); return OCD_TTS_FAILED; }
    return OCD_TTS_OK;
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness's fixed engine (tts_render.h). */
#include <ctype.h>
#include <math.h>

static const char *harness_voice_id(int v) { return v == 0 ? "harness-f" : v == 1 ? "harness-m" : NULL; }
static const char *harness_voice_label(int v) { return v == 0 ? "Harness F" : v == 1 ? "Harness M" : NULL; }

static int g_harness_engine_token;

static void *harness_open(void *ctx, char *err, size_t errcap) {
    (void)ctx; (void)err; (void)errcap;
    return &g_harness_engine_token;
}

static void harness_close(void *engine) { (void)engine; }

static int harness_say(void *engine, const char *segment, int voice, float **pcm, size_t *samples,
                       char *err, size_t errcap) {
    (void)engine;
    size_t letters = 0;
    for (const unsigned char *p = (const unsigned char *)(segment ? segment : ""); *p; p++)
        if (isalnum(*p)) letters++;
    if (!letters) return 1;
    size_t n = letters * 24000u * 60u / 1000u;
    float *out = malloc(n * sizeof *out);
    if (!out) { seterr(err, errcap, "out of memory"); return -1; }
    double hz = voice == 1 ? 330.0 : 440.0;
    for (size_t i = 0; i < n; i++) out[i] = (float)(0.2 * sin(2.0 * 3.14159265358979323846 * hz * (double)i / 24000.0));
    *pcm = out;
    *samples = n;
    return 0;
}

static const ocd_tts_engine g_harness_engine = {
    OCD_TTS_HARNESS_VERSION, "en-US", 24000, 2, NULL,
    harness_voice_id, harness_voice_label, "This is how this voice sounds.",
    harness_open, harness_close, harness_say,
};

const ocd_tts_engine *ocd_tts_engine_harness(void) { return &g_harness_engine; }
#endif
