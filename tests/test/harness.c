/* The harness's seams and stand-ins (docs/details/TESTING.md §2.2c), each run
 * as the nightly suite uses it: the daemon's work counter, CLOCK_ADVANCE and
 * the wider SYNC through the loop's own dispatch, and their refusal with the
 * test hooks off; the client's desktop, notification server and keyring; the
 * client's clock moving the media clock; the fixed speech engines and their
 * data's check; the outbound resolver beside the public-address gate; and the
 * summaries' load readings. */
#include "check.h"
#include "testenv.h"
#include "testsignin.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include "oca/resolve.h"
#include "oca/dialmap.h"
#include "oca/store.h"
#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/harness.h"
#include "ocd/netloop.h"
#include "ocd/stt_worker.h"
#include "ocd/sum_load.h"
#include "ocd/tts_data.h"
#include "ocd/tts_render.h"
#include "ocd/unfurl.h"
#include "ocg/platform.h"
#include "ocp/osnotify.h"
#include "ocp/secret.h"
#include "ocs/clock.h"
#include "ocv/media.h"
#include "ocw/protocol.h"

/* ---- the daemon's work counter ------------------------------------------------ */

/* Each piece of work counted until it ends; the loop is woken each time the
 * count falls to zero, and a loop starting begins at zero. */
static void test_work_counter(void) {
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(fd >= 0);
    ocd_harness_work_reset();
    ocd_harness_work_wake_fd(fd);
    ocd_harness_work_begin();
    ocd_harness_work_begin();
    CHECK(ocd_harness_work_count() == 2);
    ocd_harness_work_end();
    uint64_t v = 0;
    CHECK(read(fd, &v, sizeof v) < 0 && errno == EAGAIN);     /* contract: one still counted, no wake */
    ocd_harness_work_end();
    CHECK(ocd_harness_work_count() == 0);
    CHECK(read(fd, &v, sizeof v) == (ssize_t)sizeof v && v == 1);
    ocd_harness_work_begin();
    ocd_harness_work_reset();
    CHECK(ocd_harness_work_count() == 0);
    ocd_harness_work_wake_fd(-1);
    close(fd);
}

/* ---- CLOCK_ADVANCE and the wider SYNC, through the loop ----------------------- */

static int seam_has(const ocd_netloop_test *t, uint64_t id, uint16_t type, ocw_header *hdr, ocw_rbuf *p) {
    size_t len = 0;
    const uint8_t *out = ocd_netloop_seam_output_of(t, id, &len);
    for (size_t pos = 0; pos + 4 <= len; ) {
        size_t whole = 4 + ((size_t)out[pos] << 24 | (size_t)out[pos + 1] << 16 | (size_t)out[pos + 2] << 8 | out[pos + 3]);
        if (pos + whole > len || ocw_parse_frame(out + pos, whole, hdr, p) != OCW_OK) return 0;
        if (hdr->msg_type == type) return 1;
        pos += whole;
    }
    return 0;
}

static int feed_hello(ocd_netloop_test *t, uint64_t id) {
    uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("harness") };
    return ocw_encode_hello(&w, &h) == OCW_OK ? ocd_netloop_seam_feed_to(t, id, buf, w.len) : -1;
}

static int feed_clock(ocd_netloop_test *t, uint64_t id, uint64_t token, uint64_t ms) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_clock_advance_harness ca = { token, ms };
    return ocw_encode_clock_advance_harness(&w, OCW_PROTOCOL_VERSION, &ca) == OCW_OK ? ocd_netloop_seam_feed_to(t, id, buf, w.len) : -1;
}

static int feed_sync(ocd_netloop_test *t, uint64_t id, uint64_t token) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_sync s = { token };
    return ocw_encode_sync(&w, OCW_PROTOCOL_VERSION, &s) == OCW_OK ? ocd_netloop_seam_feed_to(t, id, buf, w.len) : -1;
}

/* The token the answer of `type` carries, or 0. */
static uint64_t answered(const ocd_netloop_test *t, uint64_t id, uint16_t type) {
    ocw_header hdr; ocw_rbuf p; ocw_sync d;
    if (!seam_has(t, id, type, &hdr, &p) || ocw_decode_sync(&p, &d) != OCW_OK) return 0;
    return d.token;
}

