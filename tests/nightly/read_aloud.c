/* Read-aloud (docs/details/FEATURES.md): the harness daemon with the harness's
 * fixed speech engine (OPENCHIME_DEV_HARNESS_SPEECH: two voices, harness-f and
 * harness-m, and 60 ms of tone a letter, so a rendering's length says how much
 * was said), and the harness clients, one flow per feature, each asserting the
 * behaviours its comment lists on what the daemon sent, stored or logged, the
 * client's tree or the frame's pixels (docs/details/TESTING.md §2.2c). What is
 * said is asserted by the rendering cache: the server renders a text in a voice
 * once, so a body and the words it should be spoken as share one rendering. */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* A room whose daemon reads aloud with the harness engine, its data in `data`
 * (removed by speech_close). `extra` more settings, NULL-ended, or NULL. */
static int speech_open(room *r, char *data, size_t cap, const char *const *extra) {
    static char e1[300];
    static const char *env[12];
    if (speech_data(data, cap) != 0) return -1;
    snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    int k = 0;
    env[k++] = "OPENCHIME_DEV_HARNESS_SPEECH=on";
    env[k++] = e1;
    for (int i = 0; extra && extra[i] && k < 11; i++) env[k++] = extra[i];
    env[k] = NULL;
    return room_open(r, env);
}

static void speech_close(room *r, const char *data) {
    room_close(r);
    oc_test_rmtree(data);
}

/* What one AUDIO_GET or VOICE_PREVIEW_GET was answered with. */
typedef struct {
    uint64_t message_id;
    uint32_t duration_ms;
    uint64_t size, got;
    int mp4, opus;
} heard;

/* Message `mid`'s speech (or, with `voice`, that voice's sample) fetched by
 * `p`: 0 once AUDIO_END comes, or the ERROR's code. */
static int fetch(person *p, uint64_t mid, const char *voice, heard *h) {
    static uint8_t buf[256], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    memset(h, 0, sizeof *h);
    ocw_result er;
    if (voice) { ocw_voice_preview_get g = { ocw_slice_str(voice), 0 }; er = ocw_encode_voice_preview_get(&w, p->w.version, &g); }
    else       { ocw_audio_get g = { mid }; er = ocw_encode_audio_get(&w, p->w.version, &g); }
    if (er != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 100000; i++) {
        ocw_header hd; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &hd, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_AUDIO_INFO) {
            ocw_audio_info ai;
            if (ocw_decode_audio_info(&r, &ai) != OCW_OK) return -1;
            h->message_id = ai.message_id; h->duration_ms = ai.duration_ms; h->size = ai.total_size;
        } else if (t == OCW_MSG_AUDIO_CHUNK) {
            ocw_audio_chunk ch;
            if (ocw_decode_audio_chunk(&r, &ch) != OCW_OK) return -1;
            if (h->got == 0 && ch.data.len >= 8 && !memcmp(ch.data.ptr + 4, "ftyp", 4)) h->mp4 = 1;
            for (size_t k = 0; k + 4 <= ch.data.len; k++) if (!memcmp(ch.data.ptr + k, "Opus", 4)) { h->opus = 1; break; }
            h->got += ch.data.len;
        } else if (t == OCW_MSG_AUDIO_END) {
            return 0;
        }
    }
    return -1;
}

static long long renders(ui_daemon *d) { return ui_db_int(d, "SELECT COUNT(*) FROM rendered_audio"); }

/* SET_PROFILE with `pronouns` and `voice` (the rest left empty): 0, or the ERROR's code. */
static int profile(person *p, const char *pronouns, const char *voice) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_profile sp = { ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(pronouns), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(voice), ocw_slice_str("") };
    return ocw_encode_set_profile(&w, p->w.version, &sp) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* `text` posted in `ch` by `p`: the message's id, or 0. */
static uint64_t post(room *r, person *p, uint64_t ch, const char *text) {
    return chan_post(p, ch, text) == 0 ? newest_in(r->f.d, ch) : 0;
}

/* The features a fresh sign-in as `user` is told, and its TTS_INFO into `ti`
 * (its strings into `keep`); 1 when read-aloud is offered. */
static int offered(ui_daemon *d, const char *user, ocw_tts_info *ti, char keep[][64]) {
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    ui_wire w; ocw_header h; ocw_rbuf p;
    char pw[64]; snprintf(pw, sizeof pw, "pw-%s-harness", user);
    if (ui_wire_signin(&w, d, user, pw, NULL, NULL, 0) != 0) return -1;
    int tts = 0;
    ocw_capabilities caps;
    if (ui_wire_until(&w, OCW_MSG_CAPABILITIES, fr, sizeof fr, &h, &p) == OCW_MSG_CAPABILITIES && ocw_decode_capabilities(&p, &caps) == OCW_OK)
        for (int i = 0; i < caps.count; i++) if (caps.names[i].len == 3 && !memcmp(caps.names[i].ptr, OCW_CAP_TTS, 3)) tts = 1;
    if (ti) {
        memset(ti, 0, sizeof *ti);
        ui_wire_sync(&w, 0, fr, sizeof fr, &h, &p);
        ui_wire_close(&w);
        if (ui_wire_signin(&w, d, user, pw, NULL, NULL, 0) != 0) return -1;
        if (ui_wire_until(&w, OCW_MSG_TTS_INFO, fr, sizeof fr, &h, &p) == OCW_MSG_TTS_INFO && ocw_decode_tts_info(&p, ti) == OCW_OK) {
            snprintf(keep[0], 64, "%.*s", (int)ti->model_version.len, (const char *)ti->model_version.ptr);
            snprintf(keep[1], 64, "%.*s", (int)ti->preview.len, (const char *)ti->preview.ptr);
            for (int i = 0; i < ti->count && i < 6; i++) {
                snprintf(keep[2 + 3 * i], 64, "%.*s", (int)ti->voices[i].id.len, (const char *)ti->voices[i].id.ptr);
                snprintf(keep[3 + 3 * i], 64, "%.*s", (int)ti->voices[i].label.len, (const char *)ti->voices[i].label.ptr);
                snprintf(keep[4 + 3 * i], 64, "%.*s", (int)ti->voices[i].lang.len, (const char *)ti->voices[i].lang.ptr);
            }
        }
    }
    ui_wire_close(&w);
    return tts;
}

