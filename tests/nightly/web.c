/* The web client itself, in the machine's own browser with no window (browser.h): what only
 * the page's own code does -- its storage, its audio -- which nothing built natively runs. */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "browser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* A room whose daemon serves the client the build made, and holds its clock at now, which the
 * browser keeps its own time by. */
static int web_room(room *r) {
    char path[1024], web[1200], now[64];
    oc_test_tree_path("build", path, sizeof path);
    snprintf(web, sizeof web, "OPENCHIME_DEV_HARNESS_WEB=%s", path);
    snprintf(now, sizeof now, "OPENCHIME_HARNESS_WALL_MS=%lld", (long long)time(NULL) * 1000);
    const char *env[] = { web, now, NULL };
    return room_open(r, env);
}

/* The page loaded again, as its reload button does: 1 once what `cond` says is true of the new one. */
static int reloaded(browser *b, const char *cond) {
    char v[8], js[600];
    if (br_eval(b, "(window.before = 1)", v, sizeof v) != 0) return 0;
    char *m = br_call(b, "Page.reload", "{}");
    free(m);
    snprintf(js, sizeof js, "!window.before && (%s)", cond);
    return m && br_until(b, js);
}
#define WEB_IN  "location.pathname === '/app/' && !document.getElementById('load') && document.querySelector('#oc-a11y [data-aid=\"conv.1\"]')"
#define WEB_ASKED "document.querySelector('#password')"                  /* the daemon's own sign-in page */

/* signed_in:
 * - A browser stays signed in when its page is loaded again, without asking. (Web)
 * - Signed out, a page loaded again is signed out. (Web)
 */
static void test_signed_in(void) {
    room r;
    CHECK(web_room(&r) == 0);
    if (!r.f.d) return;
    static const char SESSIONS[] = "SELECT COUNT(*) FROM sessions s JOIN users u ON u.id=s.user_id WHERE u.subject='local:alice'";
    char id[80];
    browser *b = br_open();
    CHECK(b != NULL);
    if (b) {
        CHECK_PAGE(b, br_signin(b, r.f.d, "alice") == 0 && br_has(b, "conv.1", NULL));
        const long long had = ui_db_int(r.f.d, SESSIONS);
        /* Loaded again: in, or asked to sign in, whichever comes; and it is in, by the session it had. */
        CHECK_PAGE(b, reloaded(b, "(" WEB_IN ") || " WEB_ASKED) && br_eval(b, "location.pathname", id, sizeof id) == 0 && !strcmp(id, "/app/"));
        CHECK_PAGE(b, br_click(b, "tour.skip") == 0 && br_gone(b, "tour.card"));
        CHECK_PAGE(b, br_click(b, "conv.1") == 0 && chan_post(&r.bob, 1, "said since") == 0);
        snprintf(id, sizeof id, "message.%llu", (unsigned long long)newest_in(r.f.d, 1));
        CHECK_PAGE(b, br_has(b, id, NULL) && ui_db_int(r.f.d, SESSIONS) == had);
        /* Signed out, where the workspaces are managed: the next page knows nobody. */
        snprintf(id, sizeof id, "wsmgr.signout.127.0.0.1:%d", ui_daemon_port(r.f.d));
        CHECK_PAGE(b, br_click(b, "rail.switcher") == 0 && br_click(b, "menu.81") == 0 && br_click(b, id) == 0);
        CHECK_PAGE(b, br_has(b, "signin.submit", NULL) && ui_db_int(r.f.d, SESSIONS) == had - 1);
        CHECK_PAGE(b, reloaded(b, "(" WEB_IN ") || " WEB_ASKED) && br_eval(b, "location.pathname", id, sizeof id) == 0 && !strcmp(id, "/signin"));
    }
done:
    br_close(b);
    room_close(&r);
}

/* unsent_preference:
 * - A preference changed just before its page is loaded again or closed is not lost: the next page stores it. (Web)
 */