static void test_clock_advance(void) {
    char cfgerr[128], dir[256], db[400];
    const char *was = getenv("OPENCHIME_MODE");
    char mode_was[32]; snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    CHECK(oc_test_mkdtemp("harness-clock", dir, sizeof dir) == 0);
    snprintf(db, sizeof db, "%s/seam.db", dir);
    /* The loop keeps its blobs in the data directory: this test's own. */
    const char *data_was = getenv("OPENCHIME_DATA_DIR");
    char data_keep[512]; snprintf(data_keep, sizeof data_keep, "%s", data_was ? data_was : "");
    setenv("OPENCHIME_DATA_DIR", dir, 1);
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocs_clock_settle_harness(1);

    /* The test hooks off: CLOCK_ADVANCE before sign-in asks for a sign-in, as
     * any frame there does, and closes the connection. */
    ocd_netloop_set_unauthed_ms(0);                            /* the minute a connection has to sign in */
    ocd_dbwriter *dbw;
    ocd_netloop_test *t;
    setenv("OPENCHIME_DEV_TEST_HOOKS", "off", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    unlink(db);
    dbw = ocd_dbwriter_seam_start_inline(db);
    t = dbw ? ocd_netloop_seam_start(dbw) : NULL;
    CHECK(t != NULL);
    if (t) {
        uint64_t a = ocd_netloop_seam_open(t, "192.0.2.20");
        CHECK(feed_hello(t, a) == 1);
        ocd_netloop_seam_take_of(t, a);
        CHECK(feed_clock(t, a, 7, 1000) == 0);                 /* contract: refused, closed */
        ocw_header hdr; ocw_rbuf p; ocw_error er;
        CHECK(seam_has(t, a, OCW_MSG_ERROR, &hdr, &p) && ocw_decode_error(&p, &er) == OCW_OK && er.code == OCW_ERR_AUTH_REQUIRED);
        CHECK(answered(t, a, OCW_MSG_CLOCK_ADVANCE_DONE) == 0);
        ocd_netloop_seam_stop(t);
    }
    if (dbw) ocd_dbwriter_stop(dbw);

    /* On: the clocks moved, every sweep whose time has come run -- a
     * connection that never signed in closed once its minute has passed, and
     * not before -- and the answer after it. */
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    unlink(db);
    dbw = ocd_dbwriter_seam_start_inline(db);
    t = dbw ? ocd_netloop_seam_start(dbw) : NULL;
    CHECK(t != NULL);
    if (t) {
        uint64_t a = ocd_netloop_seam_open(t, "192.0.2.21");
        uint64_t idle = ocd_netloop_seam_open(t, "192.0.2.22");
        CHECK(feed_hello(t, a) == 1 && feed_hello(t, idle) == 1);
        ocd_netloop_seam_take_of(t, a);
        uint64_t wall0 = ocs_clock_wall_ms();
        CHECK(feed_clock(t, a, 11, OCD_UNAUTHED_MS - 1000) == 1);
        CHECK(answered(t, a, OCW_MSG_CLOCK_ADVANCE_DONE) == 11);
        CHECK(ocs_clock_wall_ms() - wall0 == OCD_UNAUTHED_MS - 1000);   /* contract: both clocks moved */
        CHECK(ocd_netloop_seam_is_open(t, idle));               /* contract: short of the minute, kept */
        ocd_netloop_seam_take_of(t, a);
        CHECK(feed_clock(t, a, 12, 1000) == 1);
        CHECK(answered(t, a, OCW_MSG_CLOCK_ADVANCE_DONE) == 12);
        CHECK(!ocd_netloop_seam_is_open(t, idle));              /* contract: its minute up, closed */
        CHECK(ocd_netloop_seam_is_open(t, a));                  /* contract: the clock's own connection kept */
        ocd_netloop_seam_take_of(t, a);

        /* The wider SYNC: signed in, a barrier is not answered while work off
         * the writer is counted, and is once it ends. */
        uint64_t alice = ocd_dbwriter_register_local(dbw, "alice", "pw-harness-alice-1", OCW_ROLE_OWNER, 2048);
        char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
        CHECK(alice != 0 && oc_test_mint_signin(dbw, alice, tok, sizeof tok, ver, sizeof ver) == 0);
        uint64_t b = ocd_netloop_seam_open(t, "192.0.2.23");
        CHECK(feed_hello(t, b) == 1);
        uint8_t buf[OC_TEST_TOKEN_CAP + 256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_auth au = { OCW_AUTH_OIDC, ocw_slice_str(OCW_SOURCE_ID_LOCAL), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
        CHECK(ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &au) == OCW_OK && ocd_netloop_seam_feed_to(t, b, buf, w.len) == 1);
        ocd_netloop_seam_take_of(t, b);
        ocd_harness_work_begin();
        CHECK(feed_sync(t, b, 21) == 1);
        CHECK(answered(t, b, OCW_MSG_SYNC_DONE) == 0);          /* contract: held behind the work */
        ocd_harness_work_end();
        ocd_netloop_seam_pump(t);
        CHECK(answered(t, b, OCW_MSG_SYNC_DONE) == 21);
        ocd_netloop_seam_take_of(t, b);
        /* And signed in, CLOCK_ADVANCE as before it. */
        CHECK(feed_clock(t, b, 22, 500) == 1 && answered(t, b, OCW_MSG_CLOCK_ADVANCE_DONE) == 22);
        ocd_netloop_seam_stop(t);
    }
    if (dbw) ocd_dbwriter_stop(dbw);

    /* Signed in with the hooks off: CLOCK_ADVANCE, like SYNC, is no type this
     * daemon knows. */
    setenv("OPENCHIME_DEV_TEST_HOOKS", "off", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    unlink(db);
    dbw = ocd_dbwriter_seam_start_inline(db);
    t = dbw ? ocd_netloop_seam_start(dbw) : NULL;
    if (t) {
        uint64_t carol = ocd_dbwriter_register_local(dbw, "carol", "pw-harness-carol-1", OCW_ROLE_MEMBER, 2048);
        char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP];
        CHECK(carol != 0 && oc_test_mint_signin(dbw, carol, tok, sizeof tok, ver, sizeof ver) == 0);
        uint64_t c = ocd_netloop_seam_open(t, "192.0.2.24");
        CHECK(feed_hello(t, c) == 1);
        uint8_t buf[OC_TEST_TOKEN_CAP + 256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_auth au = { OCW_AUTH_OIDC, ocw_slice_str(OCW_SOURCE_ID_LOCAL), ocw_slice_str(tok), ocw_slice_str(ver), { NULL, 0 } };
        CHECK(ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &au) == OCW_OK && ocd_netloop_seam_feed_to(t, c, buf, w.len) == 1);
        ocd_netloop_seam_take_of(t, c);
        uint64_t wall0 = ocs_clock_wall_ms();
        feed_clock(t, c, 31, 1000);
        ocw_header hdr; ocw_rbuf p; ocw_error er;
        CHECK(seam_has(t, c, OCW_MSG_ERROR, &hdr, &p) && ocw_decode_error(&p, &er) == OCW_OK &&
              er.code == OCW_ERR_UNEXPECTED_MSG_TYPE);
        CHECK(ocs_clock_wall_ms() == wall0);                    /* contract: the clock not moved */
        ocd_netloop_seam_stop(t);
    }
    if (dbw) ocd_dbwriter_stop(dbw);

    ocs_clock_settle_harness(0);
    ocs_clock_release();
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    if (data_keep[0]) setenv("OPENCHIME_DATA_DIR", data_keep, 1); else unsetenv("OPENCHIME_DATA_DIR");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    oc_test_rmtree(dir);
}

/* ---- the client's desktop, notification server and keyring ------------------- */

static void test_desktop(void) {
    ocg_plat_harness_clear();
    char out[8192], path[512];
    /* Asked of it: recorded, in order. */
    CHECK(ocg_plat_harness_badge(3, 0xE01E5A) == 1);
    ocg_plat_harness_progress(5, 10);
    CHECK(ocg_plat_harness_browser("https://relay.example.test/authorize?x=1") == 1);
    ocg_plat_harness_sound("message-new-instant");
    ocg_plat_harness_url_scheme("openchime");
    CHECK(ocg_plat_harness_tray("OpenChime") == 1);
    ocg_plat_harness_autostart_set(1);
    CHECK(ocg_plat_harness_autostart_get() == 1);              /* contract: it answers what was set */
    ocg_plat_harness_autostart_set(0);
    CHECK(ocg_plat_harness_autostart_get() == 0);
    ocg_plat_harness_clipboard_set("copied \"text\"");
    CHECK(ocg_plat_harness_events(out, sizeof out) > 0);
    CHECK(strstr(out, "{\"what\":\"badge\",\"count\":3,\"rgb\":14687834}") != NULL);
    CHECK(strstr(out, "{\"what\":\"progress\",\"done\":5,\"total\":10}") != NULL);
    CHECK(strstr(out, "\"what\":\"browser\",\"url\":\"https://relay.example.test/authorize?x=1\"") != NULL);
    CHECK(strstr(out, "\"what\":\"sound\",\"name\":\"message-new-instant\"") != NULL);
    CHECK(strstr(out, "\"what\":\"url_scheme\",\"scheme\":\"openchime\"") != NULL);
    CHECK(strstr(out, "\"what\":\"tray\",\"tooltip\":\"OpenChime\"") != NULL);
    CHECK(strstr(out, "\"what\":\"clipboard_set\",\"text\":\"copied \\\"text\\\"\"") != NULL);
    CHECK(strstr(out, "badge") < strstr(out, "progress"));     /* contract: in the order asked */
    CHECK(!strcmp(ocg_plat_harness_answer("clipboard_text"), "copied \"text\""));
    /* What it answers: what the driver set. */
    CHECK(ocg_plat_harness_set("pick_files", "/tmp/a.png\n/tmp/b.txt") == 1);
    char picked[512];
    CHECK(ocg_plat_harness_pick_files("Images|*.png", 1, picked, sizeof picked) == 2);
    CHECK(!strcmp(picked, "/tmp/a.png") && !strcmp(picked + strlen(picked) + 1, "/tmp/b.txt"));
    CHECK(ocg_plat_harness_pick_files(NULL, 0, picked, sizeof picked) == 1 && !strcmp(picked, "/tmp/a.png"));
    CHECK(ocg_plat_harness_set("pick_files", "") == 1);
    CHECK(ocg_plat_harness_pick_files(NULL, 1, picked, sizeof picked) == 0);   /* contract: a cancel */
    CHECK(ocg_plat_harness_set("pick_save", "/tmp/saved.pdf") == 1);
    CHECK(ocg_plat_harness_pick_save("report.pdf", path, sizeof path) == 1 && !strcmp(path, "/tmp/saved.pdf"));
    CHECK(ocg_plat_harness_set("idle_ms", "600000") == 1 && ocg_plat_harness_idle_ms() == 600000u);
    CHECK(ocg_plat_harness_desktop("reduce_motion") == -1);    /* contract: unset, the desktop cannot say */
    CHECK(ocg_plat_harness_set("reduce_motion", "1") == 1 && ocg_plat_harness_desktop("reduce_motion") == 1);
    CHECK(ocg_plat_harness_set("high_contrast", "0") == 1 && ocg_plat_harness_desktop("high_contrast") == 0);
    CHECK(ocg_plat_harness_set("clipboard_files", "/tmp/x.png\n/tmp/y.png") == 1);
    char *files = ocg_plat_harness_clipboard_files();
    CHECK(files && !strcmp(files, "/tmp/x.png") && !strcmp(files + strlen(files) + 1, "/tmp/y.png"));
    free(files);
    CHECK(ocg_plat_harness_set("clipboard_html", "<b>bold</b>") == 1);
    char *html = ocg_plat_harness_clipboard_html();
    CHECK(html && !strcmp(html, "<b>bold</b>"));
    free(html);
    char dir[256], img[400];
    CHECK(oc_test_mkdtemp("harness-clip", dir, sizeof dir) == 0);
    snprintf(img, sizeof img, "%s/picture.gif", dir);
    FILE *f = fopen(img, "wb");
    if (f) { fputs("GIF89a-bytes", f); fclose(f); }
    CHECK(ocg_plat_harness_set("clipboard_image", img) == 1);
    size_t il = 0; char ext[8];
    uint8_t *pic = ocg_plat_harness_clipboard_image(&il, ext);
    CHECK(pic && il == 12 && !strcmp(ext, "gif") && !memcmp(pic, "GIF89a", 6));
    free(pic);
    oc_test_rmtree(dir);
    CHECK(ocg_plat_harness_set("no_such_key", "1") == 0);
    ocg_plat_harness_clear();
    CHECK(ocg_plat_harness_events(out, sizeof out) == 2 && !strcmp(out, "[]"));
    static const char *const keys[] = { "pick_files", "pick_save", "clipboard_text", "clipboard_files", "clipboard_html",
                                        "clipboard_image", "idle_ms", "reduce_motion", "high_contrast", "prefers_light", "autostart" };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) ocg_plat_harness_set(keys[i], NULL);
}

static char g_acted_arg[64], g_acted_reply[64];
static void acted(const char *arg, const char *reply) {
    snprintf(g_acted_arg, sizeof g_acted_arg, "%s", arg);
    snprintf(g_acted_reply, sizeof g_acted_reply, "%s", reply);
}

/* What the suites added to the desktop's record: the taskbar's flash, the
 * tray done with, a file saved, the browser's count, an event made and
 * escaped, and the record's switch. */
static void test_desktop_added(void) {
    char out[8192], esc[64];
    int on_was = ocg_plat_harness_active();
    ocg_plat_harness_clear();
    ocg_plat_harness_on(1);
    CHECK(ocg_plat_harness_active() == 1);
    unsigned opened = ocg_plat_harness_browser_opens();
    ocg_plat_harness_flash();
    ocg_plat_harness_tray_done();
    ocg_plat_harness_file_saved("/tmp/a \"b\".txt");
    CHECK(ocg_plat_harness_browser("https://example.test/") == 1);
    CHECK(ocg_plat_harness_browser_opens() == opened + 1);       /* contract: each address counted */
    ocg_plat_harness_record("{\"what\":\"raw\"}");
    ocg_plat_harness_event("made", "\"n\":%d", 4);
    CHECK(!strcmp(ocg_plat_harness_esc("q\"b\\n\nc\x01", esc, sizeof esc), "q\\\"b\\\\n\\nc\\u0001"));
    CHECK(ocg_plat_harness_events(out, sizeof out) > 0);
    CHECK(strstr(out, "{\"what\":\"flash\"}") && strstr(out, "{\"what\":\"tray_done\"}"));
    CHECK(strstr(out, "{\"what\":\"file_saved\",\"path\":\"/tmp/a \\\"b\\\".txt\"}") != NULL);
    CHECK(strstr(out, "{\"what\":\"raw\"}") && strstr(out, "{\"what\":\"made\",\"n\":4}"));
    CHECK(strstr(out, "flash") < strstr(out, "tray_done"));      /* contract: in the order asked */
    /* Off, and on again. */
    ocg_plat_harness_on(0);
    CHECK(ocg_plat_harness_active() == 0);
    ocg_plat_harness_on(1);
    CHECK(ocg_plat_harness_active() == 1);
    ocg_plat_harness_on(on_was);
    ocg_plat_harness_clear();
}

static void test_notification_server(void) {
    ocp_osn_harness_on(1);
    ocp_osn_harness_clear();
    CHECK(ocp_osn_init("io.openchime.OpenChime", "OpenChime", NULL, 0, acted) == 1);
    CHECK(ocp_osn_available() && (ocp_osn_caps() & OCP_OSN_CAP_ACTIONS) && (ocp_osn_caps() & OCP_OSN_CAP_WITHDRAW));
    const char *labels[] = { "Mark read" }, *args[] = { "read:42" };
    ocp_osn n = { "bob", "Hello there", "#general", "c42", "ws1", "openchime://ws1/c42", OCP_OSN_SOUND_IM,
                  "Reply", labels, args, 1 };
    CHECK(ocp_osn_show(&n) == OCP_OSN_SHOWN);
    CHECK(ocp_osn_withdraw("c42", "ws1") == 1);
    CHECK(ocp_osn_withdraw_group("ws1") == 1);
    char out[8192];
    CHECK(ocp_osn_harness_events(out, sizeof out) > 0);
    CHECK(strstr(out, "\"what\":\"notify\",\"title\":\"bob\",\"body\":\"Hello there\",\"source\":\"#general\","
                      "\"key\":\"c42\",\"group\":\"ws1\",\"url\":\"openchime://ws1/c42\",\"sound\":1,\"reply\":\"Reply\","
                      "\"buttons\":[{\"label\":\"Mark read\",\"arg\":\"read:42\"}]") != NULL);
    CHECK(strstr(out, "{\"what\":\"withdraw\",\"key\":\"c42\",\"group\":\"ws1\"}") != NULL);
    CHECK(strstr(out, "{\"what\":\"withdraw\",\"key\":null,\"group\":\"ws1\"}") != NULL);
    /* The person uses the reply box: the action comes back as the platform's would. */
    CHECK(ocp_osn_harness_act("reply:42", "on my way") == 0);
    CHECK(!strcmp(g_acted_arg, "reply:42") && !strcmp(g_acted_reply, "on my way"));
    /* A server that cannot play sounds: the caller plays it. */
    ocp_osn_harness_caps(OCP_OSN_CAP_ACTIONS);
    CHECK(ocp_osn_show(&n) == OCP_OSN_SHOWN_SILENT);
    CHECK(ocp_osn_withdraw("c42", "ws1") == 0);                 /* contract: withdrawing it cannot */
    /* None at all: the fallback is reached. */
    ocp_osn_test_unavailable(1);
    CHECK(!ocp_osn_available() && ocp_osn_show(&n) == OCP_OSN_NOT_SHOWN);
    ocp_osn_test_unavailable(0);
    ocp_osn_harness_caps(OCP_OSN_CAP_ACTIONS | OCP_OSN_CAP_REPLACE | OCP_OSN_CAP_WITHDRAW | OCP_OSN_CAP_SOUND);
    ocp_osn_harness_clear();
    ocp_osn_harness_on(0);
}

typedef struct { int n; char seen[4][64]; } each_ud;
static void each_cb(void *ud, const char *account) {
    each_ud *e = ud;
    if (e->n < 4) snprintf(e->seen[e->n++], 64, "%s", account);
}

static void test_keyring(void) {
    char dir[256], path[400], out[4096];
    CHECK(oc_test_mkdtemp("harness-keyring", dir, sizeof dir) == 0);
    snprintf(path, sizeof path, "%s/harness-keyring", dir);
    ocp_secret_harness_clear();
    ocp_secret *s = ocp_secret_open_harness(path);
    CHECK(s != NULL);
    const uint8_t v1[] = { 1, 2, 3, 250 }, v2[] = { 9 };
    CHECK(ocp_secret_put(s, "ws-a", v1, sizeof v1) == 1 && ocp_secret_put(s, "ws-b", v2, sizeof v2) == 1);
    CHECK(ocp_secret_put(s, "ws-a", v2, sizeof v2) == 1);       /* contract: replaced, not doubled */
    ocp_secret_free(s);
    /* Another start of the client in the same home finds it. */
    s = ocp_secret_open_harness(path);
    uint8_t got[16]; size_t gl = 0;
    CHECK(ocp_secret_get(s, "ws-a", got, sizeof got, &gl) == 1 && gl == 1 && got[0] == 9);
    CHECK(ocp_secret_get(s, "ws-b", got, sizeof got, &gl) == 1 && gl == 1 && got[0] == 9);
    each_ud e = { 0 };
    CHECK(ocp_secret_each(s, each_cb, &e) == 1 && e.n == 2);
    ocp_secret_del(s, "ws-b");
    CHECK(ocp_secret_get(s, "ws-b", got, sizeof got, &gl) == 0);
    ocp_secret_free(s);
    CHECK(ocp_secret_harness_events(out, sizeof out) > 0);
    CHECK(strstr(out, "{\"what\":\"secret_put\",\"account\":\"ws-a\",\"ok\":1}") != NULL);
    CHECK(strstr(out, "{\"what\":\"secret_del\",\"account\":\"ws-b\",\"ok\":1}") != NULL);
    CHECK(strstr(out, "250") == NULL);                          /* contract: values are never recorded */
    /* A machine with no keyring. */
    ocp_secret_harness_unavailable(1);
    CHECK(ocp_secret_open_harness(path) == NULL);
    ocp_secret_harness_unavailable(0);
    /* A keyring that refuses writes: each put fails and is recorded so; what
     * it held is still read. */
    s = ocp_secret_open_harness(path);
    ocp_secret_harness_clear();
    ocp_secret_harness_refuse_writes(1);
    CHECK(ocp_secret_put(s, "ws-a", v1, sizeof v1) == 0);
    CHECK(ocp_secret_get(s, "ws-a", got, sizeof got, &gl) == 1 && gl == 1 && got[0] == 9);
    CHECK(ocp_secret_harness_events(out, sizeof out) > 0 &&
          strstr(out, "{\"what\":\"secret_put\",\"account\":\"ws-a\",\"ok\":0}") != NULL);
    ocp_secret_harness_refuse_writes(0);
    CHECK(ocp_secret_put(s, "ws-a", v1, sizeof v1) == 1);
    /* The client's store over it says whether a sign-in and a trusted
     * certificate were kept: 0 while the keyring refuses, 1 once it takes them. */
    {
        oca_store *st = oca_store_open(dir);
        CHECK(st != NULL);
        if (st) {
            uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN];
            memset(tok, 7, sizeof tok); memset(pin, 8, sizeof pin);
            oca_store_set_secret(st, s);
            ocp_secret_harness_refuse_writes(1);
            CHECK(oca_store_save_session(st, "ws-c", tok, 0, "carol") == 0);    /* contract: refused, said */
            CHECK(oca_store_save_pin(st, "ws-c", pin) == 0);
            ocp_secret_harness_refuse_writes(0);
            CHECK(oca_store_save_session(st, "ws-c", tok, 0, "carol") == 1);
            CHECK(oca_store_save_pin(st, "ws-c", pin) == 1);
            oca_store_close(st);
        }
    }
    ocp_secret_free(s);
    ocp_secret_harness_clear();
    oc_test_rmtree(dir);
}

