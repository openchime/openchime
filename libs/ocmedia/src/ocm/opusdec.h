/* Opus decode over libopus, shared by the clients' player and call engine and the
 * daemon's export of a video message (ARCH-110, ARCH-135). The encoders stay the
 * clients' (libs/ocmedia/src/ocm/codec.h). */
#ifndef OCM_OPUSDEC_H
#define OCM_OPUSDEC_H

#include <stddef.h>
#include <stdint.h>

#define OCM_OPUS_RATE        48000

typedef struct ocm_opusdec ocm_opusdec;

ocm_opusdec *ocm_opusdec_open(int channels);
/* Decode one packet into mono PCM at OCM_OPUS_RATE (a stereo stream is
 * downmixed). Returns the number of samples written (at most `cap`) or -1. */
int  ocm_opusdec_decode(ocm_opusdec *d, const uint8_t *data, size_t len, int16_t *pcm, int cap);
void ocm_opusdec_close(ocm_opusdec *d);

/* A mono decoder at `rate`. */
ocm_opusdec *ocm_opusdec_open_rate(int rate);
/* One frame of `frame` samples: `data` decoded; or, with `fec`, the frame
 * BEFORE `data` rebuilt from the redundancy `data` carries; or, with `data`
 * NULL, a frame concealed from what came before (PLC). Returns samples or -1. */
int  ocm_opusdec_decode_frame(ocm_opusdec *d, const uint8_t *data, size_t len, int fec,
                             int16_t *pcm, int frame);

#endif
