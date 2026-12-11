/*
 * OpenChime TUI — reading new messages aloud (listen.h).
 */

#include "ocui/listen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocv/player.h"

/* --- ocv_player behind the table ------------------------------------------------- */

static void *ocv_open(const uint8_t *mp4, size_t len) { return ocv_player_open(mp4, len); }
static void  ocv_play(void *p) { ocv_player_play(p); }
static int   ocv_finished(void *p) {
    ocv_player_status st;
    ocv_player_status_get(p, &st);
    return st.state == OCV_PLAYER_ENDED || st.state == OCV_PLAYER_ERROR;
}
static void  ocv_close(void *p) { ocv_player_close(p); }

const ocui_player_ops ocui_player_ocv = { ocv_open, ocv_play, ocv_finished, ocv_close };

/* --- the loop ----------------------------------------------------------------------- */

void ocui_listen_init(ocui_listen *l, const ocui_player_ops *player, const ocui_listen_src *src) {
    memset(l, 0, sizeof *l);
    l->player = player;
    if (src) l->src = *src;
}

static void drop_player(ocui_listen *l) {
    if (l->playing && l->player) l->player->close(l->playing);
    l->playing = NULL;
    free(l->bytes);
    l->bytes = NULL;
}

/* The status line as it stands; 1 when that changed it. */
static int restate(ocui_listen *l, const char *fixed) {
    char s[sizeof l->status];
    if (fixed) {
        snprintf(s, sizeof s, "%s", fixed);
    } else if (!l->on) {
        snprintf(s, sizeof s, "%s", l->status[0] ? "Reading aloud: off" : "");
    } else {
        unsigned q = l->src.queued ? l->src.queued(l->src.ctx) : 0;
        if (q) snprintf(s, sizeof s, "Reading aloud: on, %u queued", q);
        else   snprintf(s, sizeof s, "Reading aloud: on");
    }
    if (!strcmp(s, l->status)) return 0;
    snprintf(l->status, sizeof l->status, "%s", s);
    return 1;
}

void ocui_listen_set(ocui_listen *l, uint64_t channel, int on) {
    drop_player(l);
    l->heard = 0;
    if (on && !channel) on = 0;
    if (l->src.listen) l->src.listen(l->src.ctx, on ? channel : 0, on);
    l->on = on;
    l->channel = on ? channel : 0;
    if (!on && !l->status[0]) snprintf(l->status, sizeof l->status, "Reading aloud: off");
    restate(l, NULL);
}

int ocui_listen_tick(ocui_listen *l, uint64_t sel) {
    if (!l->on) return 0;
    /* Only the conversation on screen is read: moving away stops it. */
    if (sel != l->channel) { ocui_listen_set(l, 0, 0); return 1; }
    if (l->playing) {
        if (!l->player->finished(l->playing)) return restate(l, NULL);
        drop_player(l);
        if (l->src.done) l->src.done(l->src.ctx);          /* on to the next message */
        l->heard = 1;
        return restate(l, NULL);
    }
    /* Heard is read: once everything that arrived has been spoken -- nothing
     * queued, fetching or waiting to play -- the conversation is caught up. */
    if (l->heard && !(l->src.queued && l->src.queued(l->src.ctx)) && !(l->src.busy && l->src.busy(l->src.ctx))) {
        l->heard = 0;
        if (l->src.unread && l->src.unread(l->src.ctx, l->channel) && l->src.mark_read)
            l->src.mark_read(l->src.ctx, l->channel);
    }
    uint8_t *mp4 = NULL;
    size_t len = 0;
    uint64_t id = l->src.take ? l->src.take(l->src.ctx, &mp4, &len) : 0;
    if (!id) return restate(l, NULL);
    l->bytes = mp4;
    l->playing = l->player ? l->player->open(mp4, len) : NULL;
    if (!l->playing) {
        /* Nothing here can play it: no audio device. Said, and off, rather than
         * dropping message after message unheard. */
        free(l->bytes);
        l->bytes = NULL;
        if (l->src.done) l->src.done(l->src.ctx);
        ocui_listen_set(l, 0, 0);
        restate(l, "No audio device: reading aloud is off");
        return 1;
    }
    l->player->play(l->playing);
    return restate(l, NULL);
}

const char *ocui_listen_status(const ocui_listen *l) { return l->status; }

void ocui_listen_drop(ocui_listen *l) {
    drop_player(l);
    l->on = 0;
}
