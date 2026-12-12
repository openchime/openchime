/* The terminal client's voice input (libs/octui/src/ocui/dictate.h): push to
 * talk held by the talk key's repeats and let go when they stop, its words put
 * in at the composer's end; free talk on until turned off, each utterance sent
 * as it is said; both ended by another conversation; and the status line at
 * each step, what went wrong included. The microphone is synthetic speech
 * through the voice library's own segmenter; the recognizer, a stub. */
#include "check.h"
#include "ocui/dictate.h"
#include "ocvo/dictate.h"
#include "ocvo/segmenter.h"
#include "ocw/protocol.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- the microphone: what is said into it, a frame at a time ---------------------- */
static struct {
    ocui_dictate_out out;
    void            *ctx;
    uint8_t          mode;
    uint64_t         channel, root;
    ocvo_segmenter  *seg;
    int              err, opened, stopped;
} g_mic;

static void hand_on(void) {
    size_t n = 0;
    int16_t *pcm = ocvo_seg_take(g_mic.seg, &n);
    if (pcm && n) g_mic.out(g_mic.ctx, g_mic.mode, g_mic.channel, g_mic.root, pcm, n);
    free(pcm);
}
static void *m_start(ocui_dictate_out out, void *ctx, uint8_t mode, uint64_t ch, uint64_t root, uint32_t max_ms, int *err) {
    *err = g_mic.err;
    if (g_mic.err) return NULL;
    g_mic.out = out; g_mic.ctx = ctx; g_mic.mode = mode; g_mic.channel = ch; g_mic.root = root;
    g_mic.seg = ocvo_seg_new(mode == OCW_STT_MODE_PTT, (size_t)max_ms * (OCVO_SEG_RATE / 1000), 2);
    g_mic.opened++;
    return g_mic.seg;
}
static void m_stop(void *s, int send_rest) {
    (void)s;
    if (send_rest && ocvo_seg_finish(g_mic.seg)) hand_on();
    ocvo_seg_free(g_mic.seg);
    g_mic.seg = NULL;
    g_mic.stopped++;
}
static int m_speaking(void *s) { return ocvo_seg_speaking(s); }
static const ocui_mic_ops MIC = { m_start, m_stop, m_speaking };

/* `ms` into the microphone: voiced sound the detector takes for speech, or quiet. */
static void hear(int ms, int speech) {
    static double ph;
    static unsigned seed = 7;
    int16_t f[OCVO_SEG_FRAME];
    for (int left = ms; left > 0 && g_mic.seg; left -= 20) {
        for (int i = 0; i < OCVO_SEG_FRAME; i++) {
            seed = seed * 1103515245u + 12345u;
            double hiss = (double)((seed >> 8) & 0xFFFF) / 32768.0 - 1.0, x = 0;
            ph += 2 * 3.14159265358979 * 140.0 / OCVO_SEG_RATE;
            for (int h = 1; h <= 25; h++) x += sin(h * ph) / h;
            f[i] = (int16_t)(speech ? x * 6000 + hiss * 200 : hiss * 60);
        }
        if (ocvo_seg_push(g_mic.seg, f)) hand_on();
    }
}

/* --- the core: what was sent, and what the recognizer says ------------------------ */
static struct {
    int      offered, may_free, sent;
    uint8_t  mode;
    uint64_t channel, root;
    size_t   samples;
    char    *words;
    uint64_t words_channel;
    uint32_t answered, refused;
    uint16_t code;
} g_core;

static int      c_available(void *c) { (void)c; return g_core.offered; }
static int      c_may_free(void *c, uint64_t ch) { (void)c; (void)ch; return g_core.may_free; }
static uint32_t c_max(void *c) { (void)c; return 30000; }
static void     c_send(void *c, uint8_t mode, uint64_t ch, uint64_t root, const int16_t *pcm, size_t n) {
    (void)c; (void)pcm;
    g_core.sent++; g_core.mode = mode; g_core.channel = ch; g_core.root = root; g_core.samples = n;
}
static int      c_take(void *c, uint64_t ch, uint64_t root, char **w) {
    (void)c; (void)root;
    if (!g_core.words || ch != g_core.words_channel) return 0;
    *w = g_core.words; g_core.words = NULL;
    return 1;
}
static uint32_t c_answered(void *c) { (void)c; return g_core.answered; }
static uint32_t c_refused(void *c, uint16_t *code) { (void)c; *code = g_core.code; return g_core.refused; }

