/* Playing a video message (ocv/player.h).
 *
 * One worker thread owns the demuxed file, both decoders and the speaker ring.
 * The UI thread only flips requests under the mutex and copies the presented
 * frame out. The worker's loop is a turn at a time (worker_turn), so a stepped
 * player (ocv_player_open_stepped) takes the same turns on its caller's thread
 * instead. */
#define _POSIX_C_SOURCE 200809L
#include "ocv/media.h"
#include "ocv/player.h"
#include "ocm/codec.h"
#include "ocm/mp4.h"
#include "ocv/audio_dev.h"
#include "ocs/thread.h"
#include "ocs/port.h"      /* ocs_sleep_us */

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AUDIO_AHEAD     9600       /* keep ~200 ms queued at the speaker */
#define OPUS_PREROLL    3840       /* 80 ms decoded and discarded before a seek point */

static void sleep_ms(int ms) { ocs_sleep_us((int64_t)ms * 1000); }

/* The worker's own state: touched only by the thread taking its turns. */
typedef struct {
    struct ocv_player *p;
    ocm_vp9dec  *vdec;
    ocm_opusdec *adec;
    uint32_t    vnext;             /* next video sample to decode */
    uint32_t    anext;             /* next audio packet to decode */
    uint64_t    audio_discard;     /* decoded samples still to throw away */
    ocm_frame    pending;           /* decoded, not yet presented */
    int         have_pending;
    /* The clock: movie time `base_us` at audio position `base_played`, or at
     * monotonic time `base_wall` when there is no speaker. */
    int64_t     base_us;
    uint64_t    base_played;
    int64_t     base_wall;
    int         running;           /* the clock is advancing */
    int         decode_delay_ms;   /* tests: copied from the player each turn */
    int64_t     last_present_wall; /* when a frame was last shown */
    int64_t     end_us;            /* the file's duration */
    /* The sound played out before the picture ends: the clock goes on from
     * there by the media clock, or it would stand still short of the end. */
    int         drained;
    int64_t     drained_us, drained_wall;
} worker;

struct ocv_player {
    const uint8_t *file;
    ocm_mp4_info    info;
    ocv_audio_dev  *speaker;

    ocs_mutex     mu;
    int            quit;
    ocv_player_state state;
    int            want_play;
    int            seek_pending;
    uint32_t       seek_ms;
    int            decode_delay_ms;

    /* presented frame (under mu) */
    uint8_t       *bgra;
    int            fw, fh;
    size_t         bgra_cap;
    uint64_t       frame_seq;
    uint64_t       presented, dropped;
    uint64_t       seeks;              /* seeks finished */
    uint32_t       position_ms;
    uint32_t       frame_ms;

    worker         w;
    ocs_thread    thread;
    /* Opened with ocv_player_open_stepped: no thread, the caller takes the
     * worker's turns (ocv_player_step); `stopped` once a turn has ended it. */
    int            stepped, stopped;
};

/* ---- the worker ---------------------------------------------------------------- */

static int64_t clock_us(worker *w) {
    if (!w->running) return w->base_us;
    if (w->p->speaker) {
        int64_t at = w->base_us + (int64_t)((ocv_audio_playback_position(w->p->speaker) - w->base_played) * 1000000 / OCM_OPUS_RATE);
        if (w->anext >= w->p->info.audio.n_samples && ocv_audio_playback_queued(w->p->speaker) == 0) {
            if (!w->drained) { w->drained = 1; w->drained_us = at; w->drained_wall = ocv_media_clock_us(); }
            return w->drained_us + (ocv_media_clock_us() - w->drained_wall);
        }
        w->drained = 0;
        return at;
    }
    return w->base_us + (ocv_media_clock_us() - w->base_wall);
}

static int64_t video_us(const ocv_player *p, uint32_t i) {
    return (int64_t)(p->info.video.samples[i].dts * 1000000 / p->info.video.timescale);
}

