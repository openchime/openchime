/* Compliance and data (docs/details/FEATURES.md): message, call, recording and
 * audit retention, against the harness daemon with its clock moved by the
 * flow, its summaries through the driver's stand-in (stubsummary.h) and its
 * read-aloud through the harness engine, each flow asserting the behaviours
 * its comment lists on what the daemon stored, kept, removed, audited or
 * answered (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "stubsummary.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocw/protocol.h"


static long long q(ui_daemon *d, const char *fmt, unsigned long long a) {
    char sql[500];
    snprintf(sql, sizeof sql, fmt, a);
    return ui_db_int(d, sql);
}

/* `ms` of the daemon's time, then a few storage passes' worth. */
static void days_pass(room *r, uint64_t ms) {
    const uint64_t step = 5ull * 60 * 1000;                                       /* the storage pass's interval */
    ui_daemon_clock(r->f.d, ms);
    synced(&r->alice);
    for (int k = 0; k < 4; k++) { ui_daemon_clock(r->f.d, step); synced(&r->alice); }   /* a pass, and the reclaim it asked for */
}


/* CALL_START from `ch` by `p` asking `who`: the call's id, or 0. */
static uint64_t call_from(room *r, person *p, uint64_t ch, uint64_t who) {
    static uint8_t buf[512];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_start cs; memset(&cs, 0, sizeof cs);
    cs.from_channel = ch; cs.subject = ocw_slice_str("Planning");
    for (unsigned i = 0; i < OCW_CALL_DEVICE_KEY_LEN; i++) cs.device_key[i] = (uint8_t)(p->id * 31 + i + 1);
    cs.codecs = OCW_CALL_CODEC_VP9; cs.n_invite = 1; cs.invite = &who;
    if (ocw_encode_call_start(&w, p->w.version, &cs) != OCW_OK || quiet(p, buf, w.len) != 0) return 0;
    return (uint64_t)ui_db_int(r->f.d, "SELECT MAX(id) FROM calls");
}