/* The client's clock moves the media clock with it: the synthetic devices,
 * the recorder, the player and the call engine follow the driver's steps. */
static void test_media_clock(void) {
    ocg_plat_harness_clock_hold(OC_TEST_WALL_MS);
    int64_t m0 = ocv_media_clock_us();
    CHECK(m0 == (int64_t)ocs_clock_mono_ms() * 1000);            /* not this machine's: the same on every run */
    uint64_t c0 = ocs_clock_mono_ms();
    CHECK(ocs_clock_wall_ms() == OC_TEST_WALL_MS);
    ocg_plat_harness_clock_advance(250);
    CHECK(ocv_media_clock_us() - m0 == 250000);
    CHECK(ocs_clock_mono_ms() - c0 == 250);
    ocg_plat_harness_clock_advance(0);
    CHECK(ocv_media_clock_us() - m0 == 250000);                 /* contract: no step, no move */
    ocs_clock_release();
    ocv_media_clock_advance_us(0);
}

/* ---- the fixed speech engines and their data ------------------------------------ */

static void test_fixed_speech(void) {
    const ocd_tts_engine *e = ocd_tts_engine_harness();
    CHECK(e && e->voices == 2 && !strcmp(e->version, OCD_TTS_HARNESS_VERSION) && !strcmp(e->voice_id(0), "harness-f"));
    char err[200];
    void *h = e->open(e->ctx, err, sizeof err);
    CHECK(h != NULL);
    uint8_t *m1 = NULL, *m2 = NULL, *m3 = NULL;
    size_t l1 = 0, l2 = 0, l3 = 0;
    uint32_t d1 = 0, d2 = 0, d3 = 0;
    CHECK(ocd_tts_render(e, h, "Hello there", 0, &m1, &l1, &d1, err, sizeof err) == OCD_TTS_OK);
    CHECK(ocd_tts_render(e, h, "Hello there", 0, &m2, &l2, &d2, err, sizeof err) == OCD_TTS_OK);
    CHECK(l1 == l2 && m1 && m2 && memcmp(m1, m2, l1) == 0);      /* contract: the same text, the same bytes */
    CHECK_IS(d1, 613);                                          /* ten letters, 60 ms each, and 20 ms of flush, less the pre-skip */
    CHECK(ocd_tts_render(e, h, "Hello there", 1, &m3, &l3, &d3, err, sizeof err) == OCD_TTS_OK);
    CHECK(!(l3 == l1 && memcmp(m1, m3, l1) == 0));              /* contract: another voice, another sound */
    free(m1); free(m2); free(m3);
    uint8_t *m4 = NULL; size_t l4 = 0; uint32_t d4 = 0;
    CHECK(ocd_tts_render(e, h, "?! ...", 0, &m4, &l4, &d4, err, sizeof err) == OCD_TTS_NOTHING);
    free(m4);
    e->close(h);

    const ocd_stt_engine *s = ocd_stt_engine_harness("good morning|see you at noon");
    void *sh = s->open(s->ctx, err, sizeof err);
    int16_t tone[1600], quiet[1600];
    for (int i = 0; i < 1600; i++) { tone[i] = (int16_t)(i % 40 < 20 ? 8000 : -8000); quiet[i] = 0; }
    char *t = NULL;
    CHECK(s->hear(sh, tone, 1600, &t, err, sizeof err) == 0 && t && !strcmp(t, "good morning")); free(t);
    CHECK(s->hear(sh, quiet, 1600, &t, err, sizeof err) == 0 && t && !strcmp(t, ""));             free(t);
    CHECK(s->hear(sh, tone, 1600, &t, err, sizeof err) == 0 && t && !strcmp(t, "see you at noon")); free(t);
    CHECK(s->hear(sh, tone, 1600, &t, err, sizeof err) == 0 && t && !strcmp(t, "good morning")); free(t);
    s->close(sh);
    s = ocd_stt_engine_harness(NULL);
    CHECK(s->hear(sh, tone, 1600, &t, err, sizeof err) == 0 && t && !strcmp(t, "")); free(t);
}

