/* A dictation session (ocvo/dictate.h). */
#define _POSIX_C_SOURCE 200809L
#include "ocvo/dictate.h"

#include "ocv/audio_dev.h"
#include "ocv/processor.h"
#include "ocvo/segmenter.h"
#include "ocs/thread.h"
#include "ocs/port.h"      /* ocs_sleep_us */
#include "ocw/protocol.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* libfvad's aggressiveness: 2 rejects steady background noise without clipping
 * soft word onsets (VOICE-INPUT.md §4). */
#define DICTATE_VAD_MODE 2

struct ocvo_dictate {
    ocvo_dictate_send   send;
    void               *send_ctx;
    uint8_t             mode;
    uint64_t            channel_id, thread_root;
    ocv_audio_dev       *mic;
    const ocv_audio_processor *proc;
    void               *proc_state;
    ocvo_segmenter       *seg;
    ocs_thread         thread;
    int                 threaded;      /* a capture thread runs the turns */
    int16_t             frame[OCVO_SEG_FRAME];   /* the frame being filled */
    size_t              have;
    int64_t             frame_pts;
    atomic_int          stop;
    atomic_int          speaking;
};

static void nap(int ms) { ocs_sleep_us((int64_t)ms * 1000); }

static void send_ready(ocvo_dictate *d) {
    size_t n = 0;
    int16_t *pcm = ocvo_seg_take(d->seg, &n);
    if (pcm && n) {
        d->send(d->send_ctx, d->mode, d->channel_id, d->thread_root, pcm, n);
    }
    free(pcm);                    /* the client copied it; nothing keeps it now */
}

/* One turn: what the microphone has, taken; each whole frame, with the client's
 * own sound taken out, handed to the segmenter, and each segment it closes
 * sent. How many samples were taken: 0 when the microphone had none. */
static size_t capture_turn(ocvo_dictate *d) {
    int16_t ref[OCVO_SEG_FRAME];
    size_t taken = 0;
    for (;;) {
        int64_t pts = 0;
        size_t got = ocv_audio_capture_read(d->mic, d->frame + d->have, OCVO_SEG_FRAME - d->have, &pts);
        if (got == 0) return taken;
        taken += got;
        if (d->have == 0) d->frame_pts = pts;
        d->have += got;
        if (d->have < OCVO_SEG_FRAME) continue;
        d->have = 0;
        /* The client's own sound out first: what the speaker played at this
         * moment is subtracted from what the microphone heard. */
        ocv_audio_reference(d->frame_pts, ref, OCVO_SEG_FRAME);
        d->proc->process(d->proc_state, d->frame, ref, OCVO_SEG_FRAME);
        if (ocvo_seg_push(d->seg, d->frame)) send_ready(d);
        atomic_store(&d->speaking, ocvo_seg_speaking(d->seg));
    }
}

static void *capture_main(void *arg) {
    ocvo_dictate *d = arg;
    while (!atomic_load(&d->stop))
        if (capture_turn(d) == 0) nap(5);
    return NULL;
}

static ocvo_dictate *dictate_open(int threaded, ocvo_dictate_send send, void *ctx, uint8_t mode, uint64_t channel_id,
                             uint64_t thread_root,
                             const char *mic_id, uint32_t max_ms, int *err) {
    int dummy;
    if (!err) err = &dummy;
    if (!send || (mode != OCW_STT_MODE_PTT && mode != OCW_STT_MODE_FREE) ||
        (mode == OCW_STT_MODE_FREE && channel_id == 0)) { *err = OCVO_DICTATE_FAILED; return NULL; }
    ocvo_dictate *d = calloc(1, sizeof *d);
    if (!d) { *err = OCVO_DICTATE_FAILED; return NULL; }
    d->send = send;
    d->send_ctx = ctx;
    d->mode = mode;
    d->channel_id = channel_id;
    d->thread_root = thread_root;
    uint32_t cap_ms = max_ms ? max_ms : 30000;
    d->seg = ocvo_seg_new(mode == OCW_STT_MODE_PTT, (size_t)cap_ms * (OCVO_SEG_RATE / 1000), DICTATE_VAD_MODE);
    d->proc = &ocv_processor_speex;
    d->proc_state = d->proc->open(OCVO_SEG_RATE, OCVO_SEG_FRAME);
    if (!d->proc_state) { d->proc = &ocv_processor_none; d->proc_state = d->proc->open(OCVO_SEG_RATE, OCVO_SEG_FRAME); }
    if (!d->seg) { ocvo_dictate_stop(d, 0); *err = OCVO_DICTATE_FAILED; return NULL; }
    int aerr = 0;
    d->mic = ocv_audio_capture_open(mic_id, OCVO_SEG_RATE, 1, &aerr);
    if (!d->mic) {
        ocvo_dictate_stop(d, 0);
        *err = aerr == OCV_AUDIO_DENIED ? OCVO_DICTATE_DENIED : aerr == OCV_AUDIO_NODEVICE ? OCVO_DICTATE_NODEVICE
             : aerr == OCV_AUDIO_BUSY ? OCVO_DICTATE_BUSY : OCVO_DICTATE_FAILED;
        return NULL;
    }
    d->threaded = threaded;
    if (threaded && ocs_thread_create(&d->thread, capture_main, d) != 0) {
        ocv_audio_close(d->mic);
        d->mic = NULL;
        ocvo_dictate_stop(d, 0);
        *err = OCVO_DICTATE_FAILED;
        return NULL;
    }
    *err = OCVO_DICTATE_OK;
    return d;
}

ocvo_dictate *ocvo_dictate_start(ocvo_dictate_send send, void *ctx, uint8_t mode, uint64_t channel_id,
                             uint64_t thread_root,
                             const char *mic_id, uint32_t max_ms, int *err) {
    return dictate_open(1, send, ctx, mode, channel_id, thread_root, mic_id, max_ms, err);
}

ocvo_dictate *ocvo_dictate_start_stepped(ocvo_dictate_send send, void *ctx, uint8_t mode, uint64_t channel_id,
                                     uint64_t thread_root,
                                     const char *mic_id, uint32_t max_ms, int *err) {
    return dictate_open(0, send, ctx, mode, channel_id, thread_root, mic_id, max_ms, err);
}

void ocvo_dictate_stop(ocvo_dictate *d, int send_rest) {
    if (!d) return;
    if (d->mic) {
        atomic_store(&d->stop, 1);
        if (d->threaded) ocs_thread_join(d->thread);
        if (send_rest && ocvo_seg_finish(d->seg)) send_ready(d);
        ocv_audio_close(d->mic);          /* released the moment the session ends */
    }
    if (d->proc_state) d->proc->close(d->proc_state);
    ocvo_seg_free(d->seg);
    free(d);
}

uint8_t  ocvo_dictate_mode(const ocvo_dictate *d)        { return d->mode; }
uint64_t ocvo_dictate_channel(const ocvo_dictate *d)     { return d->channel_id; }
uint64_t ocvo_dictate_thread_root(const ocvo_dictate *d) { return d->thread_root; }
int      ocvo_dictate_speaking(const ocvo_dictate *d)    { return atomic_load(&((ocvo_dictate *)d)->speaking); }
