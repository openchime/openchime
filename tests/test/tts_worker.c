/* Tests for read-aloud rendering and the render worker (libs/openchimed/src/ocd/tts_render.c,
 * libs/openchimed/src/ocd/tts_worker.c; ARCH-111, READ-ALOUD.md §4), with a stub engine in place
 * of the voice model: a tone ten milliseconds long per character of a segment.
 * What they prove: a render is a valid audio-only Opus MP4 of the right length;
 * silent and failing segments; the worker renders in order, stores under the
 * handle's key, wakes the net loop through its eventfd, refuses when its queue is
 * full, opens the engine only when needed and closes it when idle. */
#include "check.h"
#include "testenv.h"
#include "ocm/mp4.h"
#include "ocd/tts_worker.h"
#include "ocd/heavy_budget.h"

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


/* ---- the stub engine ---- */

static int stub_opens, stub_closes;
/* The worker under test, and whether it said it was rendering each time the
 * stub was asked to speak. */
static ocd_tts_worker *stub_worker;
static int stub_says, stub_rendering_seen;

static void *stub_open(void *ctx, char *err, size_t errcap) {
    (void)ctx; (void)err; (void)errcap;
    stub_opens++;
    static int token;
    return &token;
}

static void stub_close(void *engine) {
    (void)engine;
    stub_closes++;
}

static int stub_say(void *engine, const char *segment, int voice, float **pcm, size_t *samples,
                    char *err, size_t errcap) {
    (void)engine;
    if (stub_worker) { stub_says++; stub_rendering_seen += ocd_tts_worker_rendering(stub_worker); }
    *pcm = NULL;
    *samples = 0;
    if (strstr(segment, "boom")) { snprintf(err, errcap, "the stub was told to fail"); return -1; }
    if (strstr(segment, "hush")) return 1;
    size_t n = strlen(segment) * 240;                     /* 10 ms a character at 24 kHz */
    *pcm = malloc(n * sizeof **pcm);
    if (!*pcm) return -1;
    double hz = voice == 0 ? 220.0 : 330.0;
    for (size_t i = 0; i < n; i++) (*pcm)[i] = (float)(0.5 * sin(2 * M_PI * hz * (double)i / 24000.0));
    *samples = n;
    return 0;
}

static const char *stub_voice_id(int v) { return v == 0 ? "stub-voice-m" : "stub-voice-f"; }
static const char *stub_voice_label(int v) { return v == 0 ? "Stub Low" : "Stub High"; }

static const ocd_tts_engine STUB = {
    .version = "stub-1", .lang = "en-US", .rate = 24000, .voices = 2, .ctx = NULL,
    .voice_id = stub_voice_id, .voice_label = stub_voice_label,
    .preview = "A stub reads this.",
    .open = stub_open, .close = stub_close, .say = stub_say,
};

/* ---- rendering ---- */

static void test_render(void) {
    void *eng = stub_open(NULL, NULL, 0);
    uint8_t *mp4 = NULL;
    size_t len = 0;
    uint32_t ms = 0;
    char err[256] = "";
    /* Two segments, 30 and 21 characters: 510 ms of tone. */
    const char *text = "The deploy logs look clean now. Ship it tonight.";
    CHECK(ocd_tts_render(&STUB, eng, text, 0, &mp4, &len, &ms, err, sizeof err) == OCD_TTS_OK);
    ocm_mp4_info info;
    CHECK(mp4 && ocm_mp4_parse(mp4, len, &info) == 0);
    if (mp4 && info.audio.present) {
        CHECK(!info.video.present && info.opus_channels == 1 && info.audio.timescale == 48000);
        /* Whole 20 ms packets: the tone rounded up, plus one of flush, less the pre-skip. */
        CHECK(ms >= 480 && ms <= 560);
        CHECK(info.duration_ms == ms);
        /* 24 kbit/s is about 3 KB a second; a tone is easy, so allow well under. */
        CHECK(len < 4000);
        ocm_mp4_info_free(&info);
    }
    free(mp4);

    CHECK(ocd_tts_render(&STUB, eng, "hush now.", 0, &mp4, &len, &ms, err, sizeof err) == OCD_TTS_NOTHING && !mp4);
    CHECK(ocd_tts_render(&STUB, eng, "", 0, &mp4, &len, &ms, err, sizeof err) == OCD_TTS_NOTHING && !mp4);
    err[0] = '\0';
    CHECK(ocd_tts_render(&STUB, eng, "fine. boom.", 1, &mp4, &len, &ms, err, sizeof err) == OCD_TTS_FAILED && !mp4 && err[0]);
    CHECK(ocd_tts_render(&STUB, eng, "fine.", 2, &mp4, &len, &ms, err, sizeof err) == OCD_TTS_FAILED);   /* no voice 2 */
    /* A segment with nothing to say among ones that do is simply left out. Short
     * sentences share a segment of up to 120 characters, so the silent one is kept
     * apart by the length of the sentence after it (120 characters with its stop). */
    char mixed[256];
    snprintf(mixed, sizeof mixed, "hush. %s.", "Then this sentence, which runs long enough that it cannot share a segment with the short one before it, not at all here");
    CHECK(strlen(mixed) == 6 + 120);
    CHECK(ocd_tts_render(&STUB, eng, mixed, 1, &mp4, &len, &ms, err, sizeof err) == OCD_TTS_OK && ms >= 1190 && ms <= 1260);
    free(mp4);
    stub_close(eng);
}