/* Present `f`: convert into the shared BGRA buffer. */
static void present(ocv_player *p, const ocm_frame *f, int64_t pts_us) {
    size_t need = (size_t)f->width * (size_t)f->height * 4;
    ocs_mutex_lock(&p->mu);
    if (need > p->bgra_cap) {
        uint8_t *b = realloc(p->bgra, need);
        if (!b) { ocs_mutex_unlock(&p->mu); return; }
        p->bgra = b; p->bgra_cap = need;
    }
    ocv_i420_to_bgra(f, p->bgra, f->width * 4);
    p->fw = f->width; p->fh = f->height;
    p->frame_seq++;
    p->presented++;
    p->frame_ms = (uint32_t)(pts_us / 1000);
    ocs_mutex_unlock(&p->mu);
}

/* Decode the next video sample into `pending`. 0 decoded, 1 none left, -1 error. */
static int decode_video(worker *w) {
    ocv_player *p = w->p;
    while (w->vnext < p->info.video.n_samples) {
        const ocm_mp4_sample *s = &p->info.video.samples[w->vnext];
        int64_t pts = video_us(p, w->vnext);
        w->vnext++;
        ocm_frame f;
        int rc = ocm_vp9dec_decode(w->vdec, p->file + s->offset, s->size, pts, &f);
        /* A slow decoder, for tests: the time it takes passes on the media
         * clock, as the rest of playback's does. A stepped player's caller is
         * waiting on the decode, so the decode moves the clock itself. */
        if (w->decode_delay_ms > 0 && p->stepped) {
            ocv_media_clock_advance_us((int64_t)w->decode_delay_ms * 1000);
        } else if (w->decode_delay_ms > 0) {
            int64_t until = ocv_media_clock_us() + (int64_t)w->decode_delay_ms * 1000;
            while (!ocv_media_clock_wait_until(until, 10)) {
                ocs_mutex_lock(&p->mu); int quit = p->quit; ocs_mutex_unlock(&p->mu);
                if (quit) break;
            }
        }
        if (rc < 0) return -1;
        if (rc == 1) continue;
        /* The decoder's frame is only valid until its next call: keep a copy. */
        if (!w->pending.plane[0] || w->pending.width != f.width || w->pending.height != f.height) {
            ocv_frame_free(&w->pending);
            if (ocv_frame_alloc(&w->pending, f.width, f.height) != 0) return -1;
        }
        ocv_frame_copy(&w->pending, &f);
        w->have_pending = 1;
        return 0;
    }
    w->have_pending = 0;
    return 1;
}

static void fill_audio(worker *w) {
    ocv_player *p = w->p;
    if (!p->speaker || !w->adec) return;
    int16_t pcm[5760];
    while (ocv_audio_playback_queued(p->speaker) < AUDIO_AHEAD && w->anext < p->info.audio.n_samples) {
        const ocm_mp4_sample *s = &p->info.audio.samples[w->anext++];
        int n = ocm_opusdec_decode(w->adec, p->file + s->offset, s->size, pcm, (int)(sizeof pcm / sizeof *pcm));
        if (n <= 0) continue;
        int off = 0;
        if (w->audio_discard > 0) {
            off = w->audio_discard >= (uint64_t)n ? n : (int)w->audio_discard;
            w->audio_discard -= (uint64_t)off;
        }
        if (n > off) ocv_audio_playback_write(p->speaker, pcm + off, (size_t)(n - off));
    }
}

/* Point the speaker path at movie time `at_us`: drop what is queued, restart the
 * decoder a little early so it has converged, and discard up to the target. */
static int audio_reposition(worker *w, int64_t at_us) {
    ocv_player *p = w->p;
    if (!p->speaker || !w->adec) return 0;
    ocv_audio_playback_flush(p->speaker);
    ocm_opusdec_close(w->adec);
    w->adec = ocm_opusdec_open(p->info.opus_channels);
    if (!w->adec) return -1;
    /* Decoded stream sample `target` is movie time `at_us`. */
    uint64_t target = (uint64_t)(at_us * p->info.audio.timescale / 1000000) + p->info.opus_preskip;
    uint64_t from = target > OPUS_PREROLL ? target - OPUS_PREROLL : 0;
    uint32_t a = 0;
    while (a + 1 < p->info.audio.n_samples && p->info.audio.samples[a + 1].dts <= from) a++;
    w->anext = a;
    w->audio_discard = target > p->info.audio.samples[a].dts ? target - p->info.audio.samples[a].dts : 0;
    w->base_played = ocv_audio_playback_position(p->speaker);
    return 0;
}

