/* The audio device layer's platform seam (audio_dev.h, docs/details/AUDIO.md §3.2).
 * audio_dev.c owns everything that is the same everywhere -- the rings, the
 * timestamps, the far-end reference, the microphone's one owner, the
 * synthetic test devices -- and a backend owns the devices: how they are
 * listed and opened, and the callbacks that move samples. Two backends:
 * miniaudio (audio_dev.backend.native.c: Windows, Linux, macOS, and the phones when they
 * come) and Web Audio (libs/ocav/src/ocv/audio_dev.backend.web.c). Each platform's
 * client links exactly one, named by ocv_audio_platform_backend().
 *
 * A backend's device callback hands samples to the two functions below and
 * does nothing else: no allocation, no lock, no I/O (they are real-time safe
 * and so must the callback be). */
#ifndef OCV_AUDIO_DEV_PRIV_H
#define OCV_AUDIO_DEV_PRIV_H

#include <stddef.h>
#include <stdint.h>

#include "ocv/audio_dev.h"

typedef struct {
    /* As ocv_audio_list. */
    int   (*list)(int capture, ocv_audio_device *out, int cap);
    /* Open and start the device `d` describes (ocv_audio_dev_rate/channels;
     * `capture`, `loopback` as the open functions), delivering through
     * ocv_audio_dev_capture_in / ocv_audio_dev_playback_out. 0, or a negative
     * OCV_AUDIO_*. The backend keeps what it needs in ocv_audio_dev_impl. */
    int   (*open)(ocv_audio_dev *d, int capture, int loopback, const char *id);
    void  (*close)(ocv_audio_dev *d);
} ocv_audio_backend;

const ocv_audio_backend *ocv_audio_platform_backend(void);

/* What the device is, for the backend. */
int    ocv_audio_dev_rate(const ocv_audio_dev *d);
int    ocv_audio_dev_channels(const ocv_audio_dev *d);
void **ocv_audio_dev_impl(ocv_audio_dev *d);

/* `frames` interleaved frames the device captured: into the ring, stamped. */
void   ocv_audio_dev_capture_in(ocv_audio_dev *d, const int16_t *pcm, size_t frames);
/* Fill `frames` interleaved frames for the device to play: from the ring,
 * with the gain applied and silence where it is empty. */
void   ocv_audio_dev_playback_out(ocv_audio_dev *d, int16_t *pcm, size_t frames);

/* The browser's audio, called from the page's script (audio_dev.backend.web.c's
 * fallback, and nowhere else defined): the frames the microphone took, and the
 * frames to play. */
void   ocv_web_audio_in(ocv_audio_dev *d, const int16_t *pcm, int frames);
void   ocv_web_audio_out(ocv_audio_dev *d, int16_t *pcm, int frames);

#endif
