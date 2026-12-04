/* The recording's real codecs (callrec_render.h): libopus and libvpx, through
 * the wrappers the clients use (ocm_opusdec, ocm_vp9dec, codec.h). In a daemon
 * built with CALLREC=1, and in the test binary's media suite. */
#include "ocd/callrec_render.h"
#include "ocm/codec.h"

#include <stdlib.h>
#include <string.h>

static void *adec_open(void) { return ocm_opusdec_open_rate(OCD_CALLREC_RATE); }
static int adec(void *d, const uint8_t *pkt, size_t len, int16_t *pcm) {
    int n = ocm_opusdec_decode_frame(d, pkt, pkt ? len : 0, 0, pcm, OCD_CALLREC_FRAME);
    if (n != OCD_CALLREC_FRAME) { memset(pcm, 0, OCD_CALLREC_FRAME * sizeof *pcm); return n < 0 && pkt ? -1 : 0; }
    return 0;
}
static void adec_close(void *d) { ocm_opusdec_close(d); }

static void *vdec_open(void) { return ocm_vp9dec_open_threads(1); }
static int vdec(void *d, const uint8_t *data, size_t len, ocm_frame *out) {
    return ocm_vp9dec_decode(d, data, len, 0, out);
}
static void vdec_close(void *d) { ocm_vp9dec_close(d); }

static void *venc_open(void) {
    ocm_vp9enc *e = ocm_vp9enc_open(OCD_CALLREC_WIDTH, OCD_CALLREC_HEIGHT, OCD_CALLREC_FPS);
    if (e && ocm_vp9enc_set_bitrate(e, OCD_CALLREC_KBPS) != 0) { ocm_vp9enc_close(e); e = NULL; }
    return e;
}
typedef struct { void (*emit)(void *, const uint8_t *, size_t, int); void *ctx; } venc_ctx;
static void venc_emit(void *ctx, const ocm_packet *p) {
    venc_ctx *v = ctx;
    v->emit(v->ctx, p->data, p->len, p->keyframe);
}
static int venc(void *e, const ocm_frame *f, int force_key,
                void (*emit)(void *ctx, const uint8_t *data, size_t len, int keyframe), void *ctx) {
    venc_ctx v = { emit, ctx };
    return ocm_vp9enc_encode(e, f, force_key, venc_emit, &v);
}
static void venc_close(void *e) { ocm_vp9enc_close(e); }

static void *aenc_open(void) { return ocm_opusenc_open(); }
static int aenc(void *e, const int16_t *pcm, uint8_t *out, size_t cap) { return ocm_opusenc_encode(e, pcm, out, cap); }
static void aenc_close(void *e) { ocm_opusenc_close(e); }

static const ocd_callrec_codecs REAL = {
    "libvpx-vp9-1280x720@15-450k+libopus-48k-mono-1",
    adec_open, adec, adec_close,
    vdec_open, vdec, vdec_close,
    venc_open, venc, venc_close,
    aenc_open, aenc, aenc_close,
};

const ocd_callrec_codecs *ocd_callrec_codecs_real(void) { return &REAL; }

const ocd_callrec_codecs *ocd_callrec_codecs_builtin(void) { return &REAL; }
