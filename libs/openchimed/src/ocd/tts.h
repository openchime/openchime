/*
 * OpenChime — read-aloud synthesis built into the daemon (REQ-291–295, ARCH-111,
 * docs/details/READ-ALOUD.md §4).
 *
 * The voice engine (tts_render.h). The code is in the binary, the model run by
 * ttskit in plain C; the voice model's data (voice.bin, its voices included) and
 * ttskit's pronunciation data are files in a data directory (tts_data.h), mapped
 * when the engine opens.
 */
#ifndef OCD_TTS_H
#define OCD_TTS_H

#include "ocd/tts_data.h"   /* OCD_TTS_LANG, ocd_tts_data_files */
#include "ocd/tts_render.h" /* ocd_tts_engine */
#include <stddef.h>

/* The engine for `lang`, or NULL if this binary has none built in. One
 * language ships today, so this is a lookup over a table of one -- which is the
 * point: a second language is another row in it, and every caller already asks
 * by name. */
const ocd_tts_engine *ocd_tts_engine_for(const char *lang);

/* The model version renders are cached under: the voice model and the
 * pronunciation data (by the first bytes of each file's SHA-256), the speaking
 * rate and the noise seed (tts/voice.h). Change any of them and change this, so
 * old renders are made again rather than mixed in. */

#define OCD_TTS_MODEL_VERSION OCD_TTS_LANG "/voice-088b5443/ttskit-b1338cd8.51cf60b3/rate-1.2/style-chars/tail-quiet/seed-1"


/* Find read-aloud's data directory and check it is the data this build expects
 * (tts_data.h). On success the engine opens from it and 1 is returned; otherwise
 * 0 with a reason, and read-aloud should be treated as absent. */
int ocd_tts_data_ready(char *err, size_t errcap);

/* `openchimed --tts-manifest DIR` (main.c, tts_data.h): hash the data files in
 * DIR and write the manifest this build will accept -- the daemon writes it, so the version it
 * names is exactly the version compiled in. Returns a process exit status. */

/* `openchimed --tts-say VOICE TEXT OUT`: render TEXT with the model in this binary
 * through the same path the daemon's renders take, writing the audio-only MP4 (or,
 * for a name ending in .wav, the raw 24 kHz PCM) and reporting timing on stderr —
 * for checking a build by ear. Returns a process exit status. */
int ocd_tts_say(const char *voice, const char *text, const char *path);

#endif