static int call_join(person *p, uint64_t call) {
    uint8_t buf[128]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_join cj; memset(&cj, 0, sizeof cj);
    cj.call_id = call; cj.codecs = OCW_CALL_CODEC_VP9;
    for (unsigned i = 0; i < OCW_CALL_DEVICE_KEY_LEN; i++) cj.device_key[i] = (uint8_t)(p->id * 31 + i + 2);
    return ocw_encode_call_join(&w, p->w.version, &cj) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int call_record(person *p, uint64_t call, uint8_t on) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_record m = { call, on };
    return ocw_encode_call_record(&w, p->w.version, &m) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

static int call_end(person *p, uint64_t call) {
    uint8_t buf[32]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_call_end m = { call };
    return ocw_encode_call_end(&w, p->w.version, &m) == OCW_OK ? quiet(p, buf, w.len) : -1;
}

/* message_retention:
 * - Messages older than the workspace's retention period are deleted. (Operator)
 * - Messages older than the configured days are deleted; a thread goes only when its newest reply is past the age too. (Operator)
 * - OPENCHIME_RETENTION_DAYS (0 keeps forever, up to 36,500) sets how long messages are kept, with their files, search entries, pins, reactions and summaries. (Operator)
 * - An aged message takes its search entries, summaries and read-aloud audio; its files are reclaimed. (Server)
 * - A forward keeps its excerpt until the forward itself ages out. (Server)
 * - A call's message in its conversation stays until it ages itself, naming no call. (All clients)
 * - A message's audio is removed when the message ages out. (Server)
 */
static void test_message_retention(void) {
    char data[300];
    stub_summary *st = stub_summary_start();
    CHECK(st != NULL && speech_data(data, sizeof data) == 0);
    if (!st) return;
    stub_summary_standing(st, "Overview: [1] Apples were discussed.\n## Apples\n[1] Apples were discussed.\n- [1] Apples.");
    static char e_sum[300], e_speech[400];
    char base[200];
    snprintf(base, sizeof base, "%s", stub_summary_url(st));
    char *cut = strstr(base, "/chat/completions");
    if (cut) *cut = '\0';
    snprintf(e_sum, sizeof e_sum, "OPENCHIME_SUMMARY=cloud:%s,stub-model", base);
    snprintf(e_speech, sizeof e_speech, "OPENCHIME_DEV_HARNESS_SPEECH_DATA=%s", data);
    const char *env[] = { "OPENCHIME_RETENTION_DAYS=1", e_sum, "OPENCHIME_SUMMARY_API_KEY=stub-key",
                          "OPENCHIME_DEV_HARNESS_SPEECH=on", e_speech, "OPENCHIME_DEV_CALL_MAX=4", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) { stub_summary_stop(st); oc_test_rmtree(data); return; }
    uint8_t buf[512]; ocw_wbuf w;
    /* Today: a message with its reaction, pin, search entry, rendering and summary; a file; a thread; two calls. */
    CHECK(chan_post(&r.carol, 1, "old words about apples") == 0);
    uint64_t a = newest_in(r.f.d, 1);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_react rc; memset(&rc, 0, sizeof rc); rc.channel_id = 1; rc.message_id = a; rc.emoji = ocw_slice_str("\xF0\x9F\x8D\x8E"); rc.op = OCW_REACT_ADD;
    CHECK(ocw_encode_react(&w, r.bob.w.version, &rc) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pin pn = { 1, a, 1 };
    CHECK(ocw_encode_pin(&w, r.bob.w.version, &pn) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    uint64_t att = 0;
    CHECK(upload_as(&r.carol, 1, "apples.txt", "text/plain", "apples", 6, &att) == 0 && att);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send sd; memset(&sd, 0, sizeof sd);
    sd.channel_id = 1; sd.idem[0] = 0x61; sd.body = ocw_slice_str("the apples file"); sd.n_attach = 1; sd.attach_ids[0] = att;
    CHECK(ocw_encode_send(&w, r.carol.w.version, &sd) == OCW_OK && quiet(&r.carol, buf, w.len) == 0);
    CHECK(chan_post(&r.dave, 1, "a thread root") == 0);
    uint64_t root = newest_in(r.f.d, 1);
    CHECK(chan_reply(&r.carol, 1, root, 0, "an early reply") == 0);
    {   /* read aloud */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_audio_get g = { a };
        CHECK(ocw_encode_audio_get(&w, r.bob.w.version, &g) == OCW_OK && ui_wire_send(&r.bob.w, buf, w.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ocw_header h; ocw_rbuf rr;
        CHECK(ui_wire_until(&r.bob.w, OCW_MSG_AUDIO_END, fr, sizeof fr, &h, &rr) == OCW_MSG_AUDIO_END);
    }
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM rendered_audio_uses WHERE message_id=%llu", a) == 1);
    long long renders = ui_db_int(r.f.d, "SELECT COUNT(*) FROM rendered_audio");      /* the message's, and the voices' auditions */
    {   /* summarized */
        ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_summarize m = { 77, 1, OCW_SUM_TODAY, 0, 0, 0, 0 };
        CHECK(ocw_encode_summarize(&w, r.dave.w.version, &m) == OCW_OK && ui_wire_send(&r.dave.w, buf, w.len) == 0);
        static uint8_t fr[OCW_MAX_FRAME_SIZE];
        ocw_header h; ocw_rbuf rr;
        CHECK(ui_wire_until(&r.dave.w, OCW_MSG_SUMMARY, fr, sizeof fr, &h, &rr) == OCW_MSG_SUMMARY);
    }
    long long node = ui_db_int(r.f.d, "SELECT MAX(id) FROM summary_nodes");       /* the summary built on it */
    CHECK(node >= 1);
    /* An ended call with its people, timeline, a recording tried, its chat; a reply under its message. */
    uint64_t call = call_from(&r, &r.bob, 1, r.carol.id);
    CHECK(call > 0 && call_join(&r.carol, call) == 0);
    uint64_t chat = (uint64_t)q(r.f.d, "SELECT COALESCE((SELECT id FROM channels WHERE call_id=%llu),0)", call);
    CHECK(chat > 0 && chan_post(&r.bob, chat, "said in the call") == 0);
    CHECK(call_record(&r.bob, call, 1) == 0 && call_record(&r.bob, call, 0) == 0);
    for (int k = 0; k < 100 && q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu AND state IN ('recording','processing')", call) != 0; k++) {
        ui_daemon_clock(r.f.d, 100); synced(&r.bob);
    }
    CHECK(call_end(&r.bob, call) == 0);
    uint64_t callmsg = (uint64_t)q(r.f.d, "SELECT COALESCE((SELECT id FROM messages WHERE call_id=%llu AND channel_id=1),0)", call);
    CHECK(callmsg > 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu", call) >= 2 && q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu", call) >= 2 &&
          q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu", call) == 1);
    /* Twelve hours on: a forward of the message; twenty: the thread and the call's message answered. */
    days_pass(&r, DAY_MS / 2);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_send fw; memset(&fw, 0, sizeof fw);
    fw.channel_id = 1; fw.idem[0] = 0x62; fw.body = ocw_slice_str("see this"); fw.src_channel = 1; fw.src_message = a;
    CHECK(ocw_encode_send(&w, r.dave.w.version, &fw) == OCW_OK && quiet(&r.dave, buf, w.len) == 0);
    uint64_t fwd = newest_in(r.f.d, 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM forwards WHERE message_id=%llu AND excerpt LIKE '%%apples%%'", fwd) == 1);
    days_pass(&r, DAY_MS / 3);
    CHECK(chan_reply(&r.carol, 1, root, 0, "a late reply") == 0 && chan_reply(&r.dave, 1, callmsg, 0, "about that call") == 0);
    /* A day after the first: the message and what it carried gone; the file let go; the forward kept; the thread kept; the call gone, its message kept naming none. */
    days_pass(&r, DAY_MS / 6 + DAY_MS / 48);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM messages WHERE id=%llu", a) == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages_fts WHERE messages_fts MATCH 'apples'") <= 1);   /* the forward's own words aside */
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM reactions WHERE message_id=%llu", a) == 0 && q(r.f.d, "SELECT COUNT(*) FROM pins WHERE message_id=%llu", a) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM rendered_audio_uses WHERE message_id=%llu", a) == 0 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM rendered_audio") == renders - 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM summary_nodes WHERE id=%llu", (unsigned long long)node) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND message_id IS NOT NULL", att) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM forwards WHERE message_id=%llu AND excerpt LIKE '%%apples%%'", fwd) == 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM messages WHERE id=%llu OR parent_id=%llu", root) >= 1);
    {
        char sql[300];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM messages WHERE id=%llu OR parent_id=%llu", (unsigned long long)root, (unsigned long long)root);
        CHECK(ui_db_int(r.f.d, sql) == 3);
    }
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu", call) == 0 && q(r.f.d, "SELECT COUNT(*) FROM call_participants WHERE call_id=%llu", call) == 0 &&
          q(r.f.d, "SELECT COUNT(*) FROM call_events WHERE call_id=%llu", call) == 0 && q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu", call) == 0 &&
          q(r.f.d, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu", chat) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM messages WHERE id=%llu AND call_id IS NULL", callmsg) == 1);
    /* Another day: the file's bytes reclaimed; the forward gone; the thread and the call's message gone with their last replies. */
    days_pass(&r, DAY_MS);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND reclaimed_at_ms > 0", att) == 1);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM forwards WHERE message_id=%llu", fwd) == 0 && q(r.f.d, "SELECT COUNT(*) FROM messages WHERE id=%llu", fwd) == 0);
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM messages WHERE id=%llu", root) == 0 && q(r.f.d, "SELECT COUNT(*) FROM messages WHERE id=%llu", callmsg) == 0);
    room_close(&r);
    stub_summary_stop(st);
    oc_test_rmtree(data);
}

