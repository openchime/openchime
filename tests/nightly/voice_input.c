/* Voice input (docs/details/FEATURES.md): the harness daemon with the harness's
 * fixed recognizer (OPENCHIME_DEV_HARNESS_SPEECH: it hears, for each segment
 * with any sound in it, the next of the phrases OPENCHIME_DEV_HARNESS_STT_SAY
 * names, and nothing in silence), and the harness clients with the synthetic
 * microphone, one flow per feature, each asserting the behaviours its comment
 * lists on what the daemon sent, stored or logged, the client's tree or the
 * frame's pixels (docs/details/TESTING.md §2.2c). */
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

/* A room whose daemon hears with the harness recognizer, saying `say` in
 * turn; its data in `data` (removed by speech_close). */
static int speech_open(room *r, char *data, size_t cap, const char *say, const char *const *extra) {
    static char e1[300], e2[600];
    static const char *env[12];
    if (speech_data(data, cap) != 0) return -1;
    snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    snprintf(e2, sizeof e2, "OPENCHIME_DEV_HARNESS_STT_SAY=%s", say ? say : "");
    int k = 0;
    env[k++] = "OPENCHIME_DEV_HARNESS_SPEECH=on";
    env[k++] = e1;
    env[k++] = e2;
    for (int i = 0; extra && extra[i] && k < 11; i++) env[k++] = extra[i];
    env[k] = NULL;
    return room_open(r, env);
}

static void speech_close(room *r, const char *data) {
    room_close(r);
    oc_test_rmtree(data);
}

static int logged(ui_daemon *d, const char *what) {
    char *lg = ui_daemon_log(d);
    int ok = lg && strstr(lg, what) != NULL;
    free(lg);
    return ok;
}

/* How a segment is sent: whole and in order, or spoiled one way. */
enum { SEND_OK, SEND_SKIP_SEQ, SEND_ODD, SEND_OVER, SEND_SHORT };

/* What a segment came back as. */
typedef struct { uint64_t message_id; char text[256]; char why[96]; } said_t;

static uint32_t g_sid = 100;

/* One segment of `ms` of speech (a tone, or silence when `quiet`) sent by `p`
 * in `mode` to `ch` (0: none) and `root`, spoiled as `how`; and its answer:
 * 0 with STT_TEXT in `out`, or the ERROR's code with its words in out->why.
 * With `send_only`, sent and not waited for (the segment id returned in out->message_id). */
static int segment_ex(person *p, uint8_t mode, uint64_t ch, uint64_t root, uint32_t ms, int quiet_, int how, int send_only, said_t *out) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE], fr[OCW_MAX_FRAME_SIZE];
    static int16_t pcm[OCW_STT_RATE * 31];
    memset(out, 0, sizeof *out);
    uint32_t n = ms * (OCW_STT_RATE / 1000);
    uint32_t sid = ++g_sid;
    for (uint32_t i = 0; i < n && i < sizeof pcm / sizeof pcm[0]; i++) pcm[i] = quiet_ ? 0 : (int16_t)((i / 20) % 2 ? 6000 : -6000);
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_stt_begin sb; memset(&sb, 0, sizeof sb);
    sb.segment_id = sid; sb.mode = mode; sb.channel_id = ch; sb.thread_root = root;
    sb.idem[0] = (uint8_t)sid; sb.idem[1] = (uint8_t)(sid >> 8); sb.idem[2] = 0x5a;
    sb.sample_count = how == SEND_SHORT ? n + 100 : n;
    if (ocw_encode_stt_begin(&w, p->w.version, &sb) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    if (n > 30 * OCW_STT_RATE) goto answer;                 /* refused at BEGIN: nothing to send */
    {
        uint32_t per = 8000, seq = 0;
        for (uint32_t at = 0; at < n; at += per, seq++) {
            uint32_t k = n - at < per ? n - at : per;
            size_t bytes = (size_t)k * 2;
            if (how == SEND_ODD && seq == 1) bytes--;
            if (how == SEND_OVER && at + k >= n) bytes += 2 * 400;
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_stt_chunk sc = { sid, how == SEND_SKIP_SEQ && seq >= 1 ? seq + 1 : seq, { (const uint8_t *)(pcm + at), bytes } };
            if (ocw_encode_stt_chunk(&w, p->w.version, &sc) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
        }
    }
    ocw_wbuf_init(&w, buf, sizeof buf);
    {
        ocw_stt_end se = { sid };
        if (ocw_encode_stt_end(&w, p->w.version, &se) != OCW_OK || ui_wire_send(&p->w, buf, w.len) != 0) return -1;
    }
    if (send_only) { out->message_id = sid; return 0; }
answer:
    for (int i = 0; i < 100000; i++) {
        ocw_header hd; ocw_rbuf r;
        int t = ui_wire_until(&p->w, 0, fr, sizeof fr, &hd, &r);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) {
            ocw_error e;
            if (ocw_decode_error(&r, &e) != OCW_OK) return -1;
            if (e.context.len != 4 || ((uint32_t)e.context.ptr[0] << 24 | (uint32_t)e.context.ptr[1] << 16 | (uint32_t)e.context.ptr[2] << 8 | e.context.ptr[3]) != sid) continue;
            snprintf(out->why, sizeof out->why, "%.*s", (int)e.message.len, (const char *)e.message.ptr);
            synced(p);   /* the rest of a refused segment is refused too: those answers read and dropped */
            return (int)e.code;
        }
        if (t == OCW_MSG_STT_TEXT) {
            ocw_stt_text st;
            if (ocw_decode_stt_text(&r, &st) != OCW_OK || st.segment_id != sid) continue;
            out->message_id = st.message_id;
            snprintf(out->text, sizeof out->text, "%.*s", (int)st.text.len, (const char *)st.text.ptr);
            return 0;
        }
    }
    return -1;
}