/* ---- the worker ---- */

static void test_worker(void) {
    char dir[512];
    CHECK(oc_test_mkdtemp("tts-worker", dir, sizeof dir) == 0);
    ocd_blobstore *bs = ocd_blobstore_open(dir, NULL);
    CHECK(bs != NULL);
    if (!bs) { oc_test_rmtree(dir); return; }
    stub_opens = stub_closes = 0;
    const uint64_t T = 1000000;                            /* the step's clock, in ms */

    ocd_tts_worker *w = ocd_tts_worker_new(&STUB, bs, 2, 100);
    CHECK(w != NULL);
    if (!w) { ocd_blobstore_close(bs); oc_test_rmtree(dir); return; }
    stub_worker = w;
    stub_says = stub_rendering_seen = 0;
    CHECK(!ocd_tts_worker_engine_open(w) && stub_opens == 0);   /* nothing loaded until needed */
    CHECK(ocd_tts_worker_step(w, T) == 0 && stub_opens == 0);

    /* In order, stored under the handle's key, readable back as the file. */
    uint8_t h1[32], h2[32], h3[32];
    memset(h1, 1, 32); memset(h2, 2, 32); memset(h3, 3, 32);
    CHECK(ocd_tts_worker_submit(w, 11, h1, 0, "First message here.") == 0);
    CHECK(ocd_tts_worker_submit(w, 12, h2, 1, "hush.") == 0);
    CHECK(ocd_tts_worker_step(w, T) == 2);
    /* Rendering while the engine spoke, and not once it was done. */
    CHECK(stub_says >= 2 && stub_rendering_seen == stub_says && !ocd_tts_worker_rendering(w));
    ocd_tts_result r;
    CHECK(ocd_tts_worker_next_result(w, &r) && r.req_id == 11 && r.status == OCD_TTS_OK);
    struct pollfd pfd = { ocd_tts_worker_eventfd(w), POLLIN, 0 };
    CHECK(poll(&pfd, 1, 0) == 1);                          /* the net loop would have been woken */
    uint64_t drain;
    CHECK(read(pfd.fd, &drain, sizeof drain) == sizeof drain && drain == 2);
    char want[OCD_TTS_KEY_MAX];
    ocd_tts_render_key(&STUB, h1, want, sizeof want);
    CHECK(strcmp(r.key, want) == 0 && strlen(r.key) == 81 && strncmp(r.key, "0101", 4) == 0);
    uint64_t size = 0;
    ocd_blob_reader *br = ocd_blob_get_begin(bs, r.key, &size);
    CHECK(br && size == r.bytes && r.duration_ms > 0);
    if (br) {
        uint8_t *buf = malloc(size);
        long got = buf ? ocd_blob_get_chunk(br, buf, size) : -1;
        ocm_mp4_info info;
        CHECK(got == (long)size && ocm_mp4_parse(buf, size, &info) == 0 && info.duration_ms == r.duration_ms);
        ocm_mp4_info_free(&info);
        free(buf);
        ocd_blob_get_close(br);
    }
    CHECK(ocd_tts_worker_next_result(w, &r) && r.req_id == 12 && r.status == OCD_TTS_NOTHING && r.key[0] == '\0');
    /* The same handle under another engine version is another key. */
    ocd_tts_engine other = STUB;
    other.version = "stub-2";
    char other_key[OCD_TTS_KEY_MAX];
    ocd_tts_render_key(&other, h1, other_key, sizeof other_key);
    CHECK(strcmp(other_key, want) != 0);

    /* A full queue refuses: two waiting, the next refused, and an unknown voice
     * is refused whatever the room. */
    CHECK(ocd_tts_worker_submit(w, 21, h1, 0, "First of them.") == 0);
    CHECK(ocd_tts_worker_submit(w, 22, h2, 0, "Waiting one.") == 0);
    CHECK(ocd_tts_worker_submit(w, 23, h3, 0, "No room.") == -1);
    CHECK(ocd_tts_worker_submit(w, 25, h3, 5, "No such voice.") == -1);
    CHECK(ocd_tts_worker_step(w, T) == 2);
    CHECK(ocd_tts_worker_submit(w, 23, h3, 0, "Room again.") == 0);
    CHECK(ocd_tts_worker_step(w, T) == 1);
    int order_ok = 1;
    for (uint64_t want_id = 21; want_id <= 23; want_id++)
        if (!ocd_tts_worker_next_result(w, &r) || r.req_id != want_id || r.status != OCD_TTS_OK) order_ok = 0;
    CHECK(order_ok);
    CHECK(stub_opens == 1);                                /* opened once for all of it */

    /* A failure is a result, with a reason. */
    CHECK(ocd_tts_worker_submit(w, 41, h2, 0, "boom.") == 0);
    CHECK(ocd_tts_worker_step(w, T) == 1);
    CHECK(ocd_tts_worker_next_result(w, &r) && r.req_id == 41 && r.status == OCD_TTS_FAILED && r.reason[0]);

    /* Idle: open until `idle_ms` has passed since the last render, closed then,
     * and opened again for the next. */
    CHECK(ocd_tts_worker_step(w, T + 99) == 0 && ocd_tts_worker_engine_open(w) && stub_closes == 0);
    CHECK(ocd_tts_worker_step(w, T + 100) == 1 && !ocd_tts_worker_engine_open(w) && stub_closes == 1);
    CHECK(ocd_tts_worker_submit(w, 42, h1, 0, "Again.") == 0);
    CHECK(ocd_tts_worker_step(w, T + 200) == 1 && stub_opens == 2);
    CHECK(ocd_tts_worker_next_result(w, &r) && r.req_id == 42 && r.status == OCD_TTS_OK);

    /* Stopping with renders still queued neither hangs nor leaks. */
    CHECK(ocd_tts_worker_submit(w, 51, h1, 0, "Queued at stop.") == 0);
    CHECK(ocd_tts_worker_submit(w, 52, h2, 0, "Dropped at stop.") == 0);
    ocd_tts_worker_stop(w);
    stub_worker = NULL;
    CHECK(stub_opens == stub_closes);                      /* the engine is closed at stop */

    char key[OCD_TTS_KEY_MAX];
    for (int i = 1; i <= 3; i++) {
        uint8_t h[32];
        memset(h, i, 32);
        ocd_tts_render_key(&STUB, h, key, sizeof key);
        ocd_blob_delete(bs, key);
    }
    ocd_blobstore_close(bs);
    oc_test_rmtree(dir);
}

