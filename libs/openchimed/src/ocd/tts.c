/* Read-aloud synthesis built into the daemon (tts.h). */
#define _POSIX_C_SOURCE 200809L
#include "ocs/clock.h"
#include "ocs/filemap.h"
#include "ocd/tts.h"

#include "oct/speakable.h"
#include "ocd/tts_data.h"
#include "ocd/config.h"
#include "tts/voice.h"
#include "ocd/tts_render.h"
#include "tts/ttskit.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- the engine ------------------------------------------------------------------ */

typedef struct {
    tts       *pron;
    tts_voice *model;
    ocs_filemap voice, lexicon, guesses;   /* consumed in place: they outlive both */
} voice_engine;

/* The data directory ocd_tts_data_ready chose and checked; the engine opens from
 * it. Set once at startup, before the render worker exists. */
static char g_data_dir[512];

int ocd_tts_data_ready(char *err, size_t errcap) {
    char exe[512] = "";
    ocd_tts_exe_dir(exe, sizeof exe);
    char dir[512];
    if (!ocd_tts_data_dir(OCD_TTS_DATA_SYSTEM_DIR, exe,
                         dir, sizeof dir, err, errcap))
        return 0;
    if (ocd_tts_data_verify(dir, OCD_TTS_MODEL_VERSION, ocd_tts_data_files, err, errcap) != 0) return 0;
    snprintf(g_data_dir, sizeof g_data_dir, "%s", dir);
    return 1;
}

static int map_data(const char *name, ocs_filemap *m, char *err, size_t errcap) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", g_data_dir, name);
    if (ocs_filemap_open(path, m) != 0) { snprintf(err, errcap, "cannot map %s", path); return -1; }
    return 0;
}

static void engine_close(void *engine) {
    voice_engine *k = engine;
    if (!k) return;
    tts_voice_close(k->model);
    tts_free(k->pron);
    ocs_filemap_close(&k->voice);
    ocs_filemap_close(&k->lexicon);
    ocs_filemap_close(&k->guesses);
    free(k);
}

static void *engine_open(void *ctx, char *err, size_t errcap) {
    (void)ctx;
    if (!g_data_dir[0]) { snprintf(err, errcap, "no voice data"); return NULL; }
    voice_engine *k = calloc(1, sizeof *k);
    if (!k) { snprintf(err, errcap, "out of memory"); return NULL; }
    /* Mapped, not read: pages come in as inference touches them and the kernel
     * can drop them again, exactly as it did when these bytes were inside the
     * binary. Moving them out changed where they live, not what they cost. */
    if (map_data(ocd_tts_data_files[0], &k->voice, err, errcap) || map_data(ocd_tts_data_files[1], &k->lexicon, err, errcap) ||
        map_data(ocd_tts_data_files[2], &k->guesses, err, errcap)) {
        engine_close(k);
        return NULL;
    }
    char why[256] = "";
    k->pron = tts_load_mem(k->lexicon.p, k->lexicon.n, k->guesses.p, k->guesses.n, OCD_TTS_LANG, why, sizeof why);
    if (!k->pron) { snprintf(err, errcap, "pronunciation data: %s", why); engine_close(k); return NULL; }
    k->model = tts_voice_open(k->voice.p, k->voice.n, why, sizeof why);
    if (!k->model) { snprintf(err, errcap, "voice model: %s", why); engine_close(k); return NULL; }
    return k;
}

static int engine_say(void *engine, const char *segment, int voice, float **pcm, size_t *samples,
                      char *err, size_t errcap) {
    voice_engine *k = engine;
    *pcm = NULL;
    *samples = 0;
    char ipa[4 * OCD_TTS_SEGMENT_CHARS + 1024];
    if (!tts_text(k->pron, segment, ipa, sizeof ipa)) return 1;
    /* Characters, not bytes: the style row is indexed the way Python's len()
     * counts, so a segment of accented text must not read as a longer one. */
    size_t chars = 0;
    for (const unsigned char *p = (const unsigned char *)segment; *p; p++)
        if ((*p & 0xC0) != 0x80) chars++;
    return tts_voice_say(k->model, ipa, chars, voice, pcm, samples, err, errcap) == 0 ? 0 : -1;
}

/* The names a person sees, from the model's own voice aliases. */
static const char *VOICE_LABELS[TTS_VOICE_COUNT] = {
    "Jasper", "Bella", "Bruno", "Luna", "Hugo", "Rosie", "Leo", "Kiki",
};

static const char *engine_voice_id(int voice) { return tts_voice_name(voice); }
static const char *engine_voice_label(int voice) {
    return voice >= 0 && voice < TTS_VOICE_COUNT ? VOICE_LABELS[voice] : NULL;
}

static const ocd_tts_engine VOICE_ENGINE = {
    .version = OCD_TTS_MODEL_VERSION,
    .lang = OCD_TTS_LANG,
    .rate = TTS_VOICE_RATE,
    .voices = TTS_VOICE_COUNT,
    .ctx = NULL,
    .voice_id = engine_voice_id,
    .voice_label = engine_voice_label,
    .preview = "This is how your messages are read aloud.",
    .open = engine_open,
    .close = engine_close,
    .say = engine_say,
};

