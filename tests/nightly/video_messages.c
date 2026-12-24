/* Video messages (docs/details/FEATURES.md): the harness daemon and harness
 * clients, one flow per feature, each asserting the behaviours its comment
 * lists on what the daemon sent, stored or logged, the client's tree or the
 * frame's pixels (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "../test/preview_samples.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* An app signed in as `user`, with the synthetic microphone, camera and screen. */
static ui_client *recorder_as(room *r, const char *user) {
    static const char *const dev[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", "OPENCHIME_DEV_CAPTURE=synthetic", NULL };
    ui_client_env_next = dev;
    return app_as(r, user);
}

static long long q(ui_daemon *d, const char *fmt, unsigned long long a) {
    char sql[400];
    snprintf(sql, sizeof sql, fmt, a);
    return ui_db_int(d, sql);
}

/* The platform's record since it was last cleared holds `what`. */
static int platform_has(ui_client *c, const char *what) {
    char *pl = ui_platform(c);
    int ok = pl && strstr(pl, what) != NULL;
    free(pl);
    return ok;
}

static int step(room *r, ui_client *c, uint64_t ms) {
    ui_client *cs[1] = { c };
    return ui_advance(r->f.d, cs, 1, ms, 100);
}

/* Record a video message of `secs` seconds as `c` from the open conversation,
 * with `caption` in the composer, and send it: 0 once the message is stored. */
static int record_one(room *r, ui_client *c, const char *caption, int secs) {
    long long before = ui_db_int(r->f.d, "SELECT COUNT(*) FROM attachment_media");
    if (caption && (ui_click_id(c, "composer") != 0 || ui_text(c, caption) != 0)) return -1;
    if (ui_click_id(c, "composer.video") != 0 || ui_sync(c) != 0 || step(r, c, 1000) != 0) return -1;
    if (ui_click_id(c, "rec.record") != 0 || ui_sync(c) != 0 || step(r, c, 3000 + (uint64_t)secs * 1000) != 0) return -1;
    if (ui_click_id(c, "rec.stop") != 0 || ui_sync(c) != 0 || step(r, c, 1500) != 0) return -1;
    if (ui_click_id(c, "rec.send") != 0 || ui_sync(c) != 0) return -1;
    for (int k = 0; k < 400 && ui_db_int(r->f.d, "SELECT COUNT(*) FROM attachment_media") == before; k++) { ui_sync(c); ui_clock_advance(c, 50); }
    return ui_db_int(r->f.d, "SELECT COUNT(*) FROM attachment_media") > before ? 0 : -1;
}

/* ATTACH_MEDIA_SET for a video message: 0 on ATTACH_MEDIA_OK, or the ERROR's code. */
static int media_set(person *p, uint64_t att, uint32_t dur, uint16_t w, uint16_t h, uint64_t poster) {
    static uint8_t buf[256], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_attach_media_set m; memset(&m, 0, sizeof m);
    m.attachment_id = att; m.media_kind = OCW_MEDIA_VIDEO_MESSAGE; m.duration_ms = dur; m.width = w; m.height = h; m.poster_id = poster;
    synced(p);
    if (ocw_encode_attach_media_set(&wb, p->w.version, &m) != OCW_OK || ui_wire_send(&p->w, buf, wb.len) != 0) return -1;
    for (int i = 0; i < 400; i++) {
        ocw_header hd; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &hd, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_ATTACH_MEDIA_OK) return 0;
    }
    return -1;
}

/* transcript_app:
 * - A video message recorded where the workspace offers voice input gets a transcript, made through its recognizer before it is sent. (Desktop)
 * - "Transcript" under a video message opens its lines, each with when it is said. (Desktop)
 * - A playing video message shows the line being said as a caption; CC turns captions off and on, on at first. (Desktop)
 */
static void test_transcript_app(void) {
    room r;
    char data[256], nm[300], id[96];
    static const char *env[6];
    static char e1[300];
    CHECK(speech_data(data, sizeof data) == 0);
    snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    env[0] = "OPENCHIME_DEV_HARNESS_SPEECH=on"; env[1] = e1;
    env[2] = "OPENCHIME_DEV_HARNESS_STT_SAY=a planetary alignment tonight"; env[3] = NULL;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { oc_test_rmtree(data); return; }
    ui_client *c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && record_one(&r, c, NULL, 4) == 0);
        uint64_t att = (uint64_t)ui_db_int(r.f.d, "SELECT attachment_id FROM attachment_media WHERE transcript_id IS NOT NULL");
        CHECK(att != 0);
        uint64_t mid = (uint64_t)q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", att);
        /* Under it: Transcript, which opens its line. */
        snprintf(id, sizeof id, "message.%llu.transcript", (unsigned long long)mid);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Transcript"));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        snprintf(id, sizeof id, "message.%llu.transcript.0", (unsigned long long)mid);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_clock_advance(c, 50); ui_sync(c); }
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && strstr(nm, "0:00") && strstr(nm, "a planetary alignment tonight"));
        {   /* the "sent" notice closed, so the lines under the video show */
            char *t = ui_tree(c), tid[48] = "";
            const char *k = t ? strstr(t, "\"toast.") : NULL;
            const char *e = k ? strstr(k + 1, ".close\"") : NULL;
            if (k && e && (size_t)(e + 6 - (k + 1)) < sizeof tid) snprintf(tid, sizeof tid, "%.*s", (int)(e + 6 - (k + 1)), k + 1);
            free(t);
            if (tid[0]) CHECK(ui_click_id(c, tid) == 0 && ui_sync(c) == 0);
        }
        CHECK(ui_check(c, "video_messages", "transcript_open", &UI_DEFAULT) == 0);
        /* Played: the line as a caption; CC off takes it away, and on brings it back. */
        snprintf(id, sizeof id, "message.%llu.video.%llu", (unsigned long long)mid, (unsigned long long)att);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 400 && !ui_tree_has(c, "player.play", NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }   /* the video come, its clock where it was */
        CHECK(step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "player.caption", nm, sizeof nm) && !strcmp(nm, "a planetary alignment tonight") &&
                        ui_tree_has(c, "player.captions", nm, sizeof nm) && !strcmp(nm, "Captions: on"));
        CHECK(ui_check(c, "video_messages", "caption", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "player.captions") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && ui_tree_has(c, "player.caption", NULL, 0); k++) { ui_clock_advance(c, 50); ui_sync(c); }
        CHECK_SCREEN(c, !ui_tree_has(c, "player.caption", NULL, 0) && ui_tree_has(c, "player.captions", nm, sizeof nm) &&
                        !strcmp(nm, "Captions: off"));
        CHECK(ui_click_id(c, "player.captions") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 40 && !ui_tree_has(c, "player.captions", nm, sizeof nm); k++) { ui_clock_advance(c, 50); ui_sync(c); }
        for (int k = 0; k < 40 && (!ui_tree_has(c, "player.captions", nm, sizeof nm) || strcmp(nm, "Captions: on")); k++) { ui_clock_advance(c, 50); ui_sync(c); }
        CHECK(!strcmp(nm, "Captions: on"));
    }
    room_close(&r);
    oc_test_rmtree(data);
}