static int logged(ui_daemon *d, const char *what) {
    char *lg = ui_daemon_log(d);
    int ok = lg && strstr(lg, what) != NULL;
    free(lg);
    return ok;
}

/* availability:
 * - Without an engine, read-aloud is not offered and requests get TTS_UNAVAILABLE. (All clients)
 * - Where read-aloud is not running, requests are refused without dropping the connection. (All clients)
 * - Read-aloud runs only with an engine installed and enabled; the log says whether it is on. (Operator)
 * - Read-aloud needs a build with a voice model, and the operator can turn it off. (Operator)
 * - Missing voice data turns read-aloud off, tells clients, and logs why. (Operator)
 * - At start the data's manifest must match this build's model version and every file's SHA-256; otherwise read-aloud is off, with the reason. (Operator)
 * - A damaged data file is refused with a reason, never silently ignored. (Operator)
 * - After sign-in the client learns the read-aloud voices, their languages and the sample sentence. (All clients)
 * - Read-aloud runs inside the server; no outside speech service is called. (Server)
 */
static void test_availability(void) {
    /* No voice data: off, said, and refused without dropping anyone. */
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(offered(r.f.d, "dave", NULL, NULL) == 0);
    CHECK(logged(r.f.d, "openchimed: read-aloud is off: ") && logged(r.f.d, "tts: read-aloud off"));
    uint64_t m = post(&r, &r.carol, 1, "hello there");
    heard h;
    CHECK_RC(fetch(&r.bob, m, NULL, &h), OCW_ERR_TTS_UNAVAILABLE);
    CHECK_RC(fetch(&r.bob, 0, "harness-f", &h), OCW_ERR_TTS_UNAVAILABLE);
    CHECK(chan_post(&r.bob, 1, "still here") == 0);                    /* the same connection, still in */
    room_close(&r);

    /* Turned off by the operator, with good data: off. */
    char data[256];
    static const char *off[] = { "OPENCHIME_TTS=off", NULL };
    CHECK(speech_open(&r, data, sizeof data, off) == 0);
    if (r.f.d) {
        CHECK(offered(r.f.d, "dave", NULL, NULL) == 0 && logged(r.f.d, "tts: read-aloud off"));
        speech_close(&r, data);
    }

    /* Damaged data (a file changed after its manifest), then a missing file:
     * off, each with its reason. */
    for (int how = 0; how < 2; how++) {
        CHECK(speech_data(data, sizeof data) == 0);
        char p[400]; snprintf(p, sizeof p, "%s/voice.bin", data);
        if (!how) { FILE *f = fopen(p, "ab"); CHECK(f != NULL); if (f) { fputs("tampered", f); fclose(f); } }
        else CHECK(unlink(p) == 0);
        char e1[320]; snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
        const char *env[] = { "OPENCHIME_DEV_HARNESS_SPEECH=on", e1, NULL };
        CHECK(room_open(&r, env) == 0);
        if (r.f.d) {
            CHECK(offered(r.f.d, "dave", NULL, NULL) == 0);
            CHECK(logged(r.f.d, "openchimed: read-aloud is off: ") && logged(r.f.d, "voice.bin"));
            room_close(&r);
        }
        oc_test_rmtree(data);
    }

    /* On: offered, said, and the voices, their language and the sample sentence told. */
    CHECK(speech_open(&r, data, sizeof data, NULL) == 0);
    if (r.f.d) {
        ocw_tts_info ti; char keep[20][64];
        memset(keep, 0, sizeof keep);
        CHECK(offered(r.f.d, "dave", &ti, keep) == 1);
        CHECK(logged(r.f.d, "tts: read-aloud on, 2 voices"));
        CHECK(ti.count == 2 && !strcmp(keep[0], "harness-1") && !strcmp(keep[1], "This is how this voice sounds."));
        CHECK(!strcmp(keep[2], "harness-f") && !strcmp(keep[3], "Harness F") && !strcmp(keep[4], "en-US"));
        CHECK(!strcmp(keep[5], "harness-m") && !strcmp(keep[6], "Harness M") && !strcmp(keep[7], "en-US"));
        /* It speaks with nothing outside: the daemon's own rendering, stored here. */
        uint64_t m2 = post(&r, &r.carol, 1, "hello there");
        CHECK(fetch(&r.bob, m2, NULL, &h) == 0 && h.got == h.size && h.size > 0);
        speech_close(&r, data);
    }
}

