/* Voice-input recognition built into the daemon (stt.h). */
#define _POSIX_C_SOURCE 200809L
#include "ocs/clock.h"
#include "ocs/filemap.h"
#include "ocd/stt.h"

#include "stt/sttkit.h"
#include "ocd/stt_render.h"
#include "ocd/stt_worker.h"
#include "ocd/tts_data.h"
#include "ocd/config.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The directory ocd_stt_data_ready chose and checked. Set once at startup. */
static char g_data_dir[512];

int ocd_stt_data_ready(char *err, size_t errcap) {
    char exe[512] = "";
    ocd_tts_exe_dir(exe, sizeof exe);
    char dir[512];
    if (!ocd_data_dir_find(OCD_STT_DATA_SYSTEM_DIR,
                          exe, "stt", dir, sizeof dir, err, errcap))
        return 0;
    if (ocd_tts_data_verify(dir, OCD_STT_MODEL_VERSION, ocd_stt_data_files, err, errcap) != 0) return 0;
    snprintf(g_data_dir, sizeof g_data_dir, "%s", dir);
    return 1;
}

/* ---- the engine ------------------------------------------------------------------ */

typedef struct {
    stt_recognizer *model;
    ocs_filemap  file;            /* recognizer.bin, used in place: it outlives the model */
} rec_engine;

static void engine_close(void *engine) {
    rec_engine *e = engine;
    if (!e) return;
    stt_recognizer_close(e->model);
    ocs_filemap_close(&e->file);
    free(e);
}

static void *engine_open(void *ctx, char *err, size_t errcap) {
    (void)ctx;
    if (!g_data_dir[0]) { snprintf(err, errcap, "no recognizer data"); return NULL; }
    rec_engine *e = calloc(1, sizeof *e);
    if (!e) { snprintf(err, errcap, "out of memory"); return NULL; }
    char path[1024];
    snprintf(path, sizeof path, "%s/recognizer.bin", g_data_dir);
    if (ocs_filemap_open(path, &e->file) != 0) {
        snprintf(err, errcap, "cannot map %s", path);
        engine_close(e);
        return NULL;
    }
    char why[256] = "";
    e->model = stt_recognizer_open_mem(e->file.p, e->file.n, why, sizeof why);
    if (!e->model) { snprintf(err, errcap, "recognizer: %s", why); engine_close(e); return NULL; }
    return e;
}

static int engine_hear(void *engine, const int16_t *pcm, size_t samples, char **text, char *err, size_t errcap) {
    rec_engine *e = engine;
    float *f = malloc((samples ? samples : 1) * sizeof(float));
    if (!f) { snprintf(err, errcap, "out of memory"); return -1; }
    for (size_t i = 0; i < samples; i++) f[i] = (float)pcm[i] / 32768.0f;
    int rc = stt_recognizer_hear(e->model, f, samples, text, err, errcap);
    free(f);
    return rc;
}

static const ocd_stt_engine RECOGNIZER_ENGINE = {
    .version = OCD_STT_MODEL_VERSION,
    .lang = OCD_STT_LANG,
    .ctx = NULL,
    .open = engine_open,
    .close = engine_close,
    .hear = engine_hear,
};

const ocd_stt_engine *ocd_stt_engine_for(const char *lang) {
    if (lang && *lang && strcmp(lang, RECOGNIZER_ENGINE.lang) == 0) return &RECOGNIZER_ENGINE;
    return NULL;
}

/* ---- --stt-hear ------------------------------------------------------------------ */

#define PI_VALUE 3.14159265358979323846

static double now_s(void) { return (double)ocs_clock_real_ns() / 1e9; }   /* how long work took */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* A 16-bit mono PCM WAV, any rate, to 16 kHz by windowed-sinc interpolation, so
 * a 24 kHz read-aloud rendering can be heard back without aliasing. */
static int16_t *read_wav_16k(const char *path, size_t *out_n, char *err, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, cap, "cannot read %s", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    uint8_t *b = len > 44 ? malloc((size_t)len) : NULL;
    size_t got = b ? fread(b, 1, (size_t)len, f) : 0;
    fclose(f);
    if (!b || got != (size_t)len || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4)) {
        free(b);
        snprintf(err, cap, "%s is not a WAV file", path);
        return NULL;
    }
    uint32_t rate = 0;
    const uint8_t *data = NULL;
    size_t data_len = 0;
    for (size_t off = 12; off + 8 <= (size_t)len;) {
        uint32_t clen = rd32(b + off + 4);
        if (!memcmp(b + off, "fmt ", 4) && clen >= 16) {
            if (rd16(b + off + 8) != 1 || rd16(b + off + 10) != 1 || rd16(b + off + 22) != 16) {
                free(b);
                snprintf(err, cap, "%s: need 16-bit mono PCM", path);
                return NULL;
            }
            rate = rd32(b + off + 12);
        } else if (!memcmp(b + off, "data", 4)) {
            data = b + off + 8;
            data_len = clen <= (size_t)len - off - 8 ? clen : (size_t)len - off - 8;
            break;
        }
        off += 8 + clen + (clen & 1);
    }
    if (!rate || !data) { free(b); snprintf(err, cap, "%s: no format or data", path); return NULL; }
    size_t in_n = data_len / 2;
    size_t n = (size_t)((double)in_n * STT_RATE / rate);
    int16_t *out = malloc((n ? n : 1) * sizeof *out);
    if (!out) { free(b); snprintf(err, cap, "out of memory"); return NULL; }
    double ratio = (double)rate / STT_RATE, cutoff = ratio > 1 ? 1.0 / ratio : 1.0;
    const int taps = 16;
    for (size_t i = 0; i < n; i++) {
        double x = (double)i * ratio, acc = 0, wsum = 0;
        long c = (long)floor(x);
        for (long k = c - taps + 1; k <= c + taps; k++) {
            if (k < 0 || (size_t)k >= in_n) continue;
            double t = x - (double)k, s = t == 0 ? 1.0 : sin(PI_VALUE * t * cutoff) / (PI_VALUE * t * cutoff);
            double win = 0.5 + 0.5 * cos(PI_VALUE * t / (taps + 1));
            double wgt = s * win * cutoff;
            acc += wgt * (int16_t)rd16(data + 2 * (size_t)k);
            wsum += wgt;
        }
        double v = wsum != 0 ? acc / wsum : 0;
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    free(b);
    *out_n = n;
    return out;
}

int ocd_stt_hear(const char *path) {
    char err[512] = "";
    if (!ocd_stt_data_ready(err, sizeof err)) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    size_t n = 0;
    int16_t *pcm = read_wav_16k(path, &n, err, sizeof err);
    if (!pcm) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    double t0 = now_s();
    void *engine = engine_open(NULL, err, sizeof err);
    if (!engine) { free(pcm); fprintf(stderr, "openchimed: %s\n", err); return 1; }
    double t1 = now_s();
    char *text = NULL;
    err[0] = '\0';
    int rc = ocd_stt_hear_windowed(&RECOGNIZER_ENGINE, engine, pcm, n, &text, err, sizeof err);   /* as the daemon hears */
    double t2 = now_s();
    engine_close(engine);
    free(pcm);
    if (rc != 0) { fprintf(stderr, "openchimed: %s\n", err); return 1; }
    double secs = (double)n / STT_RATE;
    printf("%s\n", text);
    fprintf(stderr, "openchimed: model loaded in %.2f s; %.1f s of audio heard in %.2f s (%.2fx real time)\n",
            t1 - t0, secs, t2 - t1, secs > 0 ? (t2 - t1) / secs : 0.0);
    free(text);
    return 0;
}
