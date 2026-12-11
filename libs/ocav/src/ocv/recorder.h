/* Recording a video message (REQ-162, ARCH-110, docs/details/VIDEO-MESSAGES.md §4), or
 * with `audio_only` an audio clip (REQ-273): the microphone alone, Opus in an
 * audio-only MP4, no poster. For a video message: a
 * camera -- or a screen or window, with the camera in a box -- and a microphone
 * and the computer's sound in, a VP9 + Opus MP4 and a JPEG poster out, both in
 * memory, since a client writes no files (ARCH-88).
 *
 * Opening a recorder opens the devices and starts the preview; nothing is
 * encoded until ocv_recorder_start. Closing it releases both devices at once. */
#ifndef OCV_RECORDER_H
#define OCV_RECORDER_H

#include <stddef.h>
#include <stdint.h>

#define OCV_RECORDER_CAP_MS 300000u          /* five minutes (REQ-162) */
/* A recording stops this far short of the daemon's video cap (WORKSPACE_INFO's
 * max_video_size, REQ-164), so the moov and the last packets still fit. */
#define OCV_RECORDER_HEADROOM (5u * 1024u * 1024u)

/* The byte budget for a daemon's cap: the headroom below it, or a thirty-second
 * of it for a cap too small to spare 5 MiB twice. 0 for 0: no cap known. */
static inline uint64_t ocv_recorder_budget(uint64_t cap) {
    return cap > 2ull * OCV_RECORDER_HEADROOM ? cap - OCV_RECORDER_HEADROOM : cap - cap / 32;
}

/* The quality a user picks: the height recorded at, 16:9. A camera that cannot
 * deliver it gives the nearest it has, and anything larger is scaled down. */
enum { OCV_REC_Q360 = 360, OCV_REC_Q720 = 720, OCV_REC_Q1080 = 1080 };

enum {
    OCV_REC_OK              =  0,
    OCV_REC_CAMERA_DENIED   = -1,
    OCV_REC_CAMERA_NODEVICE = -2,
    OCV_REC_CAMERA_BUSY     = -3,
    OCV_REC_MIC_DENIED      = -4,
    OCV_REC_FAILED          = -5,
    /* Voice input holds the microphone; it has one owner at a time (ARCH-112). */
    OCV_REC_MIC_BUSY        = -6,
    /* A screen recording: the system refused the capture; this Windows cannot
     * capture screens; the screen or window is gone. */
    OCV_REC_SCREEN_DENIED   = -7,
    OCV_REC_SCREEN_UNSUPPORTED = -8,
    OCV_REC_SCREEN_GONE     = -9,
    /* An audio clip: no microphone to record. */
    OCV_REC_MIC_NODEVICE    = -10,
};

typedef enum {
    OCV_REC_PREVIEW,          /* devices open, nothing recorded */
    OCV_REC_RECORDING,
    OCV_REC_FINISHING,        /* stopped; flushing and assembling the file */
    OCV_REC_DONE,             /* ocv_recorder_take has a result */
    OCV_REC_ERROR,
} ocv_rec_state;

typedef struct {
    const char *camera_id;   /* NULL or "" for the default */
    const char *mic_id;
    uint32_t    cap_ms;      /* 0 for OCV_RECORDER_CAP_MS; OPENCHIME_DEV_VIDEO_CAP_MS overrides */
    int         width, height, fps;   /* 0 for 1280×720 at 30; a screen fits inside the size */
    uint64_t    max_bytes;   /* the byte budget, ocv_recorder_budget(the daemon's cap); required */
    /* A screen recording: a screen or window from ocv_capture_list_screens, NULL
     * or "" to record the camera. With `with_camera`, camera_id's camera is
     * boxed into `corner` (OCV_CORNER_*). `computer_sound` adds what the
     * computer plays, mixed with the microphone. */
    const char *screen_id;
    int         with_camera;
    int         corner;
    int         computer_sound;
    /* An audio clip: no camera or screen; the microphone required. The result
     * has no poster and no size. */
    int         audio_only;
} ocv_recorder_opts;