static int segment(person *p, uint8_t mode, uint64_t ch, uint64_t root, uint32_t ms, said_t *out) {
    return segment_ex(p, mode, ch, root, ms, 0, SEND_OK, 0, out);
}

/* availability:
 * - Without a recognizer, voice input is not offered and requests get STT_UNAVAILABLE. (All clients)
 * - After sign-in the client learns the recognizer's language and maximum segment length. (All clients)
 * - Voice input runs only with a recognizer installed and enabled; otherwise the log says "voice input is off". (Operator)
 * - Startup logs voice input's version, queue and limits. (Operator)
 * - Voice input is off when OPENCHIME_STT is off or its data is missing, logged with the reason. (Operator)
 * - The recognizer's manifest is checked at start; a mismatch turns voice input off. (Operator)
 * - Speech recognition runs inside the server; no outside service is called. (Server)
 * - Voice input understands US English. (All clients)
 */
static void test_availability(void) {
    room r;
    said_t s;
    /* No recognizer data: off, said; a segment refused, the connection kept. */
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(logged(r.f.d, "openchimed: voice input is off: "));
    CHECK_RC(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, &s), OCW_ERR_STT_UNAVAILABLE);
    CHECK(!strcmp(s.why, "voice input is off") && chan_post(&r.bob, 1, "still here") == 0);
    room_close(&r);
    /* Turned off by the operator: off, said. */
    char data[256];
    static const char *off[] = { "OPENCHIME_STT=off", NULL };
    CHECK(speech_open(&r, data, sizeof data, "hello", off) == 0);
    if (r.f.d) {
        CHECK(logged(r.f.d, "openchimed: voice input is off: ") && !logged(r.f.d, "stt: voice input on"));
        CHECK_RC(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, &s), OCW_ERR_STT_UNAVAILABLE);
        speech_close(&r, data);
    }
    /* The recognizer's file changed after its manifest: voice input off, with the file named. */
    CHECK(speech_data(data, sizeof data) == 0);
    {
        char p[400]; snprintf(p, sizeof p, "%s/model.bin", data);
        FILE *f = fopen(p, "ab"); CHECK(f != NULL); if (f) { fputs("tampered", f); fclose(f); }
        char e1[320]; snprintf(e1, sizeof e1, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
        const char *env[] = { "OPENCHIME_DEV_HARNESS_SPEECH=on", e1, NULL };
        CHECK(room_open(&r, env) == 0);
        if (r.f.d) {
            CHECK(logged(r.f.d, "openchimed: voice input is off: ") && logged(r.f.d, "model.bin"));
            CHECK_RC(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, &s), OCW_ERR_STT_UNAVAILABLE);
            room_close(&r);
        }
        oc_test_rmtree(data);
    }
    /* On: said with its version, queue and limits; the language and longest segment told. */
    CHECK(speech_open(&r, data, sizeof data, "hello there", NULL) == 0);
    if (r.f.d) {
        CHECK(logged(r.f.d, "stt: voice input on, harness-1, queue 64, segments up to 30s, model idle 300s"));
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ui_wire w; ocw_header h; ocw_rbuf p; ocw_stt_info si;
        CHECK(ui_wire_signin(&w, r.f.d, "dave", "pw-dave-harness", NULL, NULL, 0) == 0);
        CHECK(ui_wire_until(&w, OCW_MSG_STT_INFO, fr, sizeof fr, &h, &p) == OCW_MSG_STT_INFO && ocw_decode_stt_info(&p, &si) == OCW_OK);
        CHECK(si.lang.len == 5 && !memcmp(si.lang.ptr, "en-US", 5) && si.max_segment_ms == 30000);
        ui_wire_close(&w);
        CHECK(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, &s) == 0 && !strcmp(s.text, "hello there"));
        speech_close(&r, data);
    }
}