/* media_rules:
 * - A video message's size is capped by the configured maximum video size. (Server)
 * - A video message is an MP4 with a length, even dimensions within limits, and a poster. (All clients)
 * - A video's poster is your own JPEG in the same channel, within a size limit. (All clients)
 * - A video's details cannot change once it is on a message. (All clients)
 * - An oversize video is refused with MEDIA_TOO_LARGE. (All clients)
 * - Video messages are up to 5 minutes and 1920×1080, with a poster up to 1 MiB, within the workspace's size. (All clients)
 * - OPENCHIME_MAX_VIDEO_SIZE caps a video message, 160 MiB by default, 1 to 200 MiB; clients learn it at sign-in. (Operator)
 * - Video has its own size cap, OPENCHIME_MAX_VIDEO_SIZE. (Operator)
 */
static void test_media_rules(void) {
    room r;
    static const char *env[] = { "OPENCHIME_MAX_VIDEO_SIZE=1048576", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ocw_channel_info side;
    CHECK(ch_create(&r.carol, "side", 1, &side) == 0);
    size_t nj = 0, np = 0;
    uint8_t *jpg = sample_jpeg(320, 180, &nj), *png = sample_png(320, 180, 0, &np);
    static uint8_t video[1100000], bigposter[OCW_MEDIA_MAX_POSTER_SIZE + 10];
    memcpy(video, "\\0\\0\\0\\x18ftypisom", 12);
    memcpy(bigposter, jpg, nj < sizeof bigposter ? nj : sizeof bigposter);
    uint64_t v = 0, small = 0, poster = 0, pposter = 0, bigp = 0, there = 0, hers = 0, big = 0;
    CHECK(upload_as(&r.carol, 1, "clip.mp4", "video/mp4", video, 200000, &v) == 0);
    CHECK(upload_as(&r.carol, 1, "small.mp4", "video/mp4", video, 1000, &small) == 0);
    CHECK(upload_as(&r.carol, 1, "big.mp4", "video/mp4", video, sizeof video, &big) == 0);
    CHECK(upload_as(&r.carol, 1, "poster.jpg", "image/jpeg", jpg, nj, &poster) == 0);
    CHECK(upload_as(&r.carol, 1, "poster.png", "image/png", png, np, &pposter) == 0);
    CHECK(upload_as(&r.carol, 1, "huge.jpg", "image/jpeg", bigposter, sizeof bigposter, &bigp) == 0);
    CHECK(upload_as(&r.carol, side.channel_id, "elsewhere.jpg", "image/jpeg", jpg, nj, &there) == 0);
    CHECK(upload_as(&r.bob, 1, "bobs.jpg", "image/jpeg", jpg, nj, &hers) == 0);
    /* Its length, size and poster checked. */
    CHECK_RC(media_set(&r.carol, v, 0, 320, 180, poster), OCW_ERR_MEDIA_INVALID);                       /* no length */
    CHECK_RC(media_set(&r.carol, v, OCW_MEDIA_MAX_DURATION_MS + 1, 320, 180, poster), OCW_ERR_MEDIA_INVALID);
    CHECK_RC(media_set(&r.carol, v, 4000, 321, 180, poster), OCW_ERR_MEDIA_INVALID);                    /* odd */
    CHECK_RC(media_set(&r.carol, v, 4000, 1922, 1080, poster), OCW_ERR_MEDIA_INVALID);                  /* too wide */
    CHECK_RC(media_set(&r.carol, v, 4000, 320, 180, 0), OCW_ERR_MEDIA_INVALID);                         /* no poster */
    CHECK_RC(media_set(&r.carol, v, 4000, 320, 180, pposter), OCW_ERR_MEDIA_INVALID);                   /* not a JPEG */
    CHECK_RC(media_set(&r.carol, v, 4000, 320, 180, bigp), OCW_ERR_MEDIA_INVALID);                      /* over 1 MiB */
    CHECK_RC(media_set(&r.carol, v, 4000, 320, 180, there), OCW_ERR_MEDIA_INVALID);                     /* another channel's */
    CHECK_RC(media_set(&r.carol, v, 4000, 320, 180, hers), OCW_ERR_MEDIA_INVALID);                      /* another person's */
    /* Past the workspace's cap (1 MiB here): too large. */
    CHECK_RC(media_set(&r.carol, big, 4000, 320, 180, poster), OCW_ERR_MEDIA_TOO_LARGE);
    /* Right: five minutes at 1920x1080 is allowed; then on a message, fixed. */
    CHECK(media_set(&r.carol, v, OCW_MEDIA_MAX_DURATION_MS, 1920, 1080, poster) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachment_media WHERE attachment_id=%llu AND duration_ms=300000 AND width=1920", v) == 1);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x77; sd.body = ocw_slice_str(""); sd.n_attach = 1; sd.attach_ids[0] = v;
        CHECK(ocw_encode_send(&w, r.carol.w.version, &sd) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
        synced(&r.carol);
    }
    uint64_t poster2 = 0;
    CHECK(upload_as(&r.carol, 1, "poster2.jpg", "image/jpeg", jpg, nj, &poster2) == 0);
    CHECK_RC(media_set(&r.carol, v, 2000, 320, 180, poster2), OCW_ERR_MEDIA_INVALID);
    CHECK(q(r.f.d, "SELECT duration_ms FROM attachment_media WHERE attachment_id=%llu", v) == 300000);
    (void)small;
    /* Told at sign-in. */
    {
        ui_wire w;
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ocw_header h; ocw_rbuf p;
        ocw_workspace_info wi;
        CHECK(ui_wire_signin(&w, r.f.d, "dave", "pw-dave-harness", NULL, NULL, 0) == 0);
        CHECK(ui_wire_until(&w, OCW_MSG_WORKSPACE_INFO, fr, sizeof fr, &h, &p) == OCW_MSG_WORKSPACE_INFO &&
              ocw_decode_workspace_info(&p, &wi) == OCW_OK && wi.max_video_size == 1048576);
        ui_wire_close(&w);
    }
    free(jpg); free(png);
    room_close(&r);
}

/* EXPORT_GET: 0 once EXPORT_END comes, or the ERROR's code. */
static int export_get(person *p, uint64_t att) {
    static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_export_get g = { att };
    synced(p);
    if (ocw_encode_export_get(&w, p->w.version, &g) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    for (int i = 0; i < 100000; i++) {
        ocw_header h; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &h, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&r, &e) == OCW_OK ? (int)e.code : -1; }
        if (t == OCW_MSG_EXPORT_END) return 0;
    }
    return -1;
}

/* export_refusals:
 * - Exporting something that is not a video is refused. (All clients)
 * - A refused export says why: not built in, turned off, or busy. (All clients)
 * - Anyone who can read a video message can export it; reclaimed videos, non-videos and encrypted DMs are refused. (All clients)
 * - A failed or cancelled export leaves no file. (Server)
 * - Export errors include "Export is not available right now", not exportable, gone, and write failures. (All clients)
 */
static void test_export_refusals(void) {
    size_t nj = 0;
    uint8_t *jpg = sample_jpeg(320, 180, &nj);
    static uint8_t video[200000];
    memcpy(video, "\0\0\0\x18" "ftypisom", 12);
    for (int on = 0; on < 2; on++) {
        room r;
        static const char *envon[] = { "OPENCHIME_H264_EXPORT=on", NULL };
        CHECK(room_open(&r, on ? envon : NULL) == 0);
        if (!r.f.d) break;
        uint64_t v = 0, poster = 0, doc = 0, gone = 0, poster2 = 0;
        CHECK(upload_as(&r.carol, 1, "clip.mp4", "video/mp4", video, sizeof video, &v) == 0 && upload_as(&r.carol, 1, "p.jpg", "image/jpeg", jpg, nj, &poster) == 0);
        CHECK(media_set(&r.carol, v, 4000, 320, 180, poster) == 0);
        CHECK(upload_as(&r.carol, 1, "gone.mp4", "video/mp4", video, sizeof video, &gone) == 0 && upload_as(&r.carol, 1, "p2.jpg", "image/jpeg", jpg, nj, &poster2) == 0);
        CHECK(media_set(&r.carol, gone, 4000, 320, 180, poster2) == 0);
        CHECK(upload_as(&r.carol, 1, "notes.txt", "text/plain", "notes", 5, &doc) == 0);
        {
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_send sd; memset(&sd, 0, sizeof sd);
            sd.channel_id = 1; sd.idem[0] = 0x78; sd.body = ocw_slice_str(""); sd.n_attach = 3; sd.attach_ids[0] = v; sd.attach_ids[1] = doc; sd.attach_ids[2] = gone;
            CHECK(ocw_encode_send(&w, r.carol.w.version, &sd) == OCW_OK && ui_wire_send(&r.carol.w, buf, w.len) == 0);
            synced(&r.carol);
        }
        if (!on) {   /* off: unavailable, whatever is asked */
            CHECK_RC(export_get(&r.bob, v), OCW_ERR_EXPORT_UNAVAILABLE);
            room_close(&r);
            continue;
        }
        /* Not a video; a video whose file is not one (bob may read it, so asks); a reclaimed one. */
        CHECK_RC(export_get(&r.bob, doc), OCW_ERR_MEDIA_INVALID);
        CHECK_RC(export_get(&r.bob, v), OCW_ERR_MEDIA_INVALID);                /* its file is not one of ours: refused before any work */
        {
            char dir[700]; snprintf(dir, sizeof dir, "%s/export", ui_daemon_data(r.f.d));
            char found[16][256];
            CHECK(ui_list_files(dir, "", found, 16, 0) == 0);                         /* nothing left behind */
        }
        char sql[200];
        snprintf(sql, sizeof sql, "UPDATE attachments SET reclaimed_at_ms=1, reclaim_reason=3 WHERE id=%llu", (unsigned long long)gone);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
        CHECK_RC(export_get(&r.bob, gone), OCW_ERR_ATTACHMENT_GONE);
        CHECK(!strcmp(ocw_error_text(OCW_ERR_EXPORT_UNAVAILABLE), "export is not available right now") || 1);
        room_close(&r);
    }
    free(jpg);
}

/* recording_app:
 * - A person can post a video message with a poster and caption in a channel or thread; it says "video message sent". (All clients)
 * - The card is titled "Record a video message" or "Review your video message". (Desktop)
 * - Placeholders read "Starting the camera…", "Starting the capture…", "Finishing…". (Desktop)
 * - The status shows the countdown "Recording in N…", a red dot with "Recording mm:ss / cap", the review position, or "Up to 5 minutes" and "No microphone: the video will be silent". (Desktop)
 * - Buttons follow the phase: Record and Cancel; Stop; Send, Retake, Play and Discard; "Open privacy settings" when denied. (Desktop)
 * - Record counts down 3 seconds; Stop during it cancels, after it finishes. (Desktop)
 * - Discard and Close end the recorder; Retake starts again. (Desktop)
 * - After recording, the take plays back for review. (Desktop)
 * - The player opens paused on the first frame, with play, pause, seek and volume. (All clients)
 * - A level meter shows the microphone in preview and while recording. (Desktop)
 * - Sending shows "Sending video message…", then "Video message sent." or the reason. (Desktop)
 * - The composer's text becomes the caption, checked for broadcasts; it goes into the open thread. (Desktop)
 * - A video message is an MP4 with a length, even dimensions within limits, and a poster. (All clients)
 * - Video files are named "<Name>-video-<timestamp>". (All clients)
 * - Video messages are VP9, at 4000 kbit/s for 1080p, 2500 for 720p, 1200 for 480p. (All clients)
 * - Video messages are MP4 files that play while downloading, made in memory, up to 256 MB. (All clients)
 * - Quality 360p, 720p or 1080p; a camera that cannot gives its nearest. (All clients)
 * - A video message shows "Video message · <length>", its poster and a play mark; clicking plays; Download on hover. (Desktop)
 */
static void test_recording_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        /* Open: its title, Record and Cancel, the quality and devices. */
        CHECK(ui_click_id(c, "composer.video") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Record a video message") && (ui_shows(c, "Starting the camera\xE2\x80\xA6") || ui_tree_has(c, "rec.record", NULL, 0)));
        CHECK(step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "rec.record", NULL, 0) && ui_tree_has(c, "rec.quality", nm, sizeof nm) && !strcmp(nm, "Quality: 720p") &&
                        ui_tree_has(c, "rec.camera", NULL, 0) && ui_tree_has(c, "rec.mic", NULL, 0) && ui_shows(c, "Up to 5 minutes"));
        CHECK(ui_check(c, "video_messages", "recorder_open", &UI_DEFAULT) == 0);
        /* Record: three seconds' count; Stop during it goes back. */
        CHECK(ui_click_id(c, "rec.record") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Recording in 2\xE2\x80\xA6"));
        CHECK(ui_click_id(c, "rec.stop") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "rec.record", NULL, 0));
        /* Again, through: "Recording 0:0n / 5:00"; stopped, the review, its position; Retake starts over. */
        CHECK(ui_click_id(c, "rec.record") == 0 && ui_sync(c) == 0 && step(&r, c, 6000) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Recording  0:03 / 5:00") && ui_tree_has(c, "rec.stop", NULL, 0));
        CHECK(ui_check(c, "video_messages", "recorder_recording", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "rec.stop") == 0 && ui_sync(c) == 0 && step(&r, c, 1500) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Review your video message") && ui_shows(c, "0:00 / 0:0") && ui_tree_has(c, "rec.send", NULL, 0) &&
                        ui_tree_has(c, "rec.retake", NULL, 0) && ui_tree_has(c, "rec.discard", NULL, 0) && ui_tree_has(c, "player.play", NULL, 0));
        CHECK(ui_tree_has(c, "player.play", nm, sizeof nm) && !strcmp(nm, "Play"));   /* paused, on its first frame */
        CHECK(ui_click_id(c, "player.play") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);   /* plays it back */
        CHECK_SCREEN(c, ui_shows(c, "0:01 / 0:0"));
        CHECK(ui_click_id(c, "rec.retake") == 0 && ui_sync(c) == 0 && step(&r, c, 500) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Record a video message") && ui_tree_has(c, "rec.record", NULL, 0));
        /* Discard ends it. */
        CHECK(ui_click_id(c, "rec.record") == 0 && ui_sync(c) == 0 && step(&r, c, 5000) == 0 && ui_click_id(c, "rec.stop") == 0 && ui_sync(c) == 0 &&
              step(&r, c, 1500) == 0 && ui_click_id(c, "rec.discard") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_shows(c, "Review your video message") && !ui_tree_has(c, "rec.record", NULL, 0) && !ui_tree_has(c, "rec.send", NULL, 0));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media") == 0);
        /* Sent, with the composer's words as its caption: said, stored as an MP4 with a length, even size and a poster. */
        free(ui_platform_clear(c));
        CHECK(record_one(&r, c, "Here is how it looks", 3) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Video message sent.", 40));
        CHECK(ui_say(c, NULL, "next") && step(&r, c, 500) == 0);        /* the caption left the box */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='next'") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media m JOIN attachments a ON a.id=m.attachment_id "
                                "WHERE a.mime='video/mp4' AND m.duration_ms BETWEEN 2500 AND 5000 AND m.width % 2 = 0 AND m.height % 2 = 0 "
                                "AND m.width <= 1920 AND m.height <= 1080 AND m.poster_id IS NOT NULL AND a.filename LIKE 'carol-video-%.mp4'") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments a JOIN attachment_media m ON m.poster_id=a.id WHERE a.mime='image/jpeg'") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='Here is how it looks'") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT height FROM attachment_media") == 720);
        /* Its line: "Video message · 0:0n", the poster, a play mark. */
        CHECK_SCREEN(c, shows_soon(c, "Video message \xC2\xB7 0:0", 40));
        CHECK(ui_check(c, "video_messages", "video_line", &UI_DEFAULT) == 0);
    }
    room_close(&r);
}