const ocd_tts_engine *ocd_tts_engine_for(const char *lang) {
    /* Asked by name even with one row, so that adding the second is adding a row
     * rather than finding every caller that assumed there was only ever one. */
    if (lang && *lang && strcmp(lang, VOICE_ENGINE.lang) == 0) return &VOICE_ENGINE;
    return NULL;
}

/* ---- --tts-say ------------------------------------------------------------------- */

static double now_s(void) { return (double)ocs_clock_real_ns() / 1e9; }   /* how long work took */

static void wr16(FILE *f, uint16_t v) { fputc(v & 0xFF, f); fputc(v >> 8, f); }
static void wr32(FILE *f, uint32_t v) { wr16(f, (uint16_t)v); wr16(f, (uint16_t)(v >> 16)); }

/* The raw voice, unencoded: every segment's samples one after another. */
static int say_wav(void *engine, const char *text, int voice, const char *path, double *secs) {
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "openchimed: cannot write %s\n", path); return 1; }
    fwrite("RIFF\0\0\0\0WAVEfmt ", 1, 16, f);
    wr32(f, 16); wr16(f, 1); wr16(f, 1); wr32(f, TTS_VOICE_RATE); wr32(f, TTS_VOICE_RATE * 2); wr16(f, 2); wr16(f, 16);
    fwrite("data\0\0\0\0", 1, 8, f);
    size_t starts[256], lens[256], total = 0;
    int segs = oct_speakable_segments(text, strlen(text), OCD_TTS_SEGMENT_CHARS, starts, lens, 256);
    char err[512] = "";
    for (int s = 0; s < segs; s++) {
        char seg[OCD_TTS_SEGMENT_CHARS * 4 + 1];
        snprintf(seg, sizeof seg, "%.*s", (int)lens[s], text + starts[s]);
        float *pcm;
        size_t n;
        int r = engine_say(engine, seg, voice, &pcm, &n, err, sizeof err);
        if (r < 0) { fprintf(stderr, "openchimed: %s\n", err); fclose(f); return 1; }
        for (size_t i = 0; i < n; i++) wr16(f, (uint16_t)(int16_t)(pcm[i] * 32767.0f));
        total += n;
        free(pcm);
    }
    fseek(f, 4, SEEK_SET); wr32(f, (uint32_t)(36 + total * 2));
    fseek(f, 40, SEEK_SET); wr32(f, (uint32_t)(total * 2));
    *secs = (double)total / TTS_VOICE_RATE;
    return fclose(f) == 0 && total ? 0 : 1;
}

int ocd_tts_say(const char *voice_name, const char *text, const char *path) {
    int voice = tts_voice_index(voice_name);
    if (voice < 0) {
        fprintf(stderr, "openchimed: no voice '%s'; voices:", voice_name);
        for (int i = 0; i < TTS_VOICE_COUNT; i++) fprintf(stderr, " %s", tts_voice_name(i));
        fprintf(stderr, "\n");
        return 2;
    }
    char err[512] = "";
    if (!ocd_tts_data_ready(err, sizeof err)) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    double t0 = now_s();
    void *engine = engine_open(NULL, err, sizeof err);
    if (!engine) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    double t1 = now_s(), secs = 0;
    size_t plen = strlen(path);
    int rc;
    if (plen > 4 && strcmp(path + plen - 4, ".wav") == 0) {
        rc = say_wav(engine, text, voice, path, &secs);
    } else {
        uint8_t *mp4;
        size_t len;
        uint32_t ms;
        ocd_tts_status st = ocd_tts_render(&VOICE_ENGINE, engine, text, voice, &mp4, &len, &ms, err, sizeof err);
        rc = 1;
        if (st == OCD_TTS_NOTHING) fprintf(stderr, "openchimed: nothing to say\n");
        else if (st != OCD_TTS_OK) fprintf(stderr, "openchimed: %s\n", err);
        else {
            FILE *f = fopen(path, "wb");
            if (f) {
                int wrote = fwrite(mp4, 1, len, f) == len;
                if (fclose(f) == 0 && wrote) rc = 0;
            }
            if (rc != 0) fprintf(stderr, "openchimed: cannot write %s\n", path);
            secs = ms / 1000.0;
            free(mp4);
            if (rc == 0) fprintf(stderr, "openchimed: %zu bytes (%.1f kbit/s)\n", len, len * 8.0 / 1000.0 / (secs > 0 ? secs : 1));
        }
    }
    double t2 = now_s();
    if (rc == 0)
        fprintf(stderr, "openchimed: model loaded in %.2f s; %.1f s of audio in %.2f s (%.2fx real time) -> %s\n",
                t1 - t0, secs, t2 - t1, (t2 - t1) / (secs > 0 ? secs : 1), path);
    engine_close(engine);
    return rc;
}