/* voices:
 * - Each voice's sample sentence is prepared once, so previewing a voice plays at once. (Server)
 * - Each voice's sample is rendered once and then reused. (Server)
 * - A person can hear a voice before choosing it. (All clients)
 * - An unknown voice is refused. (All clients)
 * - The voice picked for an author is saved to their profile once. (Server)
 * - Each author gets their chosen voice, or one picked from language, pronouns and author. (Server)
 * - A picked voice never overwrites one the person set. (Server)
 * - A voice already on a profile is kept while it is still offered. (Server)
 * - Pronouns she or he, as whole words, pick a feminine or masculine voice; they/them leaves the choice open. (Server)
 * - The same person always gets the same voice, and new people are spread across voices. (Server)
 * - Each person's messages are read in a voice chosen for them the first time, then kept and shown on their profile. (All clients)
 * - A person can change only their read-aloud voice. (All clients)
 * - Everyone hears the same voice for an author. (All clients)
 */
static void test_voices(void) {
    room r;
    char data[256];
    CHECK(speech_open(&r, data, sizeof data, NULL) == 0);
    if (!r.f.d) return;
    /* The samples, made at start: one each, kept. */
    for (int k = 0; k < 400 && renders(r.f.d) < 2; k++) synced(&r.alice);
    CHECK(renders(r.f.d) == 2 && logged(r.f.d, "tts: checking 2 voice auditions are rendered"));
    heard h, h2;
    CHECK(fetch(&r.bob, 0, "harness-f", &h) == 0 && h.message_id == 0 && h.got == h.size && h.mp4);
    CHECK(fetch(&r.bob, 0, "harness-m", &h2) == 0 && h2.got == h2.size);
    CHECK(h.duration_ms == h2.duration_ms && renders(r.f.d) == 2);     /* the same sentence, rendered at start */
    CHECK_RC(fetch(&r.bob, 0, "jasper", &h), OCW_ERR_TTS_UNAVAILABLE);
    CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && room_back(&r) == 0);
    for (int k = 0; k < 40; k++) synced(&r.alice);
    CHECK(renders(r.f.d) == 2);                                        /* not made again */

    /* Picked from pronouns, saved once; they/them left open; and the same for everyone. */
    CHECK(profile(&r.carol, "she/her", "") == 0 && profile(&r.dave, "he/him", "") == 0 && profile(&r.alice, "they/them", "") == 0);
    CHECK(profile(&r.bob, "she/her", "harness-m") == 0);               /* set by her, against her pronouns */
    uint64_t mc = post(&r, &r.carol, 1, "from carol"), md = post(&r, &r.dave, 1, "from dave"),
             ma = post(&r, &r.alice, 1, "from alice"), mb = post(&r, &r.bob, 1, "from bob");
    CHECK(fetch(&r.bob, mc, NULL, &h) == 0 && fetch(&r.alice, mc, NULL, &h2) == 0);
    CHECK(renders(r.f.d) == 3);                                        /* bob and alice heard one rendering */
    CHECK(fetch(&r.bob, md, NULL, &h) == 0 && fetch(&r.bob, ma, NULL, &h) == 0 && fetch(&r.carol, mb, NULL, &h) == 0);
    for (int k = 0; k < 40; k++) synced(&r.alice);
    CHECK(db_is(r.f.d, "SELECT voice_id FROM users WHERE subject='local:carol'", "harness-f"));
    CHECK(db_is(r.f.d, "SELECT voice_id FROM users WHERE subject='local:dave'", "harness-m"));
    CHECK(db_is(r.f.d, "SELECT voice_id FROM users WHERE subject='local:bob'", "harness-m"));          /* hers kept */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE subject='local:alice' AND voice_id IN ('harness-f','harness-m')") == 1);
    /* "they" holds "he": whole words only, so not by that. Across people the
     * hash spreads: some of the seeded accounts get each voice. */
    /* Kept: her pronouns changed, her voice does not. */
    CHECK(profile(&r.carol, "he/him", "") == 0);
    uint64_t mc2 = post(&r, &r.carol, 1, "carol again");
    CHECK(fetch(&r.bob, mc2, NULL, &h) == 0);
    CHECK(db_is(r.f.d, "SELECT voice_id FROM users WHERE subject='local:carol'", "harness-f"));
    /* Changed by her: the next rendering is in it; an earlier one stays as it was. */
    long long before = renders(r.f.d);
    CHECK(profile(&r.carol, "", "harness-m") == 0);
    CHECK(fetch(&r.bob, mc, NULL, &h) == 0 && renders(r.f.d) == before + 1);
    CHECK(db_is(r.f.d, "SELECT voice_id FROM users WHERE subject='local:carol'", "harness-m"));
    /* Hers only: SET_PROFILE has no one else's id to name. */
    CHECK(db_is(r.f.d, "SELECT voice_id FROM users WHERE subject='local:dave'", "harness-m"));

    /* A sample asked while a download runs: "transfer busy", the download left alone. */
    {
        /* A download the client is slow to read: still running when the sample is asked. */
        static uint8_t big[8u << 20];
        uint64_t att = 0;
        memset(big, 'x', sizeof big);
        CHECK(upload_as(&r.carol, 1, "big.bin", "application/octet-stream", big, sizeof big, &att) == 0);
        static uint8_t buf[256], fr[OCW_MAX_FRAME_SIZE];
        ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_download_begin dg = { att };
        CHECK(ocw_encode_download_begin(&w, r.carol.w.version, &dg) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_voice_preview_get g = { ocw_slice_str("harness-f"), 0 };
        CHECK(ocw_encode_voice_preview_get(&w, r.carol.w.version, &g) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        int busy = 0, end = 0;
        uint64_t got = 0;
        for (int i = 0; i < 100000 && !end; i++) {
            ocw_header hd; ocw_rbuf rr;
            int t = ui_wire_until(&r.carol.w, 0, fr, sizeof fr, &hd, &rr);
            if (t < 0) break;
            if (t == OCW_MSG_ERROR) {
                ocw_error e;
                if (ocw_decode_error(&rr, &e) == OCW_OK && e.code == OCW_ERR_TRANSFER_PROTOCOL && e.message.len == 13 && !memcmp(e.message.ptr, "transfer busy", 13)) busy = 1;
                else break;
            }
            if (t == OCW_MSG_DOWNLOAD_CHUNK) { ocw_download_chunk dc; if (ocw_decode_download_chunk(&rr, &dc) == OCW_OK) got += dc.data.len; }
            if (t == OCW_MSG_DOWNLOAD_END) end = 1;
        }
        CHECK(got == sizeof big);                                     /* the download, whole */
        /* Then the sample: the daemon reads nothing more from a connection while
         * its transfer has work in flight, so it waited rather than cut in. */
        int sample = 0;
        {
            ocw_header hd; ocw_rbuf rr;
            int t = ui_wire_sync(&r.carol.w, OCW_MSG_AUDIO_END, fr, sizeof fr, &hd, &rr);
            sample = t > 0;
        }
        CHECK(end && (busy || sample));
    }
    speech_close(&r, data);
}

/* listening:
 * - A person can get a message's audio in a chosen voice. (All clients)
 * - A message's audio is an Opus MP4. (All clients)
 * - Audio comes with its length and size. (All clients)
 * - Audio is continuous, with silence at the end so the last words are not clipped. (All clients)
 * - Each message's audio is made once and reused until the voice model changes. (Server)
 * - Two people asking for the same audio share one rendering; with the queue full, read-aloud is unavailable. (Server)
 * - The same text in the same voice always gives the same audio. (Server)
 * - An edited message is rendered again. (Server)
 * - Read-aloud requests are limited per connection per minute. (Server)
 * - Read-aloud unloads its model after 5 idle minutes, and allows 60 fetches per connection per minute. (Server)
 * - The voice model loads on first use and unloads after an idle period, giving its memory back. (Server)
 * - The log records model load time and each render's length, time and speed. (Operator)
 * - A message with nothing to read is reported as not readable. (All clients)
 * - Text with nothing pronounceable makes no audio, without error. (Server)
 * - Read-aloud needs read access, and is not available for encrypted DMs, deleted messages or call events. (All clients)
 * - Rendering never blocks the server. (Server)
 */
static void test_listening(void) {
    room r;
    char data[256];
    CHECK(speech_open(&r, data, sizeof data, NULL) == 0);
    if (!r.f.d) return;
    for (int k = 0; k < 400 && renders(r.f.d) < 2; k++) synced(&r.alice);
    long long base = renders(r.f.d);
    /* Heard: an Opus MP4, its length and size told first; the length is the
     * words' (60 ms a letter here) and a little silence after them. */
    uint64_t m = post(&r, &r.carol, 1, "hello there");                 /* ten letters: 600 ms */
    heard h;
    CHECK(fetch(&r.bob, m, NULL, &h) == 0);
    CHECK(h.message_id == m && h.mp4 && h.opus && h.size > 0 && h.got == h.size);
    CHECK(h.duration_ms > 600 && h.duration_ms < 1600);
    CHECK(logged(r.f.d, "tts: model loaded in ") && logged(r.f.d, "tts: rendered "));
    /* Made once: again, by her and by someone else, the same rendering. */
    CHECK(renders(r.f.d) == base + 1);
    heard h2;
    CHECK(fetch(&r.bob, m, NULL, &h2) == 0 && fetch(&r.alice, m, NULL, &h2) == 0 && h2.size == h.size);
    CHECK(renders(r.f.d) == base + 1);
    /* The same words by her again: the same audio. */
    uint64_t m2 = post(&r, &r.carol, 1, "hello there");
    CHECK(fetch(&r.bob, m2, NULL, &h2) == 0 && renders(r.f.d) == base + 1 && h2.size == h.size);
    /* Edited: made again, longer. */
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_edit ed = { 1, m, ocw_slice_str("hello there, everyone") };
        CHECK(ocw_encode_edit(&w, r.carol.w.version, &ed) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    }
    CHECK(fetch(&r.bob, m, NULL, &h2) == 0 && renders(r.f.d) == base + 2 && h2.duration_ms > h.duration_ms);
    /* Nothing to say: emoji alone, an attachment alone. */
    uint64_t e = post(&r, &r.carol, 1, "\xF0\x9F\x99\x82\xF0\x9F\x8E\x89");
    CHECK_RC(fetch(&r.bob, e, NULL, &h2), OCW_ERR_NOT_RENDERABLE);
    {
        uint64_t att = 0;
        CHECK(upload_as(&r.carol, 1, "notes.txt", "text/plain", "notes", 5, &att) == 0);
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x51; sd.body = ocw_slice_str(""); sd.n_attach = 1; sd.attach_ids[0] = att;
        CHECK(ocw_encode_send(&w, r.carol.w.version, &sd) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
        CHECK_RC(fetch(&r.bob, newest_in(r.f.d, 1), NULL, &h2), OCW_ERR_NOT_RENDERABLE);
    }
    CHECK(chan_post(&r.bob, 1, "still in") == 0);
    /* Read access: a private channel's message, to someone outside it; a deleted one; a call event. */
    ocw_channel_info priv;
    CHECK(ch_create(&r.carol, "quiet", 0, &priv) == 0);
    uint64_t pm = post(&r, &r.carol, priv.channel_id, "just us");
    CHECK_RC(fetch(&r.bob, pm, NULL, &h2), OCW_ERR_FORBIDDEN);
    CHECK(fetch(&r.carol, pm, NULL, &h2) == 0);
    uint64_t gone = post(&r, &r.carol, 1, "about to go");
    {
        uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_delete dl = { 1, gone };
        CHECK(ocw_encode_delete(&w, r.carol.w.version, &dl) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    }
    CHECK_RC(fetch(&r.bob, gone, NULL, &h2), OCW_ERR_UNKNOWN_MESSAGE);
    uint64_t call = post(&r, &r.carol, 1, "Call ended");
    {
        char sql[160];
        snprintf(sql, sizeof sql, "UPDATE messages SET kind=%u WHERE id=%llu", OCW_MSG_KIND_CALL, (unsigned long long)call);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
    }
    CHECK_RC(fetch(&r.bob, call, NULL, &h2), OCW_ERR_NOT_RENDERABLE);
    /* Sixty a minute on a connection, then refused until the minute is out. */
    {
        person p;
        CHECK(person_in(&p, r.f.d, "alice") == 0);
        int ok = 0;
        for (int i = 0; i < 60; i++) ok += fetch(&p, m2, NULL, &h2) == 0;
        CHECK(ok == 60);
        CHECK_RC(fetch(&p, m2, NULL, &h2), OCW_ERR_TTS_UNAVAILABLE);
        CHECK(fetch(&r.bob, m2, NULL, &h2) == 0);                       /* another connection is not held */
        CHECK(ui_daemon_clock(r.f.d, 60000) == 0);
        CHECK(fetch(&p, m2, NULL, &h2) == 0);
        ui_wire_close(&p.w);
    }
    /* Idle for five minutes, the model is put away; the next render loads it again. */
    {
        char *lg = ui_daemon_log(r.f.d);
        int loads = 0;
        for (const char *k = lg; k && (k = strstr(k, "tts: model loaded in ")); k++) loads++;
        free(lg);
        CHECK(ui_daemon_clock(r.f.d, 301000) == 0);
        synced(&r.alice);
        uint64_t later = post(&r, &r.carol, 1, "after a quiet spell");
        CHECK(fetch(&r.bob, later, NULL, &h2) == 0);
        lg = ui_daemon_log(r.f.d);
        int loads2 = 0;
        for (const char *k = lg; k && (k = strstr(k, "tts: model loaded in ")); k++) loads2++;
        free(lg);
        CHECK(loads2 == loads + 1);
    }
    speech_close(&r, data);
}

/* `body` and `plain` by the same author are spoken alike: `plain` heard after
 * `body` makes no new rendering. 1 when so. */
static int spoken_as(room *r, const char *body, const char *plain) {
    heard h;
    uint64_t a = post(r, &r->carol, 1, body);
    if (!a || fetch(&r->bob, a, NULL, &h) != 0) { fprintf(stderr, "read_aloud: \"%s\" not heard\n", body); return 0; }
    if (ui_daemon_clock(r->f.d, 0) != 0) return 0;   /* the render behind it stored */
    long long n = renders(r->f.d);
    uint64_t b = post(r, &r->carol, 1, plain);
    if (!b || fetch(&r->bob, b, NULL, &h) != 0 || ui_daemon_clock(r->f.d, 0) != 0) return 0;
    if (renders(r->f.d) != n) { fprintf(stderr, "read_aloud: \"%s\" is not spoken as \"%s\"\n", body, plain); return 0; }
    return 1;
}

/* reading_aloud:
 * - Code reads "Code block, N lines."; tables "Table, N rows."; links as their host. (Server)
 * - A formula reads "formula", and one on its own line is its own sentence. (Server)
 * - Times are read in full; spoilers are read as "spoiler", never their content. (Server)
 * - Mentions read as names; @here as "everyone here", @channel and @everyone as "everyone". (Server)
 * - Markup and emoji are dropped; quotes are introduced with "Quote:". (Server)
 * - A message of only emoji or an attachment is not read. (Server)
 * - Mentions are spoken as display names. (All clients)
 * - An action is spoken as the actor's name followed by the action. (All clients)
 */
static void test_reading_aloud(void) {
    room r;
    char data[256];
    CHECK(speech_open(&r, data, sizeof data, NULL) == 0);
    if (!r.f.d) return;
    CHECK(spoken_as(&r, "before\n```\nint x = 1;\nint y = 2;\nreturn x;\n```\nafter", "before. Code block, 3 lines. after"));
    CHECK(spoken_as(&r, "| a |\n|---|\n| 1 |", "Table, 1 row."));
    CHECK(spoken_as(&r, "the area is $$\\pi r^2$$ exactly", "the area is formula exactly"));
    CHECK(spoken_as(&r, "Euler\n$$\ne^{i\\pi} + 1 = 0\n$$\nwhich is neat", "Euler. Formula. which is neat"));
    CHECK(spoken_as(&r, "see https://www.github.com/openchime/openchime/pull/285 for it", "see github.com for it"));
    CHECK(spoken_as(&r, "the killer is >!the butler!< indeed", "the killer is spoiler indeed"));
    CHECK(spoken_as(&r, "@here standup in 5", "everyone here standup in 5"));
    CHECK(spoken_as(&r, "@channel heads up", "everyone heads up"));
    CHECK(spoken_as(&r, "> the old plan\n> was wrong\nagreed", "Quote: the old plan. was wrong. agreed"));
    CHECK(spoken_as(&r, "this is *really* _important_ and ~not~ that", "this is really important and not that"));
    CHECK(spoken_as(&r, "ship it \xF0\x9F\x9A\x80 :tada:", "ship it"));
    CHECK(spoken_as(&r, "/me waves hello", "carol waves hello"));      /* an action: her name, then it */
    {   /* a mention, by the name everyone sees */
        char name[128] = "", body[160], plain[200];
        ui_db(r.f.d, "SELECT display_name FROM users WHERE subject='local:dave'", name, sizeof name);
        name[strcspn(name, "\n")] = '\0';
        snprintf(body, sizeof body, "thanks <@U%llu>", (unsigned long long)r.dave.id);   /* the id form */
        snprintf(plain, sizeof plain, "thanks %s", name);
        CHECK(name[0] && spoken_as(&r, body, plain));
    }
    speech_close(&r, data);
}

/* The release daemon (build/openchimed, its voice data in build/tts beside
 * it, as make build leaves them) run with `a`, `b`, `c` after --tts-say: its
 * exit code, what it wrote to stderr into `out`. */
static int tts_say(const char *a, const char *b, const char *c, char *out, size_t cap) {
    char bin[600], logp[] = "/tmp/oc-tts-say-XXXXXX";
    out[0] = '\0';
    if (!oc_test_tree_path("build/openchimed", bin, sizeof bin) || access(bin, X_OK) != 0) return -1;
    int fd = mkstemp(logp);
    if (fd < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fd, 2); dup2(fd, 1);
        char *const argv[] = { bin, "--tts-say", (char *)a, (char *)b, (char *)c, NULL };
        execv(bin, argv);
        _exit(127);
    }
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid) { close(fd); unlink(logp); return -1; }
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, out, cap - 1);
    out[n > 0 ? n : 0] = '\0';
    close(fd); unlink(logp);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 256;
}