/* Move every decoder and the clock to the keyframe at or before `ms`, and show it.
 * A read-aloud rendering has no video track (ARCH-111): there is no keyframe to
 * snap to and no picture to show, so the position is exactly what was asked and
 * only the audio moves. */
static int seek_to(worker *w, uint32_t ms) {
    ocv_player *p = w->p;
    if (!p->info.video.present) {
        int64_t at_us = (int64_t)ms * 1000;
        w->have_pending = 0;
        if (audio_reposition(w, at_us) != 0) return -1;
        w->base_us = at_us;
        w->base_wall = ocv_media_clock_us();
        ocs_mutex_lock(&p->mu); p->position_ms = ms; ocs_mutex_unlock(&p->mu);
        return 0;
    }
    uint64_t dts = (uint64_t)ms * p->info.video.timescale / 1000;
    int k = ocm_mp4_keyframe_before(&p->info, dts);
    if (k < 0) k = 0;
    w->vnext = (uint32_t)k;
    w->have_pending = 0;
    if (decode_video(w) < 0) return -1;
    int64_t at_us = w->have_pending ? w->pending.pts_us : video_us(p, (uint32_t)k);

    if (audio_reposition(w, at_us) != 0) return -1;
    w->base_us = at_us;
    w->base_wall = ocv_media_clock_us();
    ocs_mutex_lock(&p->mu); p->position_ms = (uint32_t)(at_us / 1000); ocs_mutex_unlock(&p->mu);
    if (w->have_pending) { present(p, &w->pending, at_us); w->have_pending = 0; if (decode_video(w) < 0) return -1; }
    return 0;
}

/* What a turn of the worker leaves to do: take another at once; nothing until a
 * request comes (paused); wait on the media clock for `*wait_ms`; or stop, for
 * good (closed, or an error, which the state then says). */
enum { TURN_AGAIN, TURN_IDLE, TURN_WAIT, TURN_END };

/* The worker's start: its decoders, and the first frame shown. 0, or -1 with
 * the player's state ERROR. */
static int worker_begin(ocv_player *p) {
    worker *w = &p->w;
    w->p = p;
    w->vdec = p->info.video.present ? ocm_vp9dec_open() : NULL;
    w->adec = p->info.audio.present ? ocm_opusdec_open(p->info.opus_channels) : NULL;
    w->end_us = (int64_t)p->info.duration_ms * 1000;
    if ((p->info.video.present && !w->vdec) || (p->info.audio.present && !w->adec) || seek_to(w, 0) != 0) {
        ocs_mutex_lock(&p->mu); p->state = OCV_PLAYER_ERROR; ocs_mutex_unlock(&p->mu);
        return -1;
    }
    return 0;
}

static void worker_end(ocv_player *p) {
    worker *w = &p->w;
    ocv_frame_free(&w->pending);
    ocm_vp9dec_close(w->vdec);
    ocm_opusdec_close(w->adec);
    w->vdec = NULL;
    w->adec = NULL;
}

static int worker_fail(ocv_player *p) {
    ocs_mutex_lock(&p->mu); p->state = OCV_PLAYER_ERROR; ocs_mutex_unlock(&p->mu);
    return TURN_END;
}

/* One turn: take the requests, then present, drop or decode what the clock has
 * made due, or end. */
