/* A call's transcript from this device (REQ-306, docs/details/CALLS.md §8.5):
 * the call's microphone, as the call engine takes it -- 20 ms frames of 16 kHz
 * mono, its own sound already cancelled out -- cut into utterances by the voice
 * input segmenter (free talk's shape), each sent to be heard as a line of the
 * call's transcript. A frame the call does not send (muted) is quiet here, so
 * nothing said while muted is ever sent. Nothing is written to disk.
 *
 * Frames come on the engine's capture thread, and the session is made and
 * freed on another: every call is under the session's own lock. */
#ifndef OCVO_CALLTR_H
#define OCVO_CALLTR_H
#include <stddef.h>
#include <stdint.h>
#include "ocvo/dictate.h"

typedef struct ocvo_calltr ocvo_calltr;

/* A session for call `call_id`: each utterance goes to `send` as mode
 * OCW_STT_MODE_CALL with the call's id for its channel. `max_ms` is the
 * daemon's segment cap (STT_INFO). NULL on failure. */
ocvo_calltr *ocvo_calltr_new(ocvo_dictate_send send, void *ctx, uint64_t call_id, uint32_t max_ms);
/* One frame of OCVO_SEG_FRAME samples, or NULL for one the call did not send. */
void ocvo_calltr_frame(ocvo_calltr *t, const int16_t *frame);
/* Utterances sent so far. */
unsigned ocvo_calltr_sent(ocvo_calltr *t);
/* Stop: what was being said is dropped. Frees the session. */
void ocvo_calltr_free(ocvo_calltr *t);

#endif
