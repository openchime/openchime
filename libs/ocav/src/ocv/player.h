/* Playing a video message (REQ-165, ARCH-110, docs/details/VIDEO-MESSAGES.md §8): an
 * MP4 in memory in, BGRA frames for the UI and PCM to the speaker out.
 *
 * The audio clock is master: a video frame is presented once the samples the
 * speaker has consumed reach its timestamp, and a frame that is already a frame
 * late when the next one is due is decoded but never shown. A decoder so slow
 * that it falls further behind than that skips ahead to the next keyframe the
 * clock has passed. A file with no
 * audio track, or a machine with no speaker, runs on the monotonic clock. */
#ifndef OCV_PLAYER_H
#define OCV_PLAYER_H

#include <stddef.h>
#include <stdint.h>

typedef enum { OCV_PLAYER_PAUSED, OCV_PLAYER_PLAYING, OCV_PLAYER_ENDED, OCV_PLAYER_ERROR } ocv_player_state;

typedef struct {
    ocv_player_state state;
    uint32_t position_ms, duration_ms;   /* the clock */
    uint32_t frame_ms;               /* the presented frame's time */
    int      width, height;          /* the track's declared size */
    int      has_audio;              /* audio is going to a device */
    uint64_t presented, dropped;     /* video frames */
    uint64_t seeks;                  /* seeks finished: ocv_player_seek's effect is in this status once
                                      * this has passed its value at the call */
} ocv_player_status;

typedef struct ocv_player ocv_player;

/* Open an MP4 held in memory. `mp4` is borrowed and must outlive the player.
 * Opens paused at the first frame. NULL if the file is not a video message. */
ocv_player *ocv_player_open(const uint8_t *mp4, size_t len);

void ocv_player_play(ocv_player *p);
void ocv_player_pause(ocv_player *p);
/* Seek to the video keyframe at or before `ms`; playback state is kept. */
void ocv_player_seek(ocv_player *p, uint32_t ms);
void ocv_player_volume(ocv_player *p, float gain);
void ocv_player_status_get(ocv_player *p, ocv_player_status *st);

/* Copy the presented frame as BGRA into `bgra` (`cap` bytes) if it is newer
 * than `*seq`: 1 copied, 0 nothing new, -1 `cap` too small (`*w`, `*h` set).
 * An audio-only file has no picture: this always answers 0, and `bgra`, `seq`,
 * `w` and `h` may all be NULL. */
int ocv_player_frame(ocv_player *p, uint8_t *bgra, size_t cap, int *w, int *h, uint64_t *seq);

void ocv_player_close(ocv_player *p);

/* A player with no thread, for tests on the held media clock
 * (ocv_media_clock_hold): opened as ocv_player_open opens one, with the first
 * frame shown before it returns, and played by ocv_player_step, which does on
 * the calling thread everything playback has to do by the clock's present
 * reading -- the requests made since, the frames due, the end -- and returns
 * once there is nothing more until the clock moves. ocv_player_step does
 * nothing on a player from ocv_player_open. */
ocv_player *ocv_player_open_stepped(const uint8_t *mp4, size_t len);
void        ocv_player_step(ocv_player *p);

/* Tests: make every video decode take this long on the media clock, to make the
 * decoder slow. A stepped player's decode moves the clock on by it. */
void ocv_player_test_decode_delay(ocv_player *p, int ms);

#endif