static void test_unsent_preference(void) {
    room r;
    CHECK(web_room(&r) == 0);
    if (!r.f.d) return;
    static const char PREFS[] = "SELECT COUNT(*) FROM client_settings WHERE client_type='gui' AND key='prefs' AND value LIKE '%;M:1%'";
    static const char ON[] = "Reduce motion: On, selected";
    /* Until nothing is kept: told by the removal, which changes nothing in the document. */
    static const char NONE_KEPT[] =
        "new Promise((done) => { const none = () => !Object.keys(localStorage).some((k) => k.startsWith('oc.kept.')); if (none()) return done(1);"
        " const was = Storage.prototype.removeItem; Storage.prototype.removeItem = function (k) { was.call(this, k); if (none()) done(1); }; })";
    char url[80];
    browser *b = br_open();
    CHECK(b != NULL);
    if (b) {
        CHECK_PAGE(b, br_signin(b, r.f.d, "alice") == 0 && br_click(b, "tour.skip") == 0 && br_gone(b, "tour.card"));
        CHECK_PAGE(b, br_click(b, "rail.you") == 0 && br_click(b, "menu.70") == 0 && br_click(b, "prefs.cat.appearance") == 0 && br_has(b, "prefs.motion.1", NULL));
        /* The daemon away, so the change cannot have been sent; then the page gone, and all it held. */
        CHECK(ui_db_int(r.f.d, PREFS) == 0);
        ui_daemon_end(r.f.d);
        CHECK_PAGE(b, br_click(b, "prefs.motion.1") == 0 && br_has(b, "prefs.motion.1", ON) &&
                      br_click(b, "modal.button.save") == 0 && br_gone(b, "modal.button.save"));
        free(br_call(b, "Page.navigate", "{\"url\":\"about:blank\"}"));
        CHECK(br_until(b, "location.href === 'about:blank'"));
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && ui_db_int(r.f.d, PREFS) == 0);
        snprintf(url, sizeof url, "{\"url\":\"https://127.0.0.1:%d/app/\"}", ui_daemon_port(r.f.d));
        free(br_call(b, "Page.navigate", url));
        /* Stored, nothing of it kept any more, and what the page goes by. */
        CHECK_PAGE(b, br_has(b, "conv.1", NULL) && br_eval(b, NONE_KEPT, url, sizeof url) == 0);
        CHECK(ui_db_int(r.f.d, PREFS) == 1);
        CHECK_PAGE(b, br_click(b, "rail.you") == 0 && br_click(b, "menu.70") == 0 && br_click(b, "prefs.cat.appearance") == 0 && br_has(b, "prefs.motion.1", ON));
    }
done:
    br_close(b);
    room_close(&r);
}

/* Before the page's own scripts: no AudioWorklet, as in a browser without one, and the sound
 * that passes through a ScriptProcessorNode counted each way, in frames that are not silent.
 * The counts are on the document, so a wait on them ends with the sound and not with a time. */
static const char NO_WORKLET[] =
    "delete (window.BaseAudioContext || AudioContext).prototype.audioWorklet;"
    "const ocHeard = { mic: 0, spk: 0, passed: 0, threw: 0 };"
    "const loud = (b) => { const d = b.getChannelData(0); let k = 0; for (const v of d) if (Math.abs(v) > 0.001) k++; return k; };"
    "const on = Object.getOwnPropertyDescriptor(ScriptProcessorNode.prototype, 'onaudioprocess');"
    "Object.defineProperty(ScriptProcessorNode.prototype, 'onaudioprocess', { get() { return on.get.call(this); }, set(fn) {"
    "  on.set.call(this, !fn ? null : (ev) => {"
    "    try { fn(ev); } catch (e) { ocHeard.threw++; }"
    "    ocHeard.mic += loud(ev.inputBuffer); ocHeard.spk += loud(ev.outputBuffer); ocHeard.passed += ev.outputBuffer.length;"
    "    Object.assign(document.documentElement.dataset, ocHeard); }); } });";
