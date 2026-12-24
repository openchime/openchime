/* A call's transcript from this device (calltr.h). */
#include "ocvo/calltr.h"
#include "ocvo/segmenter.h"
#include "ocs/thread.h"
#include "ocw/protocol.h"
#include <stdlib.h>
#include <string.h>

/* As dictation's free talk: libfvad's aggressiveness. */
#define CALLTR_VAD_MODE 2

struct ocvo_calltr {
    ocs_mutex          mu;
    ocvo_segmenter    *seg;
    ocvo_dictate_send  send;
    void              *ctx;
    uint64_t           call_id;
    unsigned           sent;
};

ocvo_calltr *ocvo_calltr_new(ocvo_dictate_send send, void *ctx, uint64_t call_id, uint32_t max_ms) {
    if (!send || !call_id) return NULL;
    ocvo_calltr *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    uint32_t cap_ms = max_ms ? max_ms : 30000;
    t->seg = ocvo_seg_new(0, (size_t)cap_ms * (OCVO_SEG_RATE / 1000), CALLTR_VAD_MODE);
    if (!t->seg) { free(t); return NULL; }
    ocs_mutex_init(&t->mu);
    t->send = send;
    t->ctx = ctx;
    t->call_id = call_id;
    return t;
}

void ocvo_calltr_frame(ocvo_calltr *t, const int16_t *frame) {
    static const int16_t hush[OCVO_SEG_FRAME];
    if (!t) return;
    ocs_mutex_lock(&t->mu);
    if (ocvo_seg_push(t->seg, frame ? frame : hush)) {
        size_t n = 0;
        int16_t *pcm = ocvo_seg_take(t->seg, &n);
        if (pcm && n) {
            t->send(t->ctx, OCW_STT_MODE_CALL, t->call_id, 0, pcm, n);
            t->sent++;
        }
        free(pcm);
    }
    ocs_mutex_unlock(&t->mu);
}

unsigned ocvo_calltr_sent(ocvo_calltr *t) {
    if (!t) return 0;
    ocs_mutex_lock(&t->mu);
    unsigned n = t->sent;
    ocs_mutex_unlock(&t->mu);
    return n;
}

void ocvo_calltr_free(ocvo_calltr *t) {
    if (!t) return;
    ocvo_seg_free(t->seg);
    ocs_mutex_destroy(&t->mu);
    free(t);
}
