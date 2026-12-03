/* A dictation session (REQ-296-300, ARCH-112, docs/details/VOICE-INPUT.md): the
 * microphone open for one conversation, in one mode, until stopped.
 *
 * A capture thread reads 20 ms frames at 16 kHz, cancels the client's own
 * playback out of them (the speexdsp processor against the device layer's
 * far-end reference), finds where each utterance ends and sends it to the
 * daemon through the caller's send (in the client, oca_client_stt_send). In free talk the daemon posts each one; in push
 * to talk the words come back for the composer. Nothing is written to disk. */
#ifndef OCVO_DICTATE_H
#define OCVO_DICTATE_H

#include <stddef.h>
#include <stdint.h>

/* Sends one utterance (`samples` of 16 kHz mono PCM) to be heard; the audio
 * is copied. Called on the capture thread. */
typedef void (*ocvo_dictate_send)(void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                                  const int16_t *pcm, size_t samples);

enum {
    OCVO_DICTATE_OK       =  0,
    OCVO_DICTATE_DENIED   = -1,   /* the operating system blocks the microphone */
    OCVO_DICTATE_NODEVICE = -2,
    OCVO_DICTATE_BUSY     = -3,   /* a recording (or a call) holds the microphone */
    OCVO_DICTATE_FAILED   = -4,
};

typedef struct ocvo_dictate ocvo_dictate;

/* Open the microphone (`mic_id` NULL for the default) and start. `mode` is
 * OCW_STT_MODE_PTT or OCW_STT_MODE_FREE; `max_ms` the daemon's segment cap
 * (STT_INFO). NULL on failure with *err set. */
ocvo_dictate *ocvo_dictate_start(ocvo_dictate_send send, void *ctx, uint8_t mode, uint64_t channel_id,
                             uint64_t thread_root,
                             const char *mic_id, uint32_t max_ms, int *err);

/* As ocvo_dictate_start, with no capture thread: the microphone is opened and
 * nothing is taken from it (a test's session, which checks the start and the
 * stop). */
ocvo_dictate *ocvo_dictate_start_stepped(ocvo_dictate_send send, void *ctx, uint8_t mode, uint64_t channel_id,
                                     uint64_t thread_root,
                                     const char *mic_id, uint32_t max_ms, int *err);

/* Stop and close the microphone. `send_rest` 1 sends what was being said (push
 * to talk let go); 0 drops it (cancelled). Frees the session. */
void ocvo_dictate_stop(ocvo_dictate *d, int send_rest);

uint8_t  ocvo_dictate_mode(const ocvo_dictate *d);
uint64_t ocvo_dictate_channel(const ocvo_dictate *d);
uint64_t ocvo_dictate_thread_root(const ocvo_dictate *d);
/* Whether the detector hears speech right now. */
int      ocvo_dictate_speaking(const ocvo_dictate *d);

#endif
