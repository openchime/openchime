/*
 * OpenChime — the voice-input recognition worker (ARCH-112,
 * docs/details/VOICE-INPUT.md §6).
 *
 * One thread beside the net loop and beside read-aloud's render worker, so a long
 * render never delays someone mid-sentence. The net thread submits a whole
 * segment of speech to a bounded queue; the worker recognizes it and posts the
 * text, waking the net loop through an eventfd -- the shape of the render worker
 * (tts_worker.h). The engine is opened on the first segment and closed after
 * `idle_ms` with nothing queued. Results come back in the order segments went in.
 *
 * The audio is the worker's once submitted and is freed as soon as it has been
 * heard: it is never written anywhere.
 */
#ifndef OCD_STT_WORKER_H
#define OCD_STT_WORKER_H

#include <stddef.h>
#include <stdint.h>

#include "ocd/stt_render.h"

typedef struct ocd_stt_worker ocd_stt_worker;

typedef struct {
    uint64_t req_id;
    int      ok;          /* 1: `text` holds the words; 0: recognition failed */
    char    *text;        /* malloc'd; the caller frees it */
    char     reason[160]; /* !ok: why, for the log */
} ocd_stt_result;

/* Start over `engine` (borrowed, must outlive the worker). `queue_cap` bounds
 * segments waiting (at least 1). NULL on failure. */
ocd_stt_worker *ocd_stt_worker_start(const ocd_stt_engine *engine, size_t queue_cap, unsigned idle_ms);

/* The same worker without its thread: nothing is heard until
 * ocd_stt_worker_step does it on the caller's thread. Stopped with
 * ocd_stt_worker_stop. NULL on failure. */
ocd_stt_worker *ocd_stt_worker_new(const ocd_stt_engine *engine, size_t queue_cap, unsigned idle_ms);

/* For a worker made with ocd_stt_worker_new: hear every segment waiting, in
 * order, posting each result, and close the engine if it has been open with
 * nothing heard for `idle_ms` by `now` (monotonic ms, the time each segment
 * heard here is stamped with). How many things it did: segments heard, and
 * one for the engine closed. */
size_t ocd_stt_worker_step(ocd_stt_worker *w, uint64_t now);

/* Stop: the segment in progress finishes, queued ones are dropped without
 * results, the engine is closed. */
void ocd_stt_worker_stop(ocd_stt_worker *w);

/* Readable whenever a result is waiting. */
int ocd_stt_worker_eventfd(ocd_stt_worker *w);

/* Queue a segment. `pcm` holds its `samples` as the wire carried them, 16-bit
 * little-endian; the worker puts them in host order before hearing them, so the
 * net loop only copies bytes. Takes ownership of `pcm` (malloc'd) whether it
 * succeeds or not. Returns 0, or -1 if the queue is full. */
int ocd_stt_worker_submit(ocd_stt_worker *w, uint64_t req_id, int16_t *pcm, size_t samples);

/* The next finished segment into `out`: 1 if there was one, 0 if none. */
int ocd_stt_worker_next_result(ocd_stt_worker *w, ocd_stt_result *out);

/* Whether the engine is open right now (for tests and the log). */
int ocd_stt_worker_engine_open(ocd_stt_worker *w);

/* Where the first window of `samples` (16 kHz, host order) ends: all of them
 * when they fit in `max`, otherwise the middle of the quietest 20 ms within
 * `search` samples before `max`. Always more than 0 and at most `max`. */
size_t ocd_stt_window(const int16_t *pcm, size_t samples, size_t max, size_t search);

/* Hear a whole segment through `engine` (opened from `e`), in windows of at most
 * OCD_STT_WINDOW_SECS cut by ocd_stt_window, the words of each joined with one
 * space: the model's working memory is that of one window, whatever the
 * segment's length. A window that fails fails the segment, with its reason. As
 * the engine's own hear: 0 with `*text` malloc'd, or -1. */
int ocd_stt_hear_windowed(const ocd_stt_engine *e, void *engine, const int16_t *pcm, size_t samples,
                         char **text, char *err, size_t errcap);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The harness's fixed recognizer (OPENCHIME_DEV_HARNESS_SPEECH, TESTING.md
 * §2.2c): version "harness-1", en-US. Each utterance with any sound in it is
 * heard as the next of `phrases` ('|' between, in turn, then again from the
 * first; NULL or "" hears nothing), and silence as nothing. `phrases` is
 * copied. */
const ocd_stt_engine *ocd_stt_engine_harness(const char *phrases);
#endif

#endif