/* retention_settings:
 * - A change to the retention setting is audited at start with its old and new values. (Operator)
 * - OPENCHIME_RETENTION_DAYS (0 keeps forever, up to 36,500) sets how long messages are kept, with their files, search entries, pins, reactions and summaries. (Operator)
 */
static void test_retention_settings(void) {
    /* Past its range: the daemon does not start, and says why. */
    {
        static const char *bad[] = { "OPENCHIME_RETENTION_DAYS=36501", NULL };
        ui_daemon *x = ui_daemon_run(bad, NULL);
        CHECK(x && !ui_daemon_served(x) && ui_daemon_exit_code(x) != 0 && ui_daemon_logged(x, "OPENCHIME_RETENTION_DAYS"));
        ui_daemon_stop(x);
    }
    /* 0: kept forever; then 30, then 7, each change audited with its old and new. */
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "kept for good") == 0);
    days_pass(&r, 400 * DAY_MS);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='kept for good'") == 1);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='retention.change'") == 0);
    static const char *thirty[] = { "OPENCHIME_RETENTION_DAYS=30", NULL }, *seven[] = { "OPENCHIME_RETENTION_DAYS=7", NULL }, *max[] = { "OPENCHIME_RETENTION_DAYS=36500", NULL };
    ui_daemon_end(r.f.d);
    CHECK(ui_daemon_restart(r.f.d, thirty) == 0 && person_in(&r.alice, r.f.d, "alice") == 0);
    CHECK(db_is(r.f.d, "SELECT detail FROM audit_log WHERE action='retention.change' ORDER BY id DESC LIMIT 1", "old=0 new=30"));
    ui_daemon_end(r.f.d);
    CHECK(ui_daemon_restart(r.f.d, thirty) == 0 && person_in(&r.alice, r.f.d, "alice") == 0);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE action='retention.change'") == 1);   /* unchanged: nothing */
    ui_daemon_end(r.f.d);
    CHECK(ui_daemon_restart(r.f.d, seven) == 0 && person_in(&r.alice, r.f.d, "alice") == 0);
    CHECK(db_is(r.f.d, "SELECT detail FROM audit_log WHERE action='retention.change' ORDER BY id DESC LIMIT 1", "old=30 new=7") &&
          db_is(r.f.d, "SELECT COALESCE(actor_id,0) || '|' || family FROM audit_log WHERE action='retention.change' ORDER BY id DESC LIMIT 1", "0|1"));
    ui_daemon_end(r.f.d);
    CHECK(ui_daemon_restart(r.f.d, max) == 0 && person_in(&r.alice, r.f.d, "alice") == 0);
    CHECK(db_is(r.f.d, "SELECT detail FROM audit_log WHERE action='retention.change' ORDER BY id DESC LIMIT 1", "old=7 new=36500"));
    room_close(&r);
}