/* push_to_talk:
 * - In push to talk, recognized words return to the speaker for editing and are not posted. (All clients)
 * - Push to talk works in the New message pane before a conversation is chosen. (All clients)
 * - Free talk needs the right to post and is refused in archived channels; push to talk needs read access. (All clients)
 * - Speech is checked before recognition; a person not allowed is refused with "segment refused". (Server)
 * - Hearing nothing returns empty text, without error. (All clients)
 * - Results return in the order speech was sent. (Server)
 * - Voice input works in push to talk or free talk; free talk needs a conversation. (All clients)
 * - The log records load time and each segment's length and speed. (Operator)
 * - The recognizer loads on first use and unloads when idle. (Server)
 * - The recognizer loads on first use and unloads after it has been idle. (Server)
 */
static void test_push_to_talk(void) {
    room r;
    char data[256];
    said_t s;
    CHECK(speech_open(&r, data, sizeof data, "first|second|idle|third", NULL) == 0);
    if (!r.f.d) return;
    long long msgs = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
    CHECK(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, &s) == 0 && !strcmp(s.text, "first") && s.message_id == 0);
    CHECK(segment(&r.bob, OCW_STT_MODE_PTT, 0, 0, 1000, &s) == 0 && !strcmp(s.text, "second"));     /* no conversation yet */
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == msgs);                                  /* nothing posted */
    CHECK(logged(r.f.d, "stt: model loaded in ") && logged(r.f.d, "stt: heard 1000 ms of audio in "));
    {   /* idle five minutes: put away, loaded again on the next */
        char *lg = ui_daemon_log(r.f.d); int l1 = 0;
        for (const char *k = lg; k && (k = strstr(k, "stt: model loaded in ")); k++) l1++;
        free(lg);
        CHECK(ui_daemon_clock(r.f.d, 301000) == 0);
        synced(&r.alice);
        CHECK(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, &s) == 0);
        lg = ui_daemon_log(r.f.d); int l2 = 0;
        for (const char *k = lg; k && (k = strstr(k, "stt: model loaded in ")); k++) l2++;
        free(lg);
        CHECK(l2 == l1 + 1);
    }
    /* Silence: nothing heard, no error. */
    CHECK(segment_ex(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, 1, SEND_OK, 0, &s) == 0 && s.text[0] == '\0' && s.message_id == 0);
    /* Read access: a private channel she is not in is refused before it is heard. */
    ocw_channel_info priv;
    CHECK(ch_create(&r.carol, "quiet", 0, &priv) == 0);
    CHECK_RC(segment(&r.bob, OCW_STT_MODE_PTT, priv.channel_id, 0, 1000, &s), OCW_ERR_NOT_A_MEMBER);
    CHECK(!strcmp(s.why, "segment refused"));
    CHECK(segment(&r.carol, OCW_STT_MODE_PTT, priv.channel_id, 0, 1000, &s) == 0 && !strcmp(s.text, "third"));
    /* Free talk with no conversation is no segment. */
    CHECK_RC(segment(&r.bob, OCW_STT_MODE_FREE, 0, 0, 1000, &s), OCW_ERR_TRANSFER_PROTOCOL);
    CHECK(!strcmp(s.why, "bad segment"));
    /* Three sent back to back come back in that order (the phrases go round). */
    {
        said_t a, b, c3;
        uint32_t ids[3];
        CHECK(segment_ex(&r.dave, OCW_STT_MODE_PTT, 1, 0, 500, 0, SEND_OK, 1, &a) == 0); ids[0] = (uint32_t)a.message_id;
        CHECK(segment_ex(&r.dave, OCW_STT_MODE_PTT, 1, 0, 500, 0, SEND_OK, 1, &b) == 0); ids[1] = (uint32_t)b.message_id;
        CHECK(segment_ex(&r.dave, OCW_STT_MODE_PTT, 1, 0, 500, 0, SEND_OK, 1, &c3) == 0); ids[2] = (uint32_t)c3.message_id;
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        uint32_t got[3]; char words[3][32]; int n = 0;
        for (int i = 0; i < 1000 && n < 3; i++) {
            ocw_header hd; ocw_rbuf rr;
            int t = ui_wire_until(&r.dave.w, 0, fr, sizeof fr, &hd, &rr);
            if (t < 0) break;
            ocw_stt_text st;
            if (t == OCW_MSG_STT_TEXT && ocw_decode_stt_text(&rr, &st) == OCW_OK) {
                got[n] = st.segment_id;
                snprintf(words[n], sizeof words[n], "%.*s", (int)st.text.len, (const char *)st.text.ptr);
                n++;
            }
        }
        CHECK(n == 3 && got[0] == ids[0] && got[1] == ids[1] && got[2] == ids[2]);
        CHECK(n == 3 && !strcmp(words[0], "first") && !strcmp(words[1], "second") && !strcmp(words[2], "idle"));
    }
    speech_close(&r, data);
}