static void recognized(uint64_t ch, const char *text) {
    g_core.answered++; g_core.words_channel = ch; free(g_core.words); g_core.words = strdup(text);
}

static void fresh(ocui_dictate *d) {
    memset(&g_mic, 0, sizeof g_mic);
    free(g_core.words);
    memset(&g_core, 0, sizeof g_core);
    g_core.offered = g_core.may_free = 1;
    ocui_dictate_src src = { NULL, c_available, c_may_free, c_max, c_send, c_take, c_answered, c_refused };
    ocui_dictate_init(d, &MIC, &src);
}
static int line(const ocui_dictate *d, const char *s) { return !strcmp(ocui_dictate_status(d), s); }

static void test_push_to_talk(void) {
    ocui_dictate d;
    char *w = NULL, text[64] = "Dear all,";
    size_t len = strlen(text);
    fresh(&d);
    CHECK(line(&d, "") && ocui_dictate_tick(&d, 7, 0, 1000, &w) == 0 && !w);
    /* Held: the key, then, after the keyboard's delay, its repeats. */
    ocui_dictate_talk(&d, 7, 0, 1000);
    CHECK(g_mic.opened == 1 && line(&d, "Voice input: listening"));
    hear(400, 0); hear(800, 1);
    CHECK(ocui_dictate_tick(&d, 7, 0, 1000 + OCUI_TALK_FIRST_MS, &w) == 1 && line(&d, "Voice input: listening, hearing you"));
    for (int t = 2000; t < 3000; t += 50) { ocui_dictate_talk(&d, 7, 0, (uint64_t)t); ocui_dictate_tick(&d, 7, 0, (uint64_t)t + 40, &w); }
    CHECK(g_mic.opened == 1 && !g_mic.stopped && !g_core.sent);           /* one press, however often it repeats */
    /* Let go: what was said is sent, for here, and is being recognized. */
    ocui_dictate_tick(&d, 7, 0, 2950 + OCUI_TALK_REPEAT_MS, &w);
    CHECK(!g_mic.stopped);
    CHECK(ocui_dictate_tick(&d, 7, 0, 2951 + OCUI_TALK_REPEAT_MS, &w) == 1);
    CHECK(g_mic.stopped == 1 && g_core.sent == 1 && g_core.mode == OCW_STT_MODE_PTT && g_core.channel == 7 && g_core.samples > OCVO_SEG_RATE / 2);
    CHECK(line(&d, "Voice input: recognizing"));
    /* The words, into the composer at its end; the line empties. */
    recognized(7, "the build is green");
    CHECK(ocui_dictate_tick(&d, 7, 0, 4000, &w) == 1 && w && line(&d, ""));
    ocui_dictate_put(text, &len, sizeof text, w ? w : "");
    free(w); w = NULL;
    CHECK(!strcmp(text, "Dear all, the build is green") && len == strlen(text));
    /* Into a thread, its own; and words for another conversation wait for it. */
    ocui_dictate_talk(&d, 7, 55, 5000);
    hear(900, 1);
    ocui_dictate_tick(&d, 7, 55, 5001 + OCUI_TALK_FIRST_MS, &w);          /* a tap: held for the delay, no more */
    CHECK(g_core.sent == 2 && g_core.root == 55);
    recognized(7, "later");
    CHECK(ocui_dictate_tick(&d, 8, 0, 7000, &w) == 1 && !w);              /* "recognizing" went; nothing for here */
    CHECK(ocui_dictate_tick(&d, 7, 55, 7100, &w) == 1 && w && !strcmp(w, "later"));
    free(w); w = NULL;
    /* Nothing said: nothing sent. Moved away while held: dropped, not sent. */
    ocui_dictate_talk(&d, 7, 0, 8000); hear(400, 0); ocui_dictate_tick(&d, 7, 0, 9900, &w);
    ocui_dictate_talk(&d, 7, 0, 10000); hear(800, 1); ocui_dictate_tick(&d, 9, 0, 10100, &w);
    CHECK(g_core.sent == 2 && g_mic.opened == 4 && g_mic.stopped == 4 && line(&d, ""));
    ocui_dictate_drop(&d);
}