/* The fixed engines' data, checked as the models' is: its manifest for
 * version harness-1, every file with its hash; a file altered or missing, or
 * another version's manifest, is refused. */
static void test_speech_data(void) {
    char dir[256], p[400], err[200];
    CHECK(oc_test_mkdtemp("harness-speech", dir, sizeof dir) == 0);
    static const char *const files[] = { "voice.bin", "model.bin", NULL };
    for (int i = 0; files[i]; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, files[i]);
        FILE *f = fopen(p, "wb");
        if (f) { fprintf(f, "harness data %d", i); fclose(f); }
    }
    CHECK(ocd_tts_data_write_manifest(dir, OCD_TTS_HARNESS_VERSION, files, err, sizeof err) == 0);
    CHECK(ocd_tts_data_verify(dir, OCD_TTS_HARNESS_VERSION, files, err, sizeof err) == 0);
    CHECK(ocd_tts_data_verify(dir, "other-1", files, err, sizeof err) == -1);
    snprintf(p, sizeof p, "%s/voice.bin", dir);
    FILE *f = fopen(p, "ab");
    if (f) { fputs("!", f); fclose(f); }
    CHECK(ocd_tts_data_verify(dir, OCD_TTS_HARNESS_VERSION, files, err, sizeof err) == -1);
    unlink(p);
    CHECK(ocd_tts_data_verify(dir, OCD_TTS_HARNESS_VERSION, files, err, sizeof err) == -1);
    oc_test_rmtree(dir);
}

