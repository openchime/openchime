/* Opus encode over libopus (ocm/codec.h); the decoder is shared (libs/ocmedia/src/ocm/opusdec.c). */
#include "ocm/codec.h"

#include <stdlib.h>

#include <opus/opus.h>

struct ocm_opusenc { OpusEncoder *enc; int frame; };

ocm_opusenc *ocm_opusenc_open(void) {
    ocm_opusenc *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    int err;
    e->enc = opus_encoder_create(OCM_OPUS_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !e->enc) { free(e); return NULL; }
    opus_encoder_ctl(e->enc, OPUS_SET_BITRATE(48000));
    opus_encoder_ctl(e->enc, OPUS_SET_VBR(1));
    opus_encoder_ctl(e->enc, OPUS_SET_COMPLEXITY(8));
    opus_encoder_ctl(e->enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    e->frame = OCM_OPUS_FRAME;
    return e;
}

ocm_opusenc *ocm_opusenc_open_voice(int kbps) {
    ocm_opusenc *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    int err;
    e->enc = opus_encoder_create(OCM_VOICE_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !e->enc) { free(e); return NULL; }
    opus_encoder_ctl(e->enc, OPUS_SET_BITRATE(kbps * 1000));
    opus_encoder_ctl(e->enc, OPUS_SET_VBR(1));
    opus_encoder_ctl(e->enc, OPUS_SET_COMPLEXITY(8));
    opus_encoder_ctl(e->enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(e->enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(e->enc, OPUS_SET_PACKET_LOSS_PERC(5));   /* until the network says otherwise */
    opus_encoder_ctl(e->enc, OPUS_SET_DTX(1));
    e->frame = OCM_VOICE_FRAME;
    return e;
}

void ocm_opusenc_set_loss(ocm_opusenc *e, int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    opus_encoder_ctl(e->enc, OPUS_SET_PACKET_LOSS_PERC(percent));
}

int ocm_opusenc_encode_voice(ocm_opusenc *e, const int16_t *pcm, uint8_t *out, size_t cap) {
    if (cap > 0x7FFFFFFF) cap = 0x7FFFFFFF;
    int n = opus_encode(e->enc, pcm, e->frame, out, (opus_int32)cap);
    return n < 0 ? -1 : n;
}

int ocm_opusenc_lookahead(ocm_opusenc *e) {
    opus_int32 la = 0;
    opus_encoder_ctl(e->enc, OPUS_GET_LOOKAHEAD(&la));
    return (int)la;
}

int ocm_opusenc_encode(ocm_opusenc *e, const int16_t *pcm, uint8_t *out, size_t cap) {
    if (cap > 0x7FFFFFFF) cap = 0x7FFFFFFF;
    int n = opus_encode(e->enc, pcm, OCM_OPUS_FRAME, out, (opus_int32)cap);
    return n < 0 ? -1 : n;
}

void ocm_opusenc_close(ocm_opusenc *e) {
    if (!e) return;
    opus_encoder_destroy(e->enc);
    free(e);
}