static int worker_turn(ocv_player *p, int *wait_ms) {
    worker *w = &p->w;
    ocs_mutex_lock(&p->mu);
    int quit = p->quit, want = p->want_play, seek = p->seek_pending;
    uint32_t seek_ms = p->seek_ms;
    w->decode_delay_ms = p->decode_delay_ms;
    p->seek_pending = 0;
    ocs_mutex_unlock(&p->mu);
    if (quit) return TURN_END;

    if (seek) {
        int was = w->running;
        w->running = 0;
        if (seek_to(w, seek_ms) != 0) return worker_fail(p);
        w->running = was;
        ocs_mutex_lock(&p->mu);
        if (p->state == OCV_PLAYER_ENDED) p->state = OCV_PLAYER_PAUSED;
        p->seeks++;
        ocs_mutex_unlock(&p->mu);
    }
    if (want && !w->running) {
        ocs_mutex_lock(&p->mu);
        int ended = p->state == OCV_PLAYER_ENDED;
        ocs_mutex_unlock(&p->mu);
        if (ended && seek_to(w, 0) != 0) return worker_fail(p);
        w->running = 1;
        w->base_wall = ocv_media_clock_us();
        if (p->speaker) w->base_played = ocv_audio_playback_position(p->speaker);
        fill_audio(w);
        ocs_mutex_lock(&p->mu); p->state = OCV_PLAYER_PLAYING; ocs_mutex_unlock(&p->mu);
    } else if (!want && w->running) {
        /* Pausing is a seek to where the clock stands, without the keyframe
         * snap: stop the clock and drop what the speaker has queued. */
        int64_t now = clock_us(w);
        w->running = 0;
        w->base_us = now;
        if (audio_reposition(w, now) != 0) return worker_fail(p);
        ocs_mutex_lock(&p->mu); if (p->state == OCV_PLAYER_PLAYING) p->state = OCV_PLAYER_PAUSED; ocs_mutex_unlock(&p->mu);
    }

    if (!w->running) return TURN_IDLE;

    fill_audio(w);
    int64_t now = clock_us(w);
    ocs_mutex_lock(&p->mu);
    p->position_ms = (uint32_t)((now < 0 ? 0 : now > w->end_us ? w->end_us : now) / 1000);
    ocs_mutex_unlock(&p->mu);
    if (w->have_pending && w->pending.pts_us <= now) {
        int64_t next_us = w->vnext < p->info.video.n_samples ? video_us(p, w->vnext) : INT64_MAX;
        /* However late, a frame is shown at least every 100 ms, so a slow
         * decoder degrades to a low frame rate rather than a frozen picture. */
        int starved = ocv_media_clock_us() - w->last_present_wall > 100000;
        if (next_us <= now && !starved) {
            /* Late by more than a frame, with the next also due: skip showing
             * it. If the clock has passed a later keyframe, no amount of
             * decoding in between is worth doing — jump there. */
            ocs_mutex_lock(&p->mu); p->dropped++; ocs_mutex_unlock(&p->mu);
            int k = ocm_mp4_keyframe_before(&p->info, (uint64_t)now * p->info.video.timescale / 1000000);
            if (k >= 0 && (uint32_t)k >= w->vnext) {
                ocs_mutex_lock(&p->mu); p->dropped += (uint32_t)k - w->vnext; ocs_mutex_unlock(&p->mu);
                w->vnext = (uint32_t)k;
            }
        } else {
            present(p, &w->pending, w->pending.pts_us);
            w->last_present_wall = ocv_media_clock_us();
        }
        if (decode_video(w) < 0) return worker_fail(p);
        return TURN_AGAIN;
    }
    if (!w->have_pending && now >= w->end_us) {
        w->running = 0;
        w->base_us = w->end_us;
        ocs_mutex_lock(&p->mu);
        p->state = OCV_PLAYER_ENDED;
        p->want_play = 0;
        p->position_ms = p->info.duration_ms;
        ocs_mutex_unlock(&p->mu);
        return TURN_AGAIN;
    }
    int64_t ms = w->have_pending ? (w->pending.pts_us - now) / 1000 : 10;
    *wait_ms = (int)(ms < 1 ? 1 : ms > 10 ? 10 : ms);
    return TURN_WAIT;
}

static void *player_main(void *arg) {
    ocv_player *p = arg;
    if (worker_begin(p) == 0) {
        for (;;) {
            int wait_ms = 0, t = worker_turn(p, &wait_ms);
            if (t == TURN_END) break;
            if (t == TURN_IDLE) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
                ocv_media_idle_harness();
                sleep_ms(1);
#else
                sleep_ms(10);
#endif
            }
            else if (t == TURN_WAIT) (void)ocv_media_clock_wait_until(ocv_media_clock_us() + (int64_t)wait_ms * 1000, wait_ms);
        }
    }
    worker_end(p);
    return NULL;
}

/* ---- public ------------------------------------------------------------------------ */