/* `n` frames of sound the way `to`; or it threw, or ten seconds' worth of frames went by without.
 * A clip is recorded with more in it than its playing is asked for: coding it and starting it lose some. */
#define HEARD(to, n) "((d) => d." to " >= " #n " || d.threw > 0 || d.passed >= 480000)(document.documentElement.dataset)"
static long long counted(browser *b, const char *what) {
    char js[80], v[32] = "";
    snprintf(js, sizeof js, "document.documentElement.dataset.%s", what);
    return br_eval(b, js, v, sizeof v) == 0 ? atoll(v) : -1;
}
static int count_anew(browser *b) {
    char v[8];
    return br_eval(b, "(ocHeard.mic = ocHeard.spk = ocHeard.passed = 0, Object.assign(document.documentElement.dataset, ocHeard), 1)", v, sizeof v);
}

/* audio_fallback:
 * - Where the browser has no AudioWorklet, an audio clip still records the microphone and plays aloud. (Web)
 */
static void test_audio_fallback(void) {
    room r;
    CHECK(web_room(&r) == 0);
    if (!r.f.d) return;
    char id[100], *js = br_json(NO_WORKLET), *p = malloc(strlen(js) + 40);
    browser *b = br_open();
    CHECK(b != NULL);
    if (b) {
        sprintf(p, "{\"source\":%s}", js);
        free(br_call(b, "Page.enable", "{}"));
        free(br_call(b, "Page.addScriptToEvaluateOnNewDocument", p));
        CHECK_PAGE(b, br_signin(b, r.f.d, "alice") == 0 && br_click(b, "tour.skip") == 0 && br_gone(b, "tour.card"));
        /* Recorded, from the browser's own pretended microphone, which beeps. */
        CHECK_PAGE(b, br_click(b, "conv.1") == 0 && br_click(b, "composer.audio") == 0 && br_click(b, "rec.record") == 0 && br_has(b, "rec.stop", "Stop") && count_anew(b) == 0);
        CHECK_PAGE(b, br_until(b, HEARD("mic", 48000)) && counted(b, "threw") == 0 && counted(b, "mic") >= 48000);
        /* Reviewed aloud. Send is where Stop was, and a second press there at once is a double click, which sends nothing. */
        CHECK_PAGE(b, br_click(b, "rec.stop") == 0 && br_has(b, "player.play", NULL) && count_anew(b) == 0 && br_click(b, "player.play") == 0);
        CHECK_PAGE(b, br_until(b, HEARD("spk", 12000)) && counted(b, "threw") == 0 && counted(b, "spk") >= 12000);
        /* Sent, and played from the conversation: what is heard is what was recorded, kept and fetched. */
        CHECK_PAGE(b, br_click(b, "rec.send") == 0 && br_until(b, "document.querySelector('#oc-a11y [data-aid^=\"message.\"][data-aid*=\".audio.\"]')"));
        const long long att = ui_db_int(r.f.d, "SELECT attachment_id FROM attachment_media WHERE kind=3"), mid = ui_db_int(r.f.d, "SELECT message_id FROM attachments WHERE mime='audio/mp4'");
        snprintf(id, sizeof id, "message.%lld.audio.%lld", mid, att);
        CHECK_PAGE(b, att > 0 && mid > 0 && count_anew(b) == 0 && br_click(b, id) == 0);
        CHECK_PAGE(b, br_until(b, HEARD("spk", 12000)) && counted(b, "threw") == 0 && counted(b, "spk") >= 12000);
    }
done:
    br_close(b);
    free(p); free(js);
    room_close(&r);
}

int run_web_tests(void) {
    printf("web: the web client in a browser: its storage and its audio\n");
    FLOW(signed_in);
    FLOW(unsent_preference);
    FLOW(audio_fallback);
    return failures;
}