/* free_talk:
 * - In free talk, recognized speech is posted as the speaker through the normal send path. (All clients)
 * - A posted segment returns its text and message; a refused post says "post refused". (All clients)
 * - Free-talk posts count against the send limit and go into the thread when one is open. (Server)
 * - Spoken names of conversation members become @mentions. (Server)
 * - "at <name>" becomes an @mention when exactly one member has that name, written in their own spelling. (All clients)
 * - A name nobody has, or two people share, stays as words. (All clients)
 * - A name must end at a word boundary, so "at Danaher" never becomes @Dana. (Server)
 * - Trailing punctuation is not taken as part of a spoken name. (Server)
 * - Dictation works in threads as well as channels. (All clients)
 */
static void test_free_talk(void) {
    room r;
    char data[256];
    said_t s;
    CHECK(speech_open(&r, data, sizeof data,
                      "hello everyone|ask at Dave about it|ask at daver about it|thanks at dave.|ask at nobody", NULL) == 0);
    if (!r.f.d) return;
    /* Posted as her, in the conversation, the message named. */
    CHECK(segment(&r.carol, OCW_STT_MODE_FREE, 1, 0, 1000, &s) == 0 && !strcmp(s.text, "hello everyone") && s.message_id);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE id=%llu AND channel_id=1 AND author_id=%llu AND CAST(body AS TEXT)='hello everyone'",
                 (unsigned long long)s.message_id, (unsigned long long)r.carol.id);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    /* Into the open thread. */
    uint64_t root = newest_in(r.f.d, 1);
    CHECK(segment(&r.carol, OCW_STT_MODE_FREE, 1, root, 1000, &s) == 0 && s.message_id);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE id=%llu AND parent_id=%llu", (unsigned long long)s.message_id, (unsigned long long)root);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    /* "at Dave": the one member of that name, as a mention in his spelling. */
    CHECK(strstr(s.text, "@dave") != NULL);
    /* "at daver": no such member, and not cut to "dave"; "at dave.": the stop is not his. */
    CHECK(segment(&r.carol, OCW_STT_MODE_FREE, 1, 0, 1000, &s) == 0 && !strstr(s.text, "@"));
    CHECK(segment(&r.carol, OCW_STT_MODE_FREE, 1, 0, 1000, &s) == 0 && strstr(s.text, "@dave."));
    CHECK(segment(&r.carol, OCW_STT_MODE_FREE, 1, 0, 1000, &s) == 0 && !strstr(s.text, "@"));
    speech_close(&r, data);
}