/* A player with its file parsed and its speaker open, paused, no worker yet. */
static ocv_player *player_new(const uint8_t *mp4, size_t len) {
    ocv_player *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    if (ocm_mp4_parse(mp4, len, &p->info) != 0) { free(p); return NULL; }
    p->file = mp4;
    if (p->info.audio.present) {
        int aerr;
        p->speaker = ocv_audio_playback_open(NULL, OCM_OPUS_RATE, 1, &aerr);
    }
    ocs_mutex_init(&p->mu);
    p->state = OCV_PLAYER_PAUSED;
    return p;
}

static void player_free(ocv_player *p) {
    ocv_audio_close(p->speaker);
    ocm_mp4_info_free(&p->info);
    free(p->bgra);
    ocs_mutex_destroy(&p->mu);
    free(p);
}

ocv_player *ocv_player_open(const uint8_t *mp4, size_t len) {
    ocv_player *p = player_new(mp4, len);
    if (!p) return NULL;
    if (ocv_media_thread_create(&p->thread, player_main, p) != 0) { player_free(p); return NULL; }
    return p;
}

ocv_player *ocv_player_open_stepped(const uint8_t *mp4, size_t len) {
    ocv_player *p = player_new(mp4, len);
    if (!p) return NULL;
    p->stepped = 1;
    if (worker_begin(p) != 0) p->stopped = 1;
    return p;
}

void ocv_player_step(ocv_player *p) {
    if (!p->stepped) return;
    while (!p->stopped) {
        int wait_ms = 0, t = worker_turn(p, &wait_ms);
        if (t == TURN_END) p->stopped = 1;
        if (t != TURN_AGAIN) break;
    }
}

void ocv_player_play(ocv_player *p)  { ocs_mutex_lock(&p->mu); p->want_play = 1; ocs_mutex_unlock(&p->mu); }
void ocv_player_pause(ocv_player *p) { ocs_mutex_lock(&p->mu); p->want_play = 0; ocs_mutex_unlock(&p->mu); }

void ocv_player_seek(ocv_player *p, uint32_t ms) {
    ocs_mutex_lock(&p->mu);
    p->seek_ms = ms > p->info.duration_ms ? p->info.duration_ms : ms;
    p->seek_pending = 1;
    ocs_mutex_unlock(&p->mu);
}

void ocv_player_volume(ocv_player *p, float gain) {
    if (p->speaker) ocv_audio_playback_volume(p->speaker, gain);
}

void ocv_player_status_get(ocv_player *p, ocv_player_status *st) {
    ocs_mutex_lock(&p->mu);
    st->state = p->state;
    st->position_ms = p->position_ms;
    st->frame_ms = p->frame_ms;
    st->duration_ms = p->info.duration_ms;
    st->width = p->info.width;
    st->height = p->info.height;
    st->has_audio = p->speaker != NULL;
    st->presented = p->presented;
    st->dropped = p->dropped;
    st->seeks = p->seeks;
    ocs_mutex_unlock(&p->mu);
}

int ocv_player_frame(ocv_player *p, uint8_t *bgra, size_t cap, int *w, int *h, uint64_t *seq) {
    /* A read-aloud rendering has no picture at all (ARCH-111), so a caller
     * playing one asks with nothing to fill in and is told "nothing new". */
    if (!p->info.video.present || !bgra || !seq) {
        if (w) *w = 0;
        if (h) *h = 0;
        return 0;
    }
    ocs_mutex_lock(&p->mu);
    int rc = 0;
    *w = p->fw; *h = p->fh;
    if (p->frame_seq != *seq && p->bgra) {
        size_t need = (size_t)p->fw * (size_t)p->fh * 4;
        if (cap < need) rc = -1;
        else { memcpy(bgra, p->bgra, need); *seq = p->frame_seq; rc = 1; }
    }
    ocs_mutex_unlock(&p->mu);
    return rc;
}

void ocv_player_test_decode_delay(ocv_player *p, int ms) {
    ocs_mutex_lock(&p->mu); p->decode_delay_ms = ms; ocs_mutex_unlock(&p->mu);
}

void ocv_player_close(ocv_player *p) {
    if (!p) return;
    if (p->stepped) {
        worker_end(p);
    } else {
        ocs_mutex_lock(&p->mu); p->quit = 1; ocs_mutex_unlock(&p->mu);
        ocs_thread_join(p->thread);
    }
    player_free(p);
}