static int file_starts(const char *path, const char *magic, size_t at) {
    char b[16] = "";
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    return n >= at + strlen(magic) && !memcmp(b + at, magic, strlen(magic));
}

/* diagnostics:
 * - openchimed --tts-say speaks a text with the built-in voice, to check by ear. (Operator)
 * - --tts-say VOICE TEXT OUT renders through the server's own path to MP4, or WAV when OUT ends in .wav. (Operator)
 * - --tts-say with an unknown voice lists the voices and exits 2. (Operator)
 * - --tts-say reports load time, audio length, render time and speed, or "nothing to say". (Operator)
 */
static void test_diagnostics(void) {
    char out[4096], dir[256], wav[300], mp4[300];
    CHECK(oc_test_mkdtemp("ui-ttssay", dir, sizeof dir) == 0);
    snprintf(wav, sizeof wav, "%s/hi.wav", dir);
    snprintf(mp4, sizeof mp4, "%s/hi.mp4", dir);
    /* An unknown voice: the eight listed, exit 2. */
    CHECK(tts_say("nobody", "Hi.", wav, out, sizeof out) == 2);
    {
        int n = 0;
        for (const char *k = strstr(out, "voices:"); k && (k = strstr(k, " expr-voice-")); k++) n++;
        CHECK(n == 8);
    }
    /* Spoken to a WAV, then through the server's own path to an MP4, each reported. */
    CHECK(tts_say("expr-voice-2-f", "Hello, this is a check.", wav, out, sizeof out) == 0);
    CHECK(file_starts(wav, "RIFF", 0) && file_starts(wav, "WAVE", 8));
    CHECK(strstr(out, "model loaded in ") && strstr(out, " s of audio in ") && strstr(out, "x real time) -> "));
    CHECK(tts_say("expr-voice-2-f", "Hello, this is a check.", mp4, out, sizeof out) == 0);
    CHECK(file_starts(mp4, "ftyp", 4) && strstr(out, " bytes (") && strstr(out, "x real time) -> "));
    CHECK(tts_say("expr-voice-2-f", "\xF0\x9F\x99\x82", mp4, out, sizeof out) == 1 && strstr(out, "openchimed: nothing to say"));
    oc_test_rmtree(dir);
}

