/*
 * OpenChime TUI — reading new messages aloud (talking mode, READ-ALOUD.md), as
 * the graphical client does it (libs/ocgui/src/ocg/voice.c): turned on for the
 * conversation on screen, from now forward; each message that arrives is
 * played end to end, in order; moving to another conversation stops it; no
 * pause, skip or speed. The core queues and fetches the speech; this plays it
 * and moves the queue on, and keeps a status line that says where it stands.
 *
 * Both what it plays through and what it reads and tells are tables, so a test
 * drives the loop with no audio device and no connection.
 */

#ifndef OCUI_LISTEN_H
#define OCUI_LISTEN_H

#include <stddef.h>
#include <stdint.h>

/* Playing one message's speech (an audio-only MP4). */
typedef struct {
    void *(*open)(const uint8_t *mp4, size_t len);  /* NULL: nothing can play it */
    void  (*play)(void *p);
    int   (*finished)(void *p);                      /* 1 once it ended or failed */
    void  (*close)(void *p);
} ocui_player_ops;

/* ocv_player, over the platform's audio device. */
extern const ocui_player_ops ocui_player_ocv;

/* The core: the client's commands and the model's queue (client.h, model.h). */
typedef struct {
    void     *ctx;
    void     (*listen)(void *ctx, uint64_t channel_id, int on);
    void     (*done)(void *ctx);                     /* oca_client_listen_done */
    void     (*mark_read)(void *ctx, uint64_t channel_id);
    unsigned (*queued)(void *ctx);                   /* oca_model_listen_queued */
    int      (*busy)(void *ctx);                     /* fetching, or speech ready to take */
    uint64_t (*take)(void *ctx, uint8_t **mp4, size_t *len);
    int      (*unread)(void *ctx, uint64_t channel_id);
} ocui_listen_src;

typedef struct {
    const ocui_player_ops *player;
    ocui_listen_src src;
    int       on;
    uint64_t  channel;
    void     *playing;          /* the player of the message being read, or NULL */
    uint8_t  *bytes;            /* its speech, which the player borrows */
    int       heard;            /* something was played since the conversation was last caught up */
    char      status[96];       /* the status line; "" before it was ever turned on */
} ocui_listen;

void ocui_listen_init(ocui_listen *l, const ocui_player_ops *player, const ocui_listen_src *src);

/* Turn it on for `channel` (the conversation on screen), or off. */
void ocui_listen_set(ocui_listen *l, uint64_t channel, int on);

/* Once a loop: the conversation on screen is `sel`. Plays what the core has
 * ready, moves the queue on when a message ends, stops when `sel` moved, and
 * marks the conversation read once everything that arrived has been heard.
 * 1 when the status line changed. */
int ocui_listen_tick(ocui_listen *l, uint64_t sel);

/* The status line ("Reading aloud: on, 3 queued"), or "" when there is nothing to say. */
const char *ocui_listen_status(const ocui_listen *l);

/* Stop and let go of everything, as when the program closes. */
void ocui_listen_drop(ocui_listen *l);

#endif /* OCUI_LISTEN_H */