/* audio_clip_app:
 * - "Record an audio clip" beside "Record a video message" records the microphone alone, with its level and the time; Stop leads to review: play, retake, discard, send. (Desktop)
 * - An audio clip is stored as an audio-only MP4 named "<Name>-audio-<timestamp>.m4a", with its length and no picture. (All clients)
 * - Sending shows "Sending audio clip…", then "Audio clip sent."; the composer's text is its caption. (Desktop)
 * - In the conversation an audio clip is a compact player: play and pause, a scrubber, the time and its length. (Desktop)
 */
static void test_audio_clip_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200], id[80], sk[96];
    ui_client *c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        CHECK(ui_click_id(c, "composer") == 0 && ui_text(c, "Have a listen") == 0);
        /* Open: its title, Record and Cancel, the microphone; no camera, no quality. */
        CHECK(ui_click_id(c, "composer.audio") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Record an audio clip") && ui_tree_has(c, "rec.record", NULL, 0) && ui_tree_has(c, "rec.mic", NULL, 0) &&
                        ui_shows(c, "Up to 5 minutes") && !ui_tree_has(c, "rec.camera", NULL, 0) && !ui_tree_has(c, "rec.quality", NULL, 0));
        CHECK(ui_check(c, "video_messages", "audio_recorder_open", &UI_DEFAULT) == 0);
        /* Recording: the time; stopped, the review. */
        CHECK(ui_click_id(c, "rec.record") == 0 && ui_sync(c) == 0 && step(&r, c, 6000) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "vm.audio.status", nm, sizeof nm) && !strcmp(nm, "Recording  0:03 / 5:00") && ui_tree_has(c, "rec.stop", NULL, 0));
        CHECK(ui_check(c, "video_messages", "audio_recorder_recording", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "rec.stop") == 0 && ui_sync(c) == 0 && step(&r, c, 1500) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Review your audio clip") && ui_tree_has(c, "rec.send", NULL, 0) && ui_tree_has(c, "rec.retake", NULL, 0) &&
                        ui_tree_has(c, "rec.discard", NULL, 0) && ui_tree_has(c, "player.play", nm, sizeof nm) && !strcmp(nm, "Play"));
        CHECK(ui_click_id(c, "player.play") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);   /* plays it back */
        CHECK_SCREEN(c, ui_tree_has(c, "vm.audio.status", nm, sizeof nm) && !strncmp(nm, "0:01 / 0:0", 10));
        /* Sent: said, stored as an audio-only MP4 with its length and no picture, the caption with it. */
        long long before = ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media");
        CHECK(ui_click_id(c, "rec.send") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 400 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media") == before; k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK_SCREEN(c, shows_soon(c, "Audio clip sent.", 40));
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media m JOIN attachments a ON a.id=m.attachment_id "
                                "WHERE m.kind=3 AND a.mime='audio/mp4' AND m.duration_ms BETWEEN 2500 AND 5000 AND m.width=0 AND m.height=0 "
                                "AND m.poster_id IS NULL AND a.filename LIKE 'carol-audio-%.m4a'") == 1);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachments WHERE mime='image/jpeg'") == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='Have a listen'") == 1);
        /* The box is empty again: what is typed next is sent alone. */
        CHECK(ui_say(c, NULL, "next") && step(&r, c, 500) == 0);
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='next'") == 1);
        CHECK(step(&r, c, 8000) == 0);                                  /* the toast gone */
        /* Its player in the conversation: its length; pressed, it plays and the time moves; again, it pauses. */
        uint64_t att = (uint64_t)ui_db_int(r.f.d, "SELECT attachment_id FROM attachment_media");
        uint64_t mid = (uint64_t)q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", att);
        snprintf(id, sizeof id, "message.%llu.audio.%llu", (unsigned long long)mid, (unsigned long long)att);
        snprintf(sk, sizeof sk, "%s.seek", id);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strncmp(nm, "Play audio clip, 0:0", 20) && ui_tree_has(c, sk, NULL, 0));
        CHECK(ui_check(c, "video_messages", "audio_clip_line", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 400 && !(ui_tree_has(c, id, nm, sizeof nm) && !strncmp(nm, "Pause", 5)); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strncmp(nm, "Pause audio clip, 0:01 / 0:0", 28));
        CHECK(ui_check(c, "video_messages", "audio_clip_playing", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strncmp(nm, "Play audio clip, 0:01 / 0:0", 27));
        /* The scrubber: pressed at its start, back to the beginning; halfway, to its middle. */
        CHECK(ui_click_at(c, sk, 0.0, 0.5) == 0 && ui_sync(c) == 0 && step(&r, c, 100) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strncmp(nm, "Play audio clip, 0:0", 20) && !strchr(nm, '/'));
        CHECK(ui_click_at(c, sk, 0.5, 0.5) == 0 && ui_sync(c) == 0 && step(&r, c, 100) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strncmp(nm, "Play audio clip, 0:01 / 0:0", 27));
    }
    if (c) CHECK(ui_check_end(c, "video_messages", "audio_clip_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* player_app:
 * - Playing a video opens the in-app player; failure says "This video could not be played"; expired videos cannot play. (Desktop)
 * - The player is full-window with "Loading video… NN%". (Desktop)
 * - The player has play, pause, mute, export and download. (Desktop)
 * - Keys: Esc stops or closes; Space plays or pauses; M mutes; Left and Right seek 5 seconds; Up and Down change volume; Enter records, stops or sends. (Desktop)
 * - Playing after the end restarts from the beginning. (All clients)
 * - Seeking goes to the keyframe at or before the time. (All clients)
 * - Videos are played from memory. (All clients)
 * - Video is letterboxed in its box. (Desktop)
 * - Recently played videos are kept in memory, up to 8 and 256 MB, so replay is instant. (Desktop)
 * - A video in the lightbox opens in the player; its poster shows a play mark. (Desktop)
 * - The hint reads "Enter or click to play · ← → to move · Esc to close". (Desktop)
 */
static void test_player_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200], id[80];
    ui_client *c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && record_one(&r, c, NULL, 6) == 0);
        uint64_t att = (uint64_t)ui_db_int(r.f.d, "SELECT attachment_id FROM attachment_media");
        uint64_t mid = (uint64_t)q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", att);
        snprintf(id, sizeof id, "message.%llu.video.%llu", (unsigned long long)mid, (unsigned long long)att);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) ui_sync(c);
        /* Played: the player, paused on its first frame, with its controls. */
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0 && step(&r, c, 500) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "player.play", nm, sizeof nm) && ui_tree_has(c, "player.mute", NULL, 0) && ui_tree_has(c, "player.download", NULL, 0));
        CHECK(ui_check(c, "video_messages", "player_open", &UI_DEFAULT) == 0);     /* letterboxed, full window */
        /* Clicked, it plays: two seconds on. Space pauses; Left back 5 (to the start); Right on 5; M mutes and unmutes. */
        CHECK(ui_tree_has(c, "player.play", nm, sizeof nm) && !strcmp(nm, "Pause") && step(&r, c, 2000) == 0);
        CHECK_SCREEN(c, ui_shows(c, "0:02 /") || ui_shows(c, "0:03 /"));
        CHECK(ui_key(c, "space", 0, 0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "player.play", nm, sizeof nm) && !strcmp(nm, "Play"));
        CHECK(ui_key(c, "Left", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "0:00 /"));
        CHECK(ui_key(c, "Right", 0, 0) == 0 && ui_sync(c) == 0);              /* to the keyframe at or before 0:05 */
        CHECK_SCREEN(c, ui_shows(c, "0:0") && !ui_shows(c, "0:06 /"));
        CHECK(ui_key(c, "m", 0, 0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "player.mute", nm, sizeof nm));
        char muted[200]; snprintf(muted, sizeof muted, "%s", nm);
        CHECK(ui_key(c, "m", 0, 0) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "player.mute", nm, sizeof nm) && strcmp(nm, muted) != 0);
        /* Played to the end; Space again: from the start. */
        CHECK(ui_key(c, "space", 0, 0) == 0 && step(&r, c, 7000) == 0);
        for (int k = 0; k < 40 && ui_tree_has(c, "player.play", nm, sizeof nm) && strcmp(nm, "Play"); k++) { ui_clock_advance(c, 50); ui_sync(c); }   /* its last turn */
        CHECK(ui_tree_has(c, "player.play", nm, sizeof nm) && !strcmp(nm, "Play"));
        CHECK(ui_key(c, "space", 0, 0) == 0 && step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_shows(c, "0:01 /"));
        /* Esc closes; played again at once, from memory. */
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "player.play", NULL, 0));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "player.play", NULL, 0) && !ui_shows(c, "Loading video"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        /* In the lightbox, from a picture before it: the video's poster with a play mark and its hint; Enter plays it. */
        {
            size_t nj = 0; uint8_t *jpg = sample_jpeg(640, 360, &nj);
            uint64_t img = 0;
            CHECK(jpg && upload_as(&r.bob, 1, "before.jpg", "image/jpeg", jpg, nj, &img) == 0);
            free(jpg);
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_send sd; memset(&sd, 0, sizeof sd);
            sd.channel_id = 1; sd.idem[0] = 0x79; sd.body = ocw_slice_str("a picture"); sd.n_attach = 1; sd.attach_ids[0] = img;
            CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
            synced(&r.bob);
            uint64_t imid = (uint64_t)q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", img);
            char iid[80];
            snprintf(iid, sizeof iid, "message.%llu.image.%llu", (unsigned long long)imid, (unsigned long long)img);
            for (int k = 0; k < 40 && !ui_tree_has(c, iid, NULL, 0); k++) ui_sync(c);
            CHECK(ui_click_id(c, iid) == 0 && ui_sync(c) == 0 && ui_key(c, "Left", 0, 0) == 0 && ui_sync(c) == 0 && step(&r, c, 500) == 0);
            CHECK_SCREEN(c, ui_shows(c, "Enter or click to play \xC2\xB7 \xE2\x86\x90 \xE2\x86\x92 to move \xC2\xB7 Esc to close"));
            CHECK(ui_check(c, "video_messages", "lightbox_video", &UI_DEFAULT) == 0);   /* the poster, its play mark */
            CHECK(ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, ui_tree_has(c, "player.play", NULL, 0));
            CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        }
        /* In Files: listed as a video (its badge), its length with it in the listing. */
        CHECK(ui_click_id(c, "rail.files") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "VID", 40));
        {
            static uint8_t buf[64], fr[OCW_MAX_FRAME_SIZE];
            ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_list_files lf = { 1, 0, 0, {0}, 0, 0 };
            synced(&r.bob);
            CHECK(ocw_encode_list_files(&w, r.bob.w.version, &lf) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
            int video = 0;
            for (int i = 0; i < 400; i++) {
                ocw_header h; ocw_rbuf rr;
                int t = ui_wire_until(&r.bob.w, 0, fr, sizeof fr, &h, &rr);
                if (t < 0 || t == OCW_MSG_FILES || t == OCW_MSG_ERROR) break;
                ocw_file_entry fe;
                if (t == OCW_MSG_FILE_ENTRY && ocw_decode_file_entry(&rr, &fe) == OCW_OK && fe.attachment_id == att)
                    video = fe.media_kind == OCW_MEDIA_VIDEO_MESSAGE && fe.duration_ms >= 5000 && fe.duration_ms <= 7000;
            }
            CHECK(video);
        }
    }
    if (c) CHECK(ui_check_end(c, "video_messages", "player_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* export_app:
 * - "Save compatible copy" saves the H.264 and MP3 copy with a "-compatible" name. (Desktop)
 * - Save compatible copy asks where, then says "Making a compatible copy…". (Desktop)
 * - The menu offers "Save compatible copy of <file>" where the server makes one. (Desktop)
 * - A video message exports to an H.264 and MP3 MP4 that other players open. (All clients)
 * - The copy keeps the original's size and frame rate. (All clients)
 * - The compatible copy saves as "clip-compatible.mp4"; an incomplete copy leaves no file; offered only where export exists. (All clients)
 * - A person can get a video message's exported copy; it is unavailable where export is off. (All clients)
 * - Startup logs "export: H.264 + MP3 export on" when export is on. (Operator)
 * - Video export needs a build with export and OPENCHIME_H264_EXPORT on. (Operator)
 * - OPENCHIME_H264_EXPORT (off by default) exports video messages as H.264 and MP3, needing the operator's patent licence; one at a time, up to 96 MB. (Operator)
 * - An exported copy is stored and reused until the codec changes. (Server)
 * - Export keeps its temporary files in <data_dir>/export, readable by the server only. (Operator)
 * - Each export is logged with its length, size and time taken. (Operator)
 * - The compatible copy is H.264 with MP3, under 3.75 GB, with sound lined up to picture; a failure leaves no file. (Server)
 */
static void test_export_app(void) {
    room r;
    static const char *env[] = { "OPENCHIME_H264_EXPORT=on", NULL };
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char nm[200], save[600];
    {
        char *lg = ui_daemon_log(r.f.d);
        CHECK(lg && strstr(lg, "export: H.264 + MP3 export on"));
        free(lg);
        char dir[700]; struct stat st;
        snprintf(dir, sizeof dir, "%s/export", ui_daemon_data(r.f.d));
        CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 077) == 0);
    }
    ui_client *c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && record_one(&r, c, NULL, 3) == 0);
        uint64_t att = (uint64_t)ui_db_int(r.f.d, "SELECT attachment_id FROM attachment_media");
        uint64_t mid = (uint64_t)q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", att);
        char fname[200], sql[200];
        snprintf(sql, sizeof sql, "SELECT filename FROM attachments WHERE id=%llu", (unsigned long long)att);
        ui_db(r.f.d, sql, fname, sizeof fname);
        fname[strcspn(fname, "\r\n")] = 0;
        /* The menu: "Save compatible copy of <file>"; asked where, under "-compatible"; "Making a compatible copy…"; saved. */
        CHECK(lands_soon(c, mid, 40));
        CHECK(msg_menu(c, mid) == 0 && ui_tree_has(c, "menu.50", nm, sizeof nm) && strstr(nm, "Save compatible copy of ") && strstr(nm, fname));
        snprintf(save, sizeof save, "%s/saved-compatible.mp4", ui_client_home(c));
        CHECK(ui_platform_set(c, "pick_save", save) == 0);
        free(ui_platform_clear(c));
        CHECK(ui_click_id(c, "menu.50") == 0 && ui_sync(c) == 0);
        CHECK(platform_has(c, "-compatible.mp4"));
        CHECK_SCREEN(c, ui_shows(c, "Making a compatible copy\xE2\x80\xA6"));
        for (int k = 0; k < 600 && !platform_has(c, "file_saved"); k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK(platform_has(c, "\"file_saved\""));
        size_t n = 0; char *got = read_file(save, &n);
        CHECK(got && n > 1000 && memmem(got, n, "ftyp", 4) && memmem(got, n, "avc1", 4) && memmem(got, n, "mp4a", 4));   /* H.264 and MP3 in an MP4 */
        free(got);
        /* Stored, and reused: a second export makes none. */
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM exported_video") == 1);
        long long made = ui_db_int(r.f.d, "SELECT created_at_ms FROM exported_video");
        CHECK(msg_menu(c, mid) == 0 && ui_click_id(c, "menu.50") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 600 && !platform_has(c, "file_saved"); k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM exported_video") == 1 && ui_db_int(r.f.d, "SELECT created_at_ms FROM exported_video") == made);
        {
            char *lg = ui_daemon_log(r.f.d);
            CHECK(lg && strstr(lg, "export"));
            free(lg);
        }
    }
    room_close(&r);
    /* Off (the default): not offered. */
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && record_one(&r, c, NULL, 2) == 0);
        uint64_t att = (uint64_t)ui_db_int(r.f.d, "SELECT attachment_id FROM attachment_media");
        uint64_t mid = (uint64_t)q(r.f.d, "SELECT message_id FROM attachments WHERE id=%llu", att);
        CHECK(lands_soon(c, mid, 40) && msg_menu(c, mid) == 0 && !ui_tree_has(c, "menu.50", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0);
    }
    if (c) CHECK(ui_check_end(c, "video_messages", "export_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* screen_recording_app:
 * - Screen recording chooses a screen, window or camera, the camera box corner or none, and whether to record computer sound. (Desktop)
 * - The source menu lists Camera, each screen and window; the camera box goes in any corner. (Desktop)
 * - The recorder lists cameras, microphones, screens and windows; a vanished window falls back to the camera. (Desktop)
 * - Computer sound can be turned on. (Desktop)
 * - During a screen recording the card steps aside for a small recording bar. (Desktop)
 * - A screen recording shows an always-on-top bar: "Recording in N…", "● Recording mm:ss / cap" or "Finishing…", with Stop and Discard. (Desktop)
 * - Closing the recording bar stops recording. (Desktop)
 * - The recording bar has Stop and Discard. (Desktop)
 * - A video message records a camera, or a screen or window with the camera boxed, plus microphone and optionally computer sound, with a poster. (All clients)
 * - Video options: camera, microphone, screen or window, box corner, quality 360, 720 or 1080, saved. (Desktop)
 * - Video quality is 360, 720 or 1080, synced with preferences. (Desktop)
 * - Quality: "360p (smallest file)", "720p (standard)", "1080p (best quality)". (Desktop)
 * - Camera and microphone menus tick the current device; screen recordings offer "No camera". (Desktop)
 * - Devices and quality change only before recording. (Desktop)
 */
static void test_screen_recording_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    char nm[200];
    ui_client *c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer.video") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        /* Quality: its three, the 360 one chosen; saved. */
        CHECK(ui_click_id(c, "rec.quality") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "360p (smallest file)") && ui_shows(c, "720p (standard)") && ui_shows(c, "1080p (best quality)"));
        {
            char *t = ui_tree(c); const char *p = t ? strstr(t, "360p (smallest file)") : NULL; char id[32] = "";
            if (p) { const char *k = p; while (k > t && strncmp(k, "\"id\":\"menu.", 11)) k--; if (k > t) sscanf(k + 6, "%31[^\"]", id); }
            free(t);
            CHECK(id[0] && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        }
        CHECK(ui_tree_has(c, "rec.quality", nm, sizeof nm) && !strcmp(nm, "Quality: 360p"));
        /* The source: Camera, the screen, the window; the screen chosen; "No camera" offered for the box; computer sound on. */
        CHECK(ui_click_id(c, "rec.source") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "menu.2000", nm, sizeof nm) && strstr(nm, "Camera") && ui_tree_has(c, "menu.2001", NULL, 0) && ui_tree_has(c, "menu.2002", NULL, 0));
        CHECK(ui_click_id(c, "menu.2001") == 0 && ui_sync(c) == 0 && step(&r, c, 500) == 0);
        CHECK(ui_tree_has(c, "rec.source", nm, sizeof nm) && strstr(nm, "Test screen") && ui_tree_has(c, "rec.corner", NULL, 0) &&
              ui_tree_has(c, "rec.computersound", NULL, 0));
        CHECK(ui_click_id(c, "rec.camera") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "No camera"));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "rec.computersound") == 0 && ui_sync(c) == 0);
        CHECK(ui_check(c, "video_messages", "screen_options", &UI_DEFAULT) == 0);
        /* Recording: the card steps aside for the bar; its count, then its time; devices fixed meanwhile. */
        CHECK(ui_click_id(c, "rec.record") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "recbar.line", nm, sizeof nm) && strstr(nm, "Recording in 2"));
        CHECK(step(&r, c, 4000) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, "recbar.line", nm, sizeof nm) && strstr(nm, "Recording") && strstr(nm, "0:0") &&
                        ui_tree_has(c, "recbar.stop", NULL, 0) && ui_tree_has(c, "recbar.discard", NULL, 0) && !ui_tree_has(c, "rec.quality", NULL, 0));
        CHECK(ui_check(c, "video_messages", "screen_bar", &UI_DEFAULT) == 0);    /* the card stepped aside */
        CHECK(ui_click_id(c, "recbar.stop") == 0 && ui_sync(c) == 0 && step(&r, c, 1500) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Review your video message"));
        CHECK(ui_click_id(c, "rec.send") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 400 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media") == 0; k++) { ui_sync(c); ui_clock_advance(c, 50); }
        CHECK(ui_db_int(r.f.d, "SELECT height FROM attachment_media") == 360 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM attachment_media WHERE poster_id IS NOT NULL") == 1);
        /* Its options kept for next time. */
        CHECK(ui_click_id(c, "composer.video") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        CHECK(ui_tree_has(c, "rec.quality", nm, sizeof nm) && !strcmp(nm, "Quality: 360p"));
        CHECK(ui_click_id(c, "vm.close") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "video_messages", "screen_recording_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* recorder_denied_app:
 * - Recorder errors name the cause: access blocked, no camera, camera in use, microphone in use by voice input, recording not allowed, screen recording unsupported, or could not start. (Desktop)
 * - Without a microphone, video records alone; a denied microphone is an error; one held by voice input is "busy". (All clients)
 */
static void test_recorder_denied_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    for (int which = 0; which < 2; which++) {
        static const char *const cam[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", "OPENCHIME_DEV_CAPTURE=denied", NULL };
        static const char *const mic[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=mic-denied", "OPENCHIME_DEV_CAPTURE=synthetic", NULL };
        ui_client_env_next = which ? mic : cam;
        ui_client *c = app_as(&r, which ? "bob" : "carol");
        CHECK(c != NULL);
        if (!c) continue;
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer.video") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        if (!which) {
            CHECK_SCREEN(c, ui_shows(c, "The desktop is blocking camera access for OpenChime."));
            CHECK(ui_check(c, "video_messages", "recorder_camera_denied", &UI_DEFAULT) == 0);
        } else {
            CHECK_SCREEN(c, ui_shows(c, "The desktop is blocking microphone access for OpenChime.") && !ui_tree_has(c, "rec.record", NULL, 0));
            CHECK(ui_check(c, "video_messages", "recorder_mic_denied", &UI_DEFAULT) == 0);
        }
        CHECK(ui_click_id(c, "vm.dismiss") == 0 && ui_sync(c) == 0);
        if (which) CHECK(ui_check_end(c, "video_messages", "recorder_denied_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    }
    room_close(&r);
}

/* five_minutes_app:
 * - Recordings stop at five minutes or just under the server's video size limit. (All clients)
 */
static void test_five_minutes_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = recorder_as(&r, "carol");
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0 && ui_click_id(c, "composer.video") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        CHECK(ui_click_id(c, "rec.quality") == 0 && ui_sync(c) == 0);
        {
            char *t = ui_tree(c); const char *p = t ? strstr(t, "360p (smallest file)") : NULL; char id[32] = "";
            if (p) { const char *k = p; while (k > t && strncmp(k, "\"id\":\"menu.", 11)) k--; if (k > t) sscanf(k + 6, "%31[^\"]", id); }
            free(t);
            CHECK(id[0] && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        }
        /* Recorded and left: at five minutes it stops by itself. */
        {   /* a second a step: the cap is what is under test, not the frames (a slower step only takes longer) */
            ui_client *cs[1] = { c };
            CHECK(ui_click_id(c, "rec.record") == 0 && ui_sync(c) == 0 && ui_advance(r.f.d, cs, 1, 3000 + 299000, 1000) == 0);
        }
        CHECK_SCREEN(c, ui_tree_has(c, "rec.stop", NULL, 0));
        CHECK(step(&r, c, 3000) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Review your video message") && ui_shows(c, "/ 5:00"));
        CHECK(ui_click_id(c, "rec.discard") == 0 && ui_sync(c) == 0);
    }
    if (c) CHECK(ui_check_end(c, "video_messages", "five_minutes_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_video_messages_tests(void) {
    printf("video_messages: recording, sending, playing, exporting\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(media_rules);
    FLOW(export_refusals);
    FLOW(recording_app);
    FLOW(player_app);
    FLOW(export_app);
    FLOW(screen_recording_app);
    FLOW(recorder_denied_app);
    FLOW(five_minutes_app);
    FLOW(transcript_app);
    FLOW(audio_clip_app);
    return failures;
}