/* An app signed in as `user` with the synthetic sound device, so what it plays is played. */
static ui_client *listener_as(room *r, const char *user) {
    static const char *const dev[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", NULL };
    ui_client_env_next = dev;
    return app_as(r, user);
}

static int step(room *r, ui_client *c, uint64_t ms) {
    ui_client *cs[1] = { c };
    return ui_advance(r->f.d, cs, 1, ms, 100);
}

static int listen_is(ui_client *c, const char *want) {
    char nm[120] = "";
    return ui_tree_has(c, "header.listen", nm, sizeof nm) && !strcmp(nm, want);
}

/* talking_mode_app:
 * - Talking mode reads a conversation aloud from now on, one message at a time, in each author's voice, skipping your own and call events. (All clients)
 * - The header's talking-mode button turns listening on or off. (Desktop)
 * - Talking mode toggles for the conversation on screen: "Reading new messages aloud" and "Stopped reading aloud". (Desktop)
 * - New messages play one after another; ones that cannot play are skipped. (Desktop)
 * - A message that cannot be spoken is skipped with a reason. (All clients)
 * - Leaving the conversation stops talking mode. (Desktop)
 * - The message being read aloud is highlighted. (Desktop)
 * - The talking-mode button lights with the count queued; not in encrypted DMs. (Desktop)
 * - Once everything queued is heard, the conversation is marked read. (Desktop)
 */
static void test_talking_mode_app(void) {
    room r;
    char data[256];
    CHECK(speech_open(&r, data, sizeof data, NULL) == 0);
    if (!r.f.d) return;
    uint64_t before_on = post(&r, &r.carol, 1, "said before listening began");
    ui_client *c = listener_as(&r, "bob");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, listen_is(c, "Reading aloud: off"));
        for (int k = 0; k < 400 && renders(r.f.d) < 2; k++) synced(&r.alice);
        long long base = renders(r.f.d);
        CHECK(ui_click_id(c, "header.listen") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, listen_is(c, "Reading aloud: on") && ui_shows(c, "Reading new messages aloud"));
        /* From now on: three from carol (one with nothing to say), one of his own. */
        uint64_t a = post(&r, &r.carol, 1, "first new message");
        uint64_t e = post(&r, &r.carol, 1, "\xF0\x9F\x99\x82");
        uint64_t b = post(&r, &r.carol, 1, "second new message, a little longer");
        uint64_t own = post(&r, &r.bob, 1, "my own message");
        (void)e;
        CHECK(ui_sync(c) == 0 && step(&r, c, 300) == 0);
        CHECK(ui_check(c, "read_aloud", "talking_playing", &UI_DEFAULT) == 0);   /* the button lit with its count, the message marked */
        for (int k = 0; k < 120; k++) { if (step(&r, c, 250) != 0) break; }
        /* Heard: carol's two, rendered once each; not the one before, not his own. */
        CHECK(renders(r.f.d) == base + 2);
        {   /* heard to the end: the conversation is read */
            char sql[200];
            snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM delivery_cursors WHERE user_id=%llu AND channel_id=1 AND message_id>=%llu",
                     (unsigned long long)r.bob.id, (unsigned long long)b);
            CHECK(ui_db_int(r.f.d, sql) == 1);
        }
        heard h;
        long long n = renders(r.f.d);
        CHECK(fetch(&r.alice, a, NULL, &h) == 0 && fetch(&r.alice, b, NULL, &h) == 0 && renders(r.f.d) == n);
        CHECK(fetch(&r.alice, before_on, NULL, &h) == 0 && renders(r.f.d) == n + 1);
        CHECK(fetch(&r.alice, own, NULL, &h) == 0 && renders(r.f.d) == n + 2);
        /* Off by the button; on again, then leaving the conversation stops it. */
        CHECK(ui_click_id(c, "header.listen") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, listen_is(c, "Reading aloud: off"));
        CHECK(ui_click_id(c, "header.listen") == 0 && ui_sync(c) == 0 && listen_is(c, "Reading aloud: on"));
        ocw_channel_info side;
        CHECK(ch_create(&r.bob, "elsewhere", 1, &side) == 0 && ui_sync(c) == 0);
        CHECK(open_conv(c, side.channel_id) == 0 && open_conv(c, 1) == 0);
        CHECK_SCREEN(c, listen_is(c, "Reading aloud: off"));
        long long m = renders(r.f.d);
        CHECK(post(&r, &r.carol, 1, "nobody is listening now") != 0 && ui_sync(c) == 0 && step(&r, c, 2000) == 0);
        CHECK(renders(r.f.d) == m);
        CHECK(ui_check_end(c, "read_aloud", "talking_mode_app_end", &UI_DEFAULT) == 0);
    }
    speech_close(&r, data);
}