static void test_free_talk(void) {
    ocui_dictate d;
    char *w = NULL;
    fresh(&d);
    ocui_dictate_free(&d, 7, 0);
    CHECK(line(&d, "Free talk: on, each thing you say is posted"));
    /* Two things said, a pause after each: two sent, with no key held. */
    for (int k = 0; k < 2; k++) { hear(300, 0); hear(900, 1); hear(1000, 0); ocui_dictate_tick(&d, 7, 0, 60000u + (uint64_t)k, &w); }
    CHECK(g_core.sent == 2 && g_core.mode == OCW_STT_MODE_FREE && !g_mic.stopped && !w);
    /* Off: what was being said goes, and it says so once that is recognized. */
    hear(900, 1);
    ocui_dictate_free(&d, 7, 0);
    CHECK(g_core.sent == 3 && g_mic.stopped == 1 && line(&d, "Free talk: off"));
    g_core.answered = 3;
    /* The talk key while it is on takes over; leaving the conversation ends it. */
    ocui_dictate_free(&d, 7, 0);
    ocui_dictate_talk(&d, 7, 0, 70000);
    CHECK(g_mic.stopped == 2 && g_mic.opened == 3 && d.mode == OCW_STT_MODE_PTT);
    ocui_dictate_drop(&d);
    ocui_dictate_free(&d, 7, 0);
    CHECK(ocui_dictate_tick(&d, 8, 0, 80000, &w) == 1 && g_mic.stopped == 4 && line(&d, "Free talk: off"));
    /* Nowhere it may post: said, the microphone left alone. */
    g_core.may_free = 0;
    ocui_dictate_free(&d, 9, 0);
    CHECK(g_mic.opened == 4 && line(&d, "You cannot post here, so there is no free talk."));
    ocui_dictate_drop(&d);
}

static void test_what_goes_wrong(void) {
    ocui_dictate d;
    char *w = NULL;
    /* No recognizer on the daemon. */
    fresh(&d);
    g_core.offered = 0;
    ocui_dictate_talk(&d, 7, 0, 1000);
    CHECK(!g_mic.opened && line(&d, "Voice input isn't available on this workspace."));
    d.status[0] = '\0';
    ocui_dictate_free(&d, 7, 0);
    CHECK(!g_mic.opened && line(&d, "Voice input isn't available on this workspace."));
    /* No microphone, one blocked, one in use: each said, and it stays said. */
    static const struct { int err; const char *say; } E[] = {
        { OCVO_DICTATE_NODEVICE, "No microphone was found." }, { OCVO_DICTATE_BUSY, "The microphone is in use." },
        { OCVO_DICTATE_DENIED, "The system does not let this program use the microphone." },
        { OCVO_DICTATE_FAILED, "The microphone could not be opened." } };
    for (size_t i = 0; i < sizeof E / sizeof E[0]; i++) {
        fresh(&d);
        g_mic.err = E[i].err;
        ocui_dictate_talk(&d, 7, 0, 1000);
        ocui_dictate_tick(&d, 7, 0, 9000, &w);
        CHECK(line(&d, E[i].say));
    }
    /* Refused by the daemon: why, once; then the next press starts clean. */
    fresh(&d);
    ocui_dictate_talk(&d, 7, 0, 1000); hear(900, 1); ocui_dictate_tick(&d, 7, 0, 3000, &w);
    g_core.refused = 1; g_core.code = OCW_ERR_STT_UNAVAILABLE; g_core.answered = 1;
    CHECK(ocui_dictate_tick(&d, 7, 0, 3100, &w) == 1 && line(&d, "Voice input is unavailable right now."));
    ocui_dictate_talk(&d, 7, 0, 4000);
    CHECK(line(&d, "Voice input: listening"));
    ocui_dictate_drop(&d);
    CHECK(g_mic.stopped == 2 && line(&d, ""));
    /* Words that do not fit are cut where a character ends. */
    char small[12] = "ab ";
    size_t len = 3;
    ocui_dictate_put(small, &len, sizeof small, "h\xC3\xA9llo w\xC3\xA9");
    CHECK(len <= 11 && !strcmp(small, "ab h\xC3\xA9llo w"));
}

int run_tui_dictate_tests(void) {
    printf("test_tui_dictate: the terminal client's voice input -- push to talk held by the key's repeats, its words "
           "at the composer's end, free talk until turned off, both ended by leaving, the status line, and each "
           "thing that can go wrong said\n");
    test_push_to_talk();
    test_free_talk();
    test_what_goes_wrong();
    free(g_core.words);
    g_core.words = NULL;
    return failures;
}