/* The heavy budget (heavy_budget.h): a render whose memory is not free stays
 * queued, its asker told once; it renders when memory frees; a failed render
 * gives its memory back as a made one does. */
static void test_budget(void) {
    char dir[512];
    CHECK(oc_test_mkdtemp("tts-budget", dir, sizeof dir) == 0);
    ocd_blobstore *bs = ocd_blobstore_open(dir, NULL);
    ocd_heavy *hb = ocd_heavy_new(ocd_heavy_est_tts(strlen("Waiting for room.")) + 5);   /* less 10, it does not fit */
    CHECK(bs && hb);
    if (!bs || !hb) { ocd_heavy_free(hb); ocd_blobstore_close(bs); oc_test_rmtree(dir); return; }
    ocd_heavy_set_global(hb);
    ocd_tts_worker *w = ocd_tts_worker_new(&STUB, bs, 4, 100);
    ocd_heavy_ask other;
    CHECK(ocd_heavy_ask_for(hb, &other, OCD_HEAVY_EXPORT, 10) == 1);     /* an export holds some */
    uint8_t h1[32] = { 1 }, h2[32] = { 2 };
    CHECK(ocd_tts_worker_submit(w, 1, h1, 0, "Waiting for room.") == 0);
    CHECK(ocd_tts_worker_step(w, 1000) == 0);                             /* nothing rendered */
    ocd_tts_worker_step(w, 1001);
    ocd_tts_result r;
    int queued = 0, other_results = 0;
    while (ocd_tts_worker_next_result(w, &r)) { if (r.status == OCD_TTS_QUEUED && r.req_id == 1) queued++; else other_results++; }
    CHECK(queued == 1 && other_results == 0);                             /* told once */
    ocd_heavy_status st; ocd_heavy_status_get(hb, &st);
    CHECK(st.waiting[OCD_HEAVY_TTS] == 1);
    ocd_heavy_release(hb, &other);                                       /* the export is done */
    CHECK(ocd_tts_worker_step(w, 1002) >= 1);
    CHECK(ocd_tts_worker_next_result(w, &r) && r.req_id == 1 && r.status == OCD_TTS_OK);
    ocd_heavy_status_get(hb, &st);
    CHECK(st.held == 0 && st.waiting[OCD_HEAVY_TTS] == 0);
    /* A render that fails gives its memory back too. */
    CHECK(ocd_tts_worker_submit(w, 2, h2, 0, "This one goes boom.") == 0);
    CHECK(ocd_tts_worker_step(w, 1003) >= 1);
    CHECK(ocd_tts_worker_next_result(w, &r) && r.req_id == 2 && r.status == OCD_TTS_FAILED);
    ocd_heavy_status_get(hb, &st);
    CHECK(st.held == 0);
    ocd_tts_worker_stop(w);
    ocd_heavy_set_global(NULL);
    ocd_heavy_free(hb);
    ocd_blobstore_close(bs);
    oc_test_rmtree(dir);
}

int run_tts_worker_tests(void) {
    printf("test_tts_worker: render to audio-only Opus MP4, silent and failing segments, order, keys, eventfd, full queue, lazy open, idle close, stop, the heavy budget\n");
    test_render();
    test_worker();
    test_budget();
    return failures;
}