/* ---- the outbound resolver, and the gate it does not bypass -------------------- */

static void test_resolver(void) {
    char cfgerr[128], a[128], port[16];
    const char *was = getenv("OPENCHIME_MODE");
    char mode_was[32]; snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "development", 1);
    unsetenv("OPENCHIME_DEV_HARNESS_RESOLVE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(ocd_harness_resolve("news.example.test", a, sizeof a, port, sizeof port) == -1);   /* contract: no map, DNS's */
    setenv("OPENCHIME_DEV_HARNESS_RESOLVE", "news.example.test=driver:127.0.0.1:4443,intranet.example.test=10.1.2.3", 1);
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
    CHECK(ocd_harness_resolve("news.example.test", a, sizeof a, port, sizeof port) == 2 &&
          !strcmp(a, "127.0.0.1") && !strcmp(port, "4443"));
    CHECK(ocd_harness_resolve("NEWS.example.test", a, sizeof a, port, sizeof port) == 2);     /* contract: names are not case-sensitive */
    CHECK(ocd_harness_resolve("intranet.example.test", a, sizeof a, port, sizeof port) == 1 && !strcmp(a, "10.1.2.3"));
    CHECK(ocd_harness_resolve("elsewhere.test", a, sizeof a, port, sizeof port) == 0);      /* contract: not found */
    CHECK(ocd_harness_resolve("192.0.2.1", a, sizeof a, port, sizeof port) == -1);          /* contract: an address is dialled as it is */
    /* The name mapped to a private address meets the gate, and the gate refuses it. */
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "10.1.2.3", &sa.sin_addr) == 1);
    CHECK(ocd_unfurl_addr_public((struct sockaddr *)&sa) == 0);
    CHECK(inet_pton(AF_INET, "93.184.216.34", &sa.sin_addr) == 1);
    CHECK(ocd_unfurl_addr_public((struct sockaddr *)&sa) == 1);
    unsetenv("OPENCHIME_DEV_HARNESS_RESOLVE");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(cfgerr, sizeof cfgerr) == 0);
}

