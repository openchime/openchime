/* VP9 decode over libvpx, shared by the clients' player and call engine and the
 * daemon's export of a video message (ARCH-110, ARCH-135). The encoders stay the
 * clients' (libs/ocmedia/src/ocm/codec.h). */
#ifndef OCM_VP9DEC_H
#define OCM_VP9DEC_H

#include "ocm/frame.h"

#include <stddef.h>
#include <stdint.h>

typedef struct ocm_vp9dec ocm_vp9dec;

/* A decoder using up to `threads` threads (at least 1). */
ocm_vp9dec *ocm_vp9dec_open_threads(int threads);
/* The same, with one thread fewer than the machine has cores, at most four. */
ocm_vp9dec *ocm_vp9dec_open(void);
/* Decode one sample. On success `out` points at the decoder's own frame
 * (valid until the next call) and 0 is returned; 1 means no frame this time;
 * -1 an error. `out->pts_us` is set to `pts_us`. */
int  ocm_vp9dec_decode(ocm_vp9dec *d, const uint8_t *data, size_t len, int64_t pts_us, ocm_frame *out);
void ocm_vp9dec_close(ocm_vp9dec *d);

#endif