/* audit_retention:
 * - Audit entries age out per family after 365 days, so one family cannot erase another. (Operator)
 * - Maintenance deletes audit entries past their age. (Operator)
 */
static void test_audit_retention(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    /* An administrative entry; ten months on, a flood of security ones and a moderation one. */
    ocw_channel_info ci;
    CHECK(ch_update(&r.alice, 1, OCW_CHUP_RENAME, "general-old", &ci) == 0);
    long long first = ui_db_int(r.f.d, "SELECT MAX(id) FROM audit_log WHERE family=1");
    CHECK(first > 0);
    days_pass(&r, 300 * DAY_MS);
    long long mark = ui_db_int(r.f.d, "SELECT COALESCE(MAX(id),0) FROM audit_log");
    for (int k = 0; k < 40; k++) {
        ui_wire w;
        CHECK(ui_wire_signin(&w, r.f.d, "bob", "not-the-password", NULL, NULL, 0) != 0);
        ui_wire_close(&w);
        if (k % 10 == 9) days_pass(&r, 61000);                                    /* the sign-in limit's minute */
    }
    CHECK(ch_update(&r.alice, 1, OCW_CHUP_RENAME, "general", &ci) == 0);
    long long later = ui_db_int(r.f.d, "SELECT MAX(id) FROM audit_log WHERE family=1");
    long long sec = q(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND id>%llu", (unsigned long long)mark);
    CHECK(sec >= 20);                                                             /* refused sign-ins, each audited until the limit */
    /* Past a year from the first: it goes; nothing younger, of any family, goes with it. */
    days_pass(&r, 66 * DAY_MS);
    {
        char sql[200];
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM audit_log WHERE id=%lld", first);
        CHECK(ui_db_int(r.f.d, sql) == 0);
        snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM audit_log WHERE id=%lld", later);
        CHECK(ui_db_int(r.f.d, sql) == 1);
    }
    CHECK(q(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE family=3 AND id>%llu", (unsigned long long)mark) == sec);   /* the flood, younger, all kept */
    /* A year past those: they go too. */
    days_pass(&r, 366 * DAY_MS);
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM audit_log WHERE family IN (1,3) AND action NOT LIKE 'retention%'") <= 2);
    room_close(&r);
}

/* recording_retention:
 * - OPENCHIME_CALL_RECORDING_DAYS deletes recordings that many days after their call; the call shows the recording gone. (Operator)
 * - OPENCHIME_CALL_RECORDING_DAYS (0 keeps as long as the call) sets how long recordings are kept. (Operator)
 * - Recordings are deleted after the configured number of days. (Operator)
 */
static void test_recording_retention(void) {
    for (int days = 0; days <= 1; days++) {
        static const char *one[] = { "OPENCHIME_CALL_RECORDING_DAYS=1", "OPENCHIME_DEV_CALL_MAX=4", NULL }, *zero[] = { "OPENCHIME_DEV_CALL_MAX=4", NULL };
        room r;
        CHECK(room_open(&r, days ? one : zero) == 0);
        if (!r.f.d) return;
        uint64_t call = call_from(&r, &r.bob, 1, r.carol.id);
        CHECK(call > 0 && call_join(&r.carol, call) == 0 && call_end(&r.bob, call) == 0);
        uint64_t att = 0;
        CHECK(upload_as(&r.bob, 1, "Recording of general.mp4", "video/mp4", "not really a film", 17, &att) == 0 && att);
        {   /* posted, as the recorder posts its file */
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_send sd; memset(&sd, 0, sizeof sd);
            sd.channel_id = 1; sd.idem[0] = 0x63; sd.body = ocw_slice_str("Recording of general"); sd.n_attach = 1; sd.attach_ids[0] = att;
            CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
        }
        /* Its recording, as the recorder stores a finished one (the recorder's own run is the calls suite's). */
        char sql[500];
        snprintf(sql, sizeof sql, "INSERT INTO call_recordings(call_id, started_by, started_at_ms, stopped_at_ms, state, attachment_id, bytes, duration_ms) "
                                  "VALUES(%llu, %llu, 1, 2, 'ready', %llu, 17, 5000)", (unsigned long long)call, (unsigned long long)r.bob.id, (unsigned long long)att);
        CHECK(db_as_left(r.f.d, sql) == 0 && room_back(&r) == 0);
        days_pass(&r, 2 * DAY_MS);
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM call_recordings WHERE call_id=%llu", call) == (days ? 0 : 1));
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND reclaimed_at_ms = 0", att) == (days ? 0 : 1));
        CHECK(q(r.f.d, "SELECT COUNT(*) FROM calls WHERE id=%llu", call) == 1);   /* the call stays, its recording gone */
        room_close(&r);
    }
}

int run_compliance_tests(void) {
    printf("compliance: retention of messages, calls, recordings and the audit log\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(message_retention);
    FLOW(retention_settings);
    FLOW(audit_retention);
    FLOW(recording_retention);
    return failures;
}
