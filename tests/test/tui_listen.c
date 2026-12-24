/* The terminal client's read-aloud loop (libs/octui/src/ocui/listen.h): turned
 * on for the conversation on screen, each message's speech played end to end
 * and the queue moved on, the status line at each step, stopped by moving
 * away, the conversation marked read once caught up, and "No audio device"
 * when nothing can play. A fake core and a fake player stand in for the
 * connection and the audio device. */
#include "check.h"
#include "ocui/listen.h"

#include <stdlib.h>
#include <string.h>

/* --- the fake core: a queue of message ids, each with speech ready in turn ---- */
static struct {
    uint64_t listening;         /* the channel the core was told, 0 off */
    int      listen_calls;
    int      done_calls;
    uint64_t marked;            /* the channel marked read */
    uint64_t queue[8];          /* message ids waiting, in order */
    int      nq;
    int      unread;
} g_core;

static void     f_listen(void *c, uint64_t ch, int on) { (void)c; g_core.listening = on ? ch : 0; g_core.listen_calls++; }
static void     f_done(void *c) { (void)c; g_core.done_calls++; }
static void     f_mark(void *c, uint64_t ch) { (void)c; g_core.marked = ch; g_core.unread = 0; }
static unsigned f_queued(void *c) { (void)c; return (unsigned)g_core.nq; }
static int      f_busy(void *c) { (void)c; return 0; }
static uint64_t f_take(void *c, uint8_t **mp4, size_t *len) {
    (void)c;
    if (!g_core.listening || !g_core.nq) return 0;
    uint64_t id = g_core.queue[0];
    memmove(g_core.queue, g_core.queue + 1, (size_t)(--g_core.nq) * sizeof g_core.queue[0]);
    *mp4 = malloc(4); memcpy(*mp4, "mp4", 4); *len = 4;
    return id;
}
static int      f_unread(void *c, uint64_t ch) { (void)c; (void)ch; return g_core.unread; }

/* --- the fake player: it ends when the test says so ---------------------------- */
static struct { int opened, played, closed, can_open, ended; } g_pl;
static int g_token;
static void *p_open(const uint8_t *mp4, size_t len) {
    (void)mp4; (void)len;
    if (!g_pl.can_open) return NULL;
    g_pl.opened++; g_pl.ended = 0;
    return &g_token;
}
static void p_play(void *p) { (void)p; g_pl.played++; }
static int  p_finished(void *p) { (void)p; return g_pl.ended; }
static void p_close(void *p) { (void)p; g_pl.closed++; }
static const ocui_player_ops FAKE_PLAYER = { p_open, p_play, p_finished, p_close };

static void fresh(ocui_listen *l) {
    memset(&g_core, 0, sizeof g_core);
    memset(&g_pl, 0, sizeof g_pl);
    g_pl.can_open = 1;
    ocui_listen_src src = { NULL, f_listen, f_done, f_mark, f_queued, f_busy, f_take, f_unread };
    ocui_listen_init(l, &FAKE_PLAYER, &src);
}

static void test_tui_listen(void) {
    ocui_listen l;
    fresh(&l);
    CHECK(!strcmp(ocui_listen_status(&l), ""));                 /* nothing to say before it was used */

    /* On for channel 7: the core is told, the line says so. */
    ocui_listen_set(&l, 7, 1);
    CHECK(g_core.listening == 7 && !strcmp(ocui_listen_status(&l), "Reading aloud: on"));

    /* Three messages arrive: the first plays, two wait. */
    g_core.queue[0] = 101; g_core.queue[1] = 102; g_core.queue[2] = 103; g_core.nq = 3; g_core.unread = 1;
    CHECK(ocui_listen_tick(&l, 7) == 1);
    CHECK(g_pl.opened == 1 && g_pl.played == 1);
    CHECK(!strcmp(ocui_listen_status(&l), "Reading aloud: on, 2 queued"));
    ocui_listen_tick(&l, 7);                                    /* still playing: nothing new */
    CHECK(g_pl.opened == 1 && g_core.done_calls == 0);

    /* Each one ends: the core moves on, the next plays, end to end. */
    for (int k = 0; k < 3; k++) {
        g_pl.ended = 1;
        ocui_listen_tick(&l, 7);                                /* ended: done, closed */
        CHECK(g_core.done_calls == k + 1 && g_pl.closed == k + 1);
        ocui_listen_tick(&l, 7);                                /* the next taken, if any */
    }
    CHECK(g_pl.opened == 3 && g_core.nq == 0);
    CHECK(!strcmp(ocui_listen_status(&l), "Reading aloud: on"));
    /* All heard: the conversation is caught up, and marked read. */
    CHECK(g_core.marked == 7 && g_core.unread == 0);

    /* Moving to another conversation stops it, and says so. */
    g_core.queue[0] = 104; g_core.nq = 1;
    CHECK(ocui_listen_tick(&l, 8) == 1);
    CHECK(!l.on && g_core.listening == 0 && !strcmp(ocui_listen_status(&l), "Reading aloud: off"));
    ocui_listen_tick(&l, 8);
    CHECK(g_pl.opened == 3);                                    /* nothing more played */

    /* On again, and off by the same key, mid-message: the player let go. */
    ocui_listen_set(&l, 8, 1);
    ocui_listen_tick(&l, 8);
    CHECK(g_pl.opened == 4);
    ocui_listen_set(&l, 0, 0);
    CHECK(g_pl.closed == 4 && g_core.listening == 0 && !strcmp(ocui_listen_status(&l), "Reading aloud: off"));
    ocui_listen_drop(&l);

    /* No audio device: nothing opens; said, and off, the message let go. */
    fresh(&l);
    g_pl.can_open = 0;
    ocui_listen_set(&l, 7, 1);
    g_core.queue[0] = 201; g_core.queue[1] = 202; g_core.nq = 2;
    CHECK(ocui_listen_tick(&l, 7) == 1);
    CHECK(!l.on && g_core.listening == 0 && g_core.done_calls == 1);
    CHECK(strstr(ocui_listen_status(&l), "No audio device") != NULL);
    ocui_listen_drop(&l);
}

int run_tui_listen_tests(void) {
    printf("test_tui_listen: the terminal client's read-aloud -- on for the conversation on screen, played end to end "
           "and moved on, the status line, stopped by moving away or the key, marked read once heard, "
           "\"No audio device\"\n");
    test_tui_listen();
    return failures;
}