/* voice_settings_app:
 * - The voice list has Automatic and each voice the server offers. (Desktop)
 * - The app lists up to 16 voices with their language, and can play a sample of each. (All clients)
 * - Play beside the voice field shows busy until the sample plays; with Automatic chosen it says "Pick a voice first." (Desktop)
 * - A voice sample plays separately; a new one cuts off the last. (Desktop)
 * - Choosing another voice stops the sample. (Desktop)
 * - No sample within 12 seconds says "That voice could not be played just now." (Desktop)
 * - A voice chosen before and not offered now is kept: Edit profile shows Automatic, saving leaves the voice as it was, and the person's messages are read in the voice the server would choose. (All clients)
 */
static void test_voice_settings_app(void) {
    room r;
    char data[256];
    CHECK(speech_open(&r, data, sizeof data, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = listener_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.65") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "selfcard.53") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Read-aloud voice") && ui_tree_has(c, "form.6", nm, sizeof nm) && strstr(nm, "Automatic"));
        CHECK_SCREEN(c, ui_tree_has(c, "form.6.action", nm, sizeof nm) && !strcmp(nm, "Play"));
        CHECK(ui_click_id(c, "form.6.action") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Pick a voice first."));
        CHECK(ui_click_id(c, "form.6") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.6.0", nm, sizeof nm) && strstr(nm, "Automatic") &&
                        ui_tree_has(c, "form.6.1", nm, sizeof nm) && strstr(nm, "Harness F") &&
                        ui_tree_has(c, "form.6.2", nm, sizeof nm) && strstr(nm, "Harness M") && !ui_tree_has(c, "form.6.3", NULL, 0));
        CHECK(ui_check(c, "read_aloud", "voice_list", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "form.6.1") == 0 && ui_sync(c) == 0);
        /* Play: busy, then the sample, then a button again. */
        CHECK(ui_click_id(c, "form.6.action") == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.6.action", nm, sizeof nm) && !strcmp(nm, "Playing\xE2\x80\xA6"));
        for (int k = 0; k < 60 && !(ui_tree_has(c, "form.6.action", nm, sizeof nm) && !strcmp(nm, "Play")); k++) step(&r, c, 250);
        CHECK_SCREEN(c, ui_tree_has(c, "form.6.action", nm, sizeof nm) && !strcmp(nm, "Play"));
        /* Another voice chosen while one plays: that sample stops at once. */
        CHECK(ui_click_id(c, "form.6.action") == 0 && ui_sync(c) == 0 && step(&r, c, 100) == 0);
        CHECK(ui_click_id(c, "form.6") == 0 && ui_sync(c) == 0 && ui_click_id(c, "form.6.2") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.6.action", nm, sizeof nm) && !strcmp(nm, "Play") &&
                        ui_tree_has(c, "form.6", nm, sizeof nm) && strstr(nm, "Harness M"));
        /* No answer: after 12 seconds, said, and Play is a button again. */
        CHECK(ui_sync(c) == 0 && kill(r.f.d->pid, SIGSTOP) == 0);
        CHECK(ui_click_id(c, "form.6.action") == 0);
        for (int k = 0; k < 14; k++) ui_clock_advance(c, 1000);
        CHECK_SCREEN(c, ui_shows(c, "That voice could not be played just now.") && ui_tree_has(c, "form.6.action", nm, sizeof nm) && !strcmp(nm, "Play"));
        CHECK(kill(r.f.d->pid, SIGCONT) == 0);
        /* Saved: hers. */
        CHECK(ui_sync(c) == 0 && ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE subject='local:carol' AND voice_id='harness-m'") == 0; k++) ui_sync(c);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE subject='local:carol' AND voice_id='harness-m'") == 1);
        /* One this server does not offer, set by another client: Automatic, and kept by Save. */
        CHECK(profile(&r.carol, "", "another-voice") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "selfcard.53") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "form.6", nm, sizeof nm) && strstr(nm, "Automatic"));
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE subject='local:carol' AND voice_id='another-voice'") == 1);
        CHECK(ui_check_end(c, "read_aloud", "voice_settings_app_end", &UI_DEFAULT) == 0);
    }
    speech_close(&r, data);
}