/* The client's resolver: each mapped name's SRV record answers with its host
 * and port; any other name is not found and nothing is asked of DNS; NULL puts
 * the system's back. */
static void test_client_resolver(void) {
    unsigned srv0, dns0, wk0, srv1, dns1, wk1;
    oca_resolve_harness("harness.example.test=127.0.0.1:9641,other.example.test=127.0.0.1:9642");
    oca_endpoint ep;
    oca_resolve_counts(&srv0, &dns0, &wk0);
    CHECK(oca_resolve("harness.example.test", NULL, &ep) == OCA_RESOLVE_OK && !strcmp(ep.host, "127.0.0.1") && ep.port == 9641);
    CHECK(oca_resolve("other.example.test", NULL, &ep) == OCA_RESOLVE_OK && ep.port == 9642);
    CHECK(oca_resolve("unmapped.example.test", NULL, &ep) != OCA_RESOLVE_OK);           /* contract: not found */
    oca_resolve_counts(&srv1, &dns1, &wk1);
    CHECK(srv1 > srv0);                                                                   /* asked of the map, counted */
    oca_resolve_harness("");                                                              /* contract: names none */
    CHECK(oca_resolve("harness.example.test", NULL, &ep) != OCA_RESOLVE_OK);
    CHECK(oca_resolve("127.0.0.1:9641", NULL, &ep) == OCA_RESOLVE_OK && ep.port == 9641); /* an address needs no name */
    /* `driver:`: the name is the host, dialled at the IP, on the SRV answer's
     * port; `host:`: a name with no SRV record, on 443 (its .well-known
     * unanswered here), 443 reached at the entry's port. */
    oca_resolve_harness("srv.example.test=driver:127.0.0.1:9643,wk.example.test=host:127.0.0.1:1");
    char ip[64];
    int port;
    CHECK(oca_resolve("srv.example.test", NULL, &ep) == OCA_RESOLVE_OK && !strcmp(ep.host, "srv.example.test") && ep.port == 9643);
    port = ep.port;
    CHECK(oca_dialmap_dial_harness("srv.example.test", &port, ip, sizeof ip) == 1 && !strcmp(ip, "127.0.0.1") && port == 9643);
    oca_resolve_counts(&srv0, &dns0, &wk0);
    CHECK(oca_resolve("wk.example.test", NULL, &ep) == OCA_RESOLVE_OK && !strcmp(ep.host, "wk.example.test") && ep.port == 443);
    oca_resolve_counts(&srv1, &dns1, &wk1);
    CHECK(wk1 == wk0 + 1);                                                                /* no SRV: the document asked for */
    port = 443;
    CHECK(oca_dialmap_dial_harness("wk.example.test", &port, ip, sizeof ip) == 1 && !strcmp(ip, "127.0.0.1") && port == 1);
    port = 8443;
    CHECK(oca_dialmap_dial_harness("wk.example.test", &port, ip, sizeof ip) == 1 && port == 8443);   /* another port stays */
    CHECK(oca_dialmap_dial_harness("unmapped.example.test", &port, ip, sizeof ip) == 0);
    /* `addrs:`: every address, in order, each on its own port, through
     * ocn_connect_any_ops; the first port the SRV answer's. */
    oca_resolve_harness("multi.example.test=addrs:127.0.0.1:9701+127.0.0.2:9702");
    CHECK(oca_resolve("multi.example.test", NULL, &ep) == OCA_RESOLVE_OK && !strcmp(ep.host, "multi.example.test") && ep.port == 9701);
    ocn_connect_ops ops;
    CHECK(oca_dialmap_addrs_harness("multi.example.test", &ops) == 1 && ops.resolve && ops.release);
    struct addrinfo *res = NULL;
    CHECK(ops.resolve(ops.ctx, "multi.example.test", "1", NULL, &res) == 0 && res && res->ai_next && !res->ai_next->ai_next);
    if (res && res->ai_next) {
        const struct sockaddr_in *a0 = (const struct sockaddr_in *)res->ai_addr, *a1 = (const struct sockaddr_in *)res->ai_next->ai_addr;
        CHECK(ntohs(a0->sin_port) == 9701 && ntohs(a1->sin_port) == 9702 && ntohl(a1->sin_addr.s_addr) == 0x7f000002u);
    }
    if (res) ops.release(ops.ctx, res);
    CHECK(oca_dialmap_addrs_harness("srv.example.test", &ops) == 0);
    oca_resolve_harness(NULL);
}