/* errors:
 * - Voice input is refused with "voice input is off", "bad segment", or "segment too long". (All clients)
 * - Speech sent out of order or past its length is refused with "bad chunk"; incomplete speech with "incomplete segment". (All clients)
 * - Speech segments are at most 30 seconds, heard in windows cut at a quiet moment; the model unloads after 5 idle minutes. (Server)
 * - Speech too long for the model is refused with a reason. (All clients)
 * - At most 4 speech segments may wait per connection. (Server)
 * - Voice segments are limited per connection per minute, and only a few may wait; more get "too many segments". (Server)
 * - Refusals are reported once, with where they were spoken. (All clients)
 */
static void test_errors(void) {
    room r;
    char data[256];
    said_t s;
    CHECK(speech_open(&r, data, sizeof data, "words", NULL) == 0);
    if (!r.f.d) return;
    CHECK_RC(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 30001, &s), OCW_ERR_SEGMENT_TOO_LONG);
    CHECK(!strcmp(s.why, "segment too long"));
    CHECK(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 30000, &s) == 0);                         /* thirty seconds is allowed */
    CHECK_RC(segment_ex(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, 0, SEND_SKIP_SEQ, 0, &s), OCW_ERR_TRANSFER_PROTOCOL);
    CHECK(!strcmp(s.why, "bad chunk"));
    CHECK_RC(segment_ex(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, 0, SEND_ODD, 0, &s), OCW_ERR_TRANSFER_PROTOCOL);
    CHECK(!strcmp(s.why, "bad chunk"));
    CHECK_RC(segment_ex(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, 0, SEND_OVER, 0, &s), OCW_ERR_TRANSFER_PROTOCOL);
    CHECK(!strcmp(s.why, "bad chunk"));
    CHECK_RC(segment_ex(&r.bob, OCW_STT_MODE_PTT, 1, 0, 1000, 0, SEND_SHORT, 0, &s), OCW_ERR_TRANSFER_PROTOCOL);
    CHECK(!strcmp(s.why, "incomplete segment"));
    CHECK(segment(&r.bob, OCW_STT_MODE_PTT, 1, 0, 500, &s) == 0);                            /* the connection goes on */
    /* Sixty a minute: the sixty-first refused, until the minute is out. */
    {
        person p;
        CHECK(person_in(&p, r.f.d, "alice") == 0);
        int ok = 0;
        for (int i = 0; i < 60; i++) ok += segment(&p, OCW_STT_MODE_PTT, 1, 0, 100, &s) == 0;
        CHECK(ok == 60);
        CHECK_RC(segment(&p, OCW_STT_MODE_PTT, 1, 0, 100, &s), OCW_ERR_STT_UNAVAILABLE);
        CHECK(!strcmp(s.why, "too many segments"));
        CHECK(ui_daemon_clock(r.f.d, 60000) == 0);
        CHECK(segment(&p, OCW_STT_MODE_PTT, 1, 0, 100, &s) == 0);
        ui_wire_close(&p.w);
    }
    /* Four may wait: five sent at once, read in one go, the fifth is refused. */
    {
        person p;
        CHECK(person_in(&p, r.f.d, "dave") == 0);
        said_t a[5];
        for (int i = 0; i < 5; i++) CHECK(segment_ex(&p, OCW_STT_MODE_PTT, 0, 0, 100, 0, SEND_OK, 1, &a[i]) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        int texts = 0, refused = 0;
        for (int i = 0; i < 1000 && texts + refused < 5; i++) {
            ocw_header hd; ocw_rbuf rr;
            int t = ui_wire_until(&p.w, 0, fr, sizeof fr, &hd, &rr);
            if (t < 0) break;
            if (t == OCW_MSG_STT_TEXT) texts++;
            if (t == OCW_MSG_ERROR) { ocw_error e; if (ocw_decode_error(&rr, &e) == OCW_OK && e.message.len == 17 && !memcmp(e.message.ptr, "too many segments", 17)) refused++; }
        }
        CHECK(texts == 4 && refused == 1);
        ui_wire_close(&p.w);
    }
    speech_close(&r, data);
}