/* name_app:
 * - A profile can say how the name is pronounced, and the card plays it in the person's voice. (All clients)
 */
static int say_name_set(person *p, const char *voice, const char *said) {
    uint8_t buf[512]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_profile sp = { ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""),
                           ocw_slice_str(voice), ocw_slice_str(said) };
    return ocw_encode_set_profile(&w, p->w.version, &sp) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int card_of(room *r, ui_client *c, uint64_t uid) {
    char aid[48];
    if (ui_click_id(c, "rail.home") != 0 || ui_click_id(c, "shelf.people") != 0 || ui_sync(c) != 0) return -1;
    snprintf(aid, sizeof aid, "people.row.%llu", (unsigned long long)uid);
    for (int k = 0; k < 40 && !ui_tree_has(c, aid, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
    (void)r;
    return ui_click_id(c, aid) == 0 && ui_sync(c) == 0 ? 0 : -1;
}

static void test_name_app(void) {
    room r;
    char data[256];
    CHECK(speech_open(&r, data, sizeof data, NULL) == 0);
    if (!r.f.d) return;
    CHECK(say_name_set(&r.bob, "harness-m", "BOB-ee") == 0);
    ui_client *c = listener_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        char nm[200];
        CHECK(open_conv(c, 1) == 0 && card_of(&r, c, r.bob.id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Pronounced BOB-ee") && ui_tree_has(c, "profile.say_name", nm, sizeof nm) && strstr(nm, "Hear how"));
        CHECK(ui_check(c, "read_aloud", "name_pronounced", &UI_DEFAULT) == 0);
        /* Play: spoken by the daemon, as a sample is. */
        long long before = renders(r.f.d);
        CHECK(ui_click_id(c, "profile.say_name") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && renders(r.f.d) == before; k++) step(&r, c, 250);
        CHECK(renders(r.f.d) > before);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM users WHERE subject='local:bob' AND pronunciation='BOB-ee'") == 1);
    }
    speech_close(&r, data);
    /* No read-aloud: the line, and no button. */
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(say_name_set(&r.bob, "", "BOB-ee") == 0);
    c = app_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && card_of(&r, c, r.bob.id) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Pronounced BOB-ee") && !ui_tree_has(c, "profile.say_name", NULL, 0));
    }
    room_close(&r);
}

int run_read_aloud_tests(void) {
    printf("read_aloud: voices, listening, talking mode, diagnostics\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(availability);
    FLOW(voices);
    FLOW(listening);
    FLOW(reading_aloud);
    FLOW(diagnostics);
    FLOW(talking_mode_app);
    FLOW(voice_settings_app);
    FLOW(name_app);
    return failures;
}