/* The harness's own settings are read in every mode of these builds; any other
 * development setting is still refused outside development. */
static void test_rows_every_mode(void) {
    char err[256];
    const char *was = getenv("OPENCHIME_MODE");
    char mode_was[32]; snprintf(mode_was, sizeof mode_was, "%s", was ? was : "");
    setenv("OPENCHIME_MODE", "normal", 1);
    setenv("OPENCHIME_DEV_HARNESS_LOAD", "cpu=10,mem=10,net=1", 1);
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    setenv("OPENCHIME_DEV_LOOPBACK", "on", 1);
    CHECK(ocd_config_load(err, sizeof err) == 0);
    setenv("OPENCHIME_DEV_USERS", "alice:pw:owner", 1);
    CHECK(ocd_config_load(err, sizeof err) != 0 && ocd_config_fault()->kind == OCD_CFGF_DEV_ONLY &&
          !strcmp(ocd_config_fault()->name, "OPENCHIME_DEV_USERS"));
    unsetenv("OPENCHIME_DEV_USERS");
    unsetenv("OPENCHIME_DEV_HARNESS_LOAD");
    unsetenv("OPENCHIME_DEV_TEST_HOOKS");
    unsetenv("OPENCHIME_DEV_LOOPBACK");
    if (mode_was[0]) setenv("OPENCHIME_MODE", mode_was, 1); else unsetenv("OPENCHIME_MODE");
    CHECK(ocd_config_load(err, sizeof err) == 0);
}