typedef struct {
    ocv_rec_state state;
    uint32_t     elapsed_ms;
    uint32_t     frames;             /* camera frames taken into the recording so far */
    uint32_t     cap_ms;
    int          level;              /* microphone peak, 0..32767 */
    int          has_audio;          /* a microphone is recording */
    int          stepped_down;       /* the encoder fell behind and dropped a size */
    int          enc_width, enc_height;   /* what is being encoded */
    uint64_t     dropped_frames;
    int          screen;             /* recording a screen or window */
    int          computer_sound;     /* the computer's sound is being recorded */
    int          source_gone;        /* the window closed; what came before was kept */
    int          audio_only;         /* recording an audio clip */
} ocv_rec_status;

typedef struct {
    uint8_t *video;   size_t video_len;    /* the MP4 (an audio clip's too) */
    uint8_t *poster;  size_t poster_len;   /* the JPEG; none for an audio clip */
    uint32_t duration_ms;
    int      width, height;
    /* The microphone alone, at 16 kHz mono, on the video's timeline from its
     * first frame: what a transcript is made from (VIDEO-MESSAGES.md). NULL
     * when nothing was recorded from a microphone. */
    int16_t *speech;  size_t speech_samples;
} ocv_rec_result;

typedef struct ocv_recorder ocv_recorder;

/* Open the devices and begin the preview. NULL on failure with `*err` an
 * OCV_REC_* code. A machine with no microphone records video alone; a
 * microphone the OS denies is an error (the user should be told, not
 * silently recorded without sound). */
ocv_recorder *ocv_recorder_open(const ocv_recorder_opts *opts, int *err);

/* Copy the latest camera frame as BGRA into `bgra` (`cap` bytes) if it is newer
 * than `*seq`. Returns 1 with `*w`, `*h`, `*seq` updated, 0 when nothing is
 * new, -1 when `cap` is too small (`*w`, `*h` still set). */
int ocv_recorder_preview(ocv_recorder *r, uint8_t *bgra, size_t cap, int *w, int *h, uint64_t *seq);

int  ocv_recorder_start(ocv_recorder *r);
/* Stop recording and assemble the file on the encode thread. */
void ocv_recorder_stop(ocv_recorder *r);
void ocv_recorder_status(ocv_recorder *r, ocv_rec_status *st);
/* Once DONE: move the result out (0), leaving nothing in the recorder. */
int  ocv_recorder_take(ocv_recorder *r, ocv_rec_result *out);
/* Stop everything, release the devices, free any result not taken. */
void ocv_recorder_close(ocv_recorder *r);

/* A recorder with no threads, for tests on the held media clock
 * (ocv_media_clock_hold): opened as ocv_recorder_open opens one, and run by
 * ocv_recorder_step, which does on the calling thread everything the capture
 * and encode threads would by the clock's present reading -- the frames due
 * taken, encoded with the audio up to them, the file finished once it stops --
 * and returns once there is nothing more until the clock moves. A stop, the
 * cap or a source that went away is DONE by the time the step returns.
 * ocv_recorder_step does nothing on a recorder from ocv_recorder_open. */
ocv_recorder *ocv_recorder_open_stepped(const ocv_recorder_opts *opts, int *err);
void          ocv_recorder_step(ocv_recorder *r);

void ocv_rec_result_free(ocv_rec_result *res);

/* The poster rule: the index of the first video keyframe at or after 1 s, else
 * the first keyframe. */
struct ocm_mp4_info;
int ocv_recorder_poster_index(const struct ocm_mp4_info *info);

/* Decode that keyframe out of an MP4 in memory and encode it as JPEG into
 * `*jpeg` (malloc'd). Returns 0 or -1. */
int ocv_recorder_poster_jpeg(const uint8_t *mp4, size_t len, uint8_t **jpeg, size_t *jpeg_len,
                            int *width, int *height);

#endif