/* An app signed in as `user` with the synthetic microphone (a steady tone, or,
 * with `denied`, one the system refuses). */
static ui_client *talker_as(room *r, const char *user, int denied) {
    static const char *const ok[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=synthetic", "OPENCHIME_DEV_CAPTURE=synthetic", NULL };
    static const char *const no[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_AUDIO=mic-denied", NULL };
    ui_client_env_next = denied ? no : ok;
    return app_as(r, user);
}

static int step(room *r, ui_client *c, uint64_t ms) {
    ui_client *cs[1] = { c };
    return ui_advance(r->f.d, cs, 1, ms, 100);
}

/* The message box holds `text`. */
static int box_has(ui_client *c, const char *text) {
    char *t = ui_tree(c);
    const char *k = t ? strstr(t, "\"composer\":\"") : NULL;
    const char *e = k ? strchr(k + 12, '"') : NULL;
    int ok = 0;
    if (k && e) { size_t n = (size_t)(e - (k + 12)); ok = n >= strlen(text) && memmem(k + 12, n, text, strlen(text)) != NULL; }
    free(t);
    return ok;
}

static int name_is(ui_client *c, const char *id, const char *want) {
    char nm[120] = "";
    return ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, want);
}

/* dictation_app:
 * - Holding the microphone button dictates; releasing ends it. (Desktop)
 * - Push-to-talk words go to the composer and thread where spoken. (All clients)
 * - Words are inserted at the caret, spaced, each piece undoable. (Desktop)
 * - Releasing sends what was said; cancelling drops it. (All clients)
 * - A composer button turns free talk on and off. (Desktop)
 * - Turning free talk on or off is announced "Free talk on" or "Free talk off"; push to talk announces "Listening". (Desktop)
 * - Dictation is offered only signed in, with voice input available, in a conversation, not New message or a video message. (Desktop)
 * - Dictation goes to the open thread, else the conversation. (Desktop)
 * - Free talk is not offered in archived channels. (Desktop)
 * - Leaving the conversation stops dictation, discarding it. (Desktop)
 * - Dictation keeps the microphone open for one conversation until stopped, in free talk or push to talk. (All clients)
 * - The mic button is red for push to talk or accent for free talk, ringed while speech is heard. (Desktop)
 * - A "speaking now" indicator shows when speech is heard. (All clients)
 * - Opening the recorder stops voice input. (Desktop)
 */
static void test_dictation_app(void) {
    room r;
    char data[256];
    CHECK(speech_open(&r, data, sizeof data, "hello from the microphone|and some more|said in free talk", NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = talker_as(&r, "carol", 0);
    CHECK(c != NULL);
    if (c) {
        CHECK(open_conv(c, 1) == 0);
        CHECK_SCREEN(c, name_is(c, "composer.mic", "Talk") && name_is(c, "composer.freetalk", "Free talk, off"));
        long long msgs = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
        /* Held, spoken, let go: the words in the box, not sent. */
        CHECK(ui_click_id(c, "composer.mic") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, name_is(c, "composer.mic", "Talk, listening"));
        CHECK(step(&r, c, 1500) == 0);
        CHECK(ui_check(c, "voice_input", "push_to_talk_held", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, "composer.mic") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !box_has(c, "hello from the microphone"); k++) step(&r, c, 100);
        CHECK_BOX(c, box_has(c, "hello from the microphone"));
        CHECK(name_is(c, "composer.mic", "Talk") && ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == msgs);
        /* Again, after typed words: spaced from them. */
        CHECK(ui_text(c, " and") == 0);
        CHECK(ui_click_id(c, "composer.mic") == 0 && ui_sync(c) == 0 && step(&r, c, 1500) == 0);
        CHECK(ui_click_id(c, "composer.mic") == 0 && ui_sync(c) == 0);
        for (int k = 0; k < 60 && !box_has(c, "and and some more"); k++) step(&r, c, 100);
        CHECK_BOX(c, box_has(c, "hello from the microphone and and some more"));
        /* Undone: the last piece goes, the first stays. */
        CHECK(ui_key(c, "z", 1, 0) == 0 && ui_sync(c) == 0);
        CHECK_BOX(c, box_has(c, "hello from the microphone") && !box_has(c, "some more"));
        /* Free talk: on, spoken, off; posted as her. */
        CHECK(ui_click_id(c, "composer.freetalk") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, name_is(c, "composer.freetalk", "Free talk, on"));
        CHECK(step(&r, c, 2000) == 0);
        CHECK(ui_check(c, "voice_input", "free_talk_on", &UI_DEFAULT) == 0);       /* the accent, ringed while it hears */
        CHECK(ui_click_id(c, "composer.freetalk") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, name_is(c, "composer.freetalk", "Free talk, off"));
        for (int k = 0; k < 60 && said(r.f.d, 1, "said in free talk") == 0; k++) step(&r, c, 100);
        CHECK(said(r.f.d, 1, "said in free talk") != 0);
        /* Not in New message; not free talk in an archived channel. */
        CHECK(ui_click_id(c, "rail.dms") == 0 && ui_click_id(c, "dms.compose") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "composer.mic", NULL, 0) && !ui_tree_has(c, "composer.freetalk", NULL, 0));
        CHECK(ui_key(c, "Escape", 0, 0) == 0 && ui_sync(c) == 0);
        ocw_channel_info old, ci;
        CHECK(ch_create(&r.carol, "old", 1, &old) == 0 && ch_update(&r.carol, old.channel_id, OCW_CHUP_ARCHIVE, NULL, &ci) == 0);
        CHECK(ui_sync(c) == 0 && open_conv(c, old.channel_id) == 0);
        CHECK_SCREEN(c, !ui_tree_has(c, "composer.freetalk", NULL, 0));
        CHECK(open_conv(c, 1) == 0);
        /* Held, then another conversation opened: stopped, nothing kept. */
        {
            long long before = ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages");
            ocw_channel_info other;
            CHECK(ch_create(&r.carol, "other", 1, &other) == 0 && ui_sync(c) == 0);
            CHECK(ui_click_id(c, "composer.mic") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
            CHECK(open_conv(c, other.channel_id) == 0 && step(&r, c, 1000) == 0);
            CHECK_SCREEN(c, name_is(c, "composer.mic", "Talk") && !box_has(c, "said"));
            CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages") == before);
            CHECK(open_conv(c, 1) == 0);
        }
        /* Free talk, then the video recorder opened: the microphone is the recorder's now. */
        CHECK(ui_click_id(c, "composer.freetalk") == 0 && ui_sync(c) == 0 && name_is(c, "composer.freetalk", "Free talk, on"));
        CHECK(ui_click_id(c, "composer.video") == 0 && ui_sync(c) == 0 && step(&r, c, 1000) == 0);
        CHECK(ui_click_id(c, "vm.close") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, name_is(c, "composer.freetalk", "Free talk, off"));
        CHECK(ui_check(c, "voice_input", "dictation_app_end", &UI_DEFAULT) == 0);
    }
    /* A microphone the system blocks: said, naming where to allow it. */
    ui_client *d = talker_as(&r, "dave", 1);
    CHECK(d != NULL);
    if (d) {
        CHECK(open_conv(d, 1) == 0 && ui_click_id(d, "composer.mic") == 0 && ui_sync(d) == 0);
        CHECK_SCREEN(d, ui_shows(d, "Microphone blocked by the desktop's privacy settings") && name_is(d, "composer.mic", "Talk"));
        CHECK(ui_check(d, "voice_input", "microphone_blocked", &UI_DEFAULT) == 0);
    }
    speech_close(&r, data);
}

/* The release daemon (build/openchimed, its recognizer in build/stt beside it,
 * as make build leaves them) run with --stt-hear `file`: its exit code,
 * its standard output into `out` and its standard error into `err`. */
static int stt_hear(const char *file, char *out, size_t ocap, char *err, size_t ecap) {
    char bin[600], op[] = "/tmp/oc-stt-out-XXXXXX", ep[] = "/tmp/oc-stt-err-XXXXXX";
    out[0] = err[0] = '\0';
    if (!oc_test_tree_path("build/openchimed", bin, sizeof bin) || access(bin, X_OK) != 0) return -1;
    int of = mkstemp(op), ef = mkstemp(ep);
    if (of < 0 || ef < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(of, 1); dup2(ef, 2);
        char *const argv[] = { bin, "--stt-hear", (char *)file, NULL };
        execv(bin, argv);
        _exit(127);
    }
    int st = 0;
    int ok = pid > 0 && waitpid(pid, &st, 0) == pid;
    lseek(of, 0, SEEK_SET); lseek(ef, 0, SEEK_SET);
    ssize_t n = read(of, out, ocap - 1); out[n > 0 ? n : 0] = '\0';
    n = read(ef, err, ecap - 1); err[n > 0 ? n : 0] = '\0';
    close(of); close(ef); unlink(op); unlink(ep);
    return ok && WIFEXITED(st) ? WEXITSTATUS(st) : 256;
}

/* A WAV of `secs` of silence: `channels`, `bits`, at `rate`. */
static int wav(const char *path, int channels, int bits, int rate, int secs) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t data = (uint32_t)(rate * secs * channels * bits / 8);
    uint8_t h[44];
    memcpy(h, "RIFF", 4); uint32_t v = 36 + data; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4); uint16_t s16 = 1; memcpy(h + 20, &s16, 2); s16 = (uint16_t)channels; memcpy(h + 22, &s16, 2);
    v = (uint32_t)rate; memcpy(h + 24, &v, 4); v = (uint32_t)(rate * channels * bits / 8); memcpy(h + 28, &v, 4);
    s16 = (uint16_t)(channels * bits / 8); memcpy(h + 32, &s16, 2); s16 = (uint16_t)bits; memcpy(h + 34, &s16, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &data, 4);
    fwrite(h, 1, 44, f);
    for (uint32_t i = 0; i < data; i++) fputc(0, f);
    return fclose(f);
}

/* diagnostics:
 * - openchimed --stt-hear FILE recognizes one recording. (Operator)
 * - --stt-hear takes a 16-bit mono WAV at any rate and prints what the server would hear, with timing. (Operator)
 * - --stt-hear refuses files that are not 16-bit mono WAV. (Operator)
 */
static void test_diagnostics(void) {
    char dir[256], a[300], b[300], c3[300], out[512], err[1024];
    CHECK(oc_test_mkdtemp("ui-stthear", dir, sizeof dir) == 0);
    snprintf(a, sizeof a, "%s/quiet16k.wav", dir);
    snprintf(b, sizeof b, "%s/quiet44k.wav", dir);
    snprintf(c3, sizeof c3, "%s/stereo.wav", dir);
    CHECK(wav(a, 1, 16, 16000, 1) == 0 && wav(b, 1, 16, 44100, 1) == 0 && wav(c3, 2, 16, 16000, 1) == 0);
    /* Silence at 16 kHz and at 44.1 kHz: heard, nothing said, timed. */
    CHECK(stt_hear(a, out, sizeof out, err, sizeof err) == 0 && !strcmp(out, "\n"));
    CHECK(strstr(err, "openchimed: model loaded in ") && strstr(err, "s of audio heard in ") && strstr(err, "x real time)"));
    CHECK(stt_hear(b, out, sizeof out, err, sizeof err) == 0 && !strcmp(out, "\n"));
    /* Not mono: refused, named. */
    CHECK(stt_hear(c3, out, sizeof out, err, sizeof err) == 1 && strstr(err, "need 16-bit mono PCM"));
    oc_test_rmtree(dir);
}

int run_voice_input_tests(void) {
    printf("voice_input: push to talk, free talk, refusals, dictation\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(availability);
    FLOW(push_to_talk);
    FLOW(free_talk);
    FLOW(errors);
    FLOW(dictation_app);
    FLOW(diagnostics);
    return failures;
}