/* ---- the summaries' load readings ---------------------------------------------- */

static void test_load_readings(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    ocd_sum_load g;
    ocd_sum_load_init(&g, ocd_sum_probe_harness("cpu=90"));
    CHECK(ocd_sum_load_busy(&g) == 1);                          /* the first reading is only a baseline */
    ocs_clock_advance(OCD_SUM_LOAD_SAMPLE_MS);
    CHECK(ocd_sum_load_busy(&g) == 1 && g.cpu_pct == 90);       /* contract: the rate it was given */
    ocd_sum_load_init(&g, ocd_sum_probe_harness("cpu=5,net=0"));
    ocd_sum_load_busy(&g);
    ocs_clock_advance(OCD_SUM_LOAD_SAMPLE_MS);
    CHECK(ocd_sum_load_busy(&g) == 0 && g.cpu_pct == 5);
    CHECK(!ocd_sum_load_settled(&g));
    ocs_clock_advance(OCD_SUM_IDLE_SETTLE_MS);
    CHECK(ocd_sum_load_busy(&g) == 0 && ocd_sum_load_settled(&g));
    ocd_sum_load_init(&g, ocd_sum_probe_harness("mem=100"));
    ocd_sum_load_busy(&g);
    ocs_clock_advance(OCD_SUM_LOAD_SAMPLE_MS);
    CHECK(ocd_sum_load_busy(&g) == 1 && g.avail_mb == 100);     /* contract: low memory pauses */
    ocs_clock_advance(OCD_SUM_MEM_UNLOAD_MS);
    ocd_sum_load_busy(&g);
    CHECK(ocd_sum_load_should_unload(&g));
    CHECK(ocd_sum_probe_harness("cpu=lots") == NULL && ocd_sum_probe_harness("disk=1") == NULL);
    ocs_clock_release();
}

int run_harness_tests(void) {
    printf("test_harness: the work counter; CLOCK_ADVANCE and the wider SYNC through the loop, refused with the "
           "hooks off; the client's desktop, notification server and keyring; the media clock; the fixed speech "
           "engines and their data; the resolver beside the gate; the client's resolver; the harness's settings in "
           "every mode; the summaries' load readings\n");
    test_work_counter();
    test_clock_advance();
    test_desktop();
    test_desktop_added();
    test_notification_server();
    test_keyring();
    test_media_clock();
    test_fixed_speech();
    test_speech_data();
    test_resolver();
    test_client_resolver();
    test_rows_every_mode();
    test_load_readings();
    return failures;
}
