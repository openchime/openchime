/* The web client itself, and the chat a website embeds, in the machine's own browser with no window (browser.h): what only
 * the page's own code does -- its storage, its audio -- which nothing built natively runs. */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "browser.h"
#include "stubhttp.h"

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

/* A website that embeds the chat, whose own styles would undo it if they reached it, and whose
 * Content-Security-Policy allows the daemon what WEB-WIDGET.md §8 says and nothing more. */
typedef struct { int daemon; } site;
static void site_page(void *ctx, const stub_req *rq, stub_resp *rs) {
    const site *s = ctx;
    if (strcmp(rq->path, "/")) { stub_resp_text(rs, 404, "text/plain", "none\n"); return; }
    stub_resp_header(rs, "Content-Security-Policy: default-src 'none'; script-src https://127.0.0.1:%d; style-src 'nonce-own' https://127.0.0.1:%d; "
                         "connect-src https://127.0.0.1:%d wss://127.0.0.1:%d", s->daemon, s->daemon, s->daemon, s->daemon);
    stub_resp_text(rs, 200, "text/html; charset=utf-8",
                   "<!doctype html><title>Shop</title><style nonce=own>* { color: red; font-size: 40px } button, p, textarea, section { display: none !important }</style>"
                   "<h1>Shop</h1><script src=\"https://127.0.0.1:%d/widget/v1/widget.js\" async data-workspace=\"Acme\" data-color=\"#ffe600\"></script>", s->daemon);
}

/* The widget's own document, which the page's selectors and br_until do not see into. */
#define WG "document.querySelector('openchime-widget').shadowRoot"
/* Until `cond` is true of it, `w`: 1, or 0 when it says it could not be loaded. */
static int wg_until(browser *b, const char *cond) {
    char js[1200], v[8];
    snprintf(js, sizeof js, "new Promise((done) => { const w = " WG "; let on; const look = () => { let ok = false; try { ok = !!(%s); } catch (e) {} "
             "if (!ok && w.querySelector('.failed:not([hidden])') === null) return; if (on) on.disconnect(); done(ok ? 1 : 0); }; "
             "on = new MutationObserver(look); on.observe(w, { subtree: true, childList: true, attributes: true, characterData: true }); look(); })", cond);
    if (getenv("OC_UI_TRACE")) fprintf(stderr, "widget: until %s\n", cond);
    return br_eval(b, js, v, sizeof v) == 0 && v[0] == '1';
}
static int wg_is(browser *b, const char *cond) {
    char js[700], v[8];
    snprintf(js, sizeof js, "((w) => (%s) ? 1 : 0)(" WG ")", cond);
    return br_eval(b, js, v, sizeof v) == 0 && v[0] == '1';
}
/* A message in the chat, the visitor's own or not; and one still the visitor's alone. */
static int wg_shows(browser *b, const char *text, int mine) {
    char c[500];
    snprintf(c, sizeof c, "[...w.querySelectorAll('.said:not(.out)%s p')].some((p) => p.textContent === '%s')", mine ? ".mine" : ":not(.mine)", text);
    return wg_until(b, c);
}
/* `text` where the keyboard is; and that and Enter. */
static int wg_type(browser *b, const char *text) {
    char p[300];
    snprintf(p, sizeof p, "{\"text\":\"%s\"}", text);
    char *m = br_call(b, "Input.insertText", p);
    free(m);
    return m ? 0 : -1;
}
static int wg_say(browser *b, const char *text) { return wg_type(b, text) == 0 ? br_key(b, "Enter", 13) : -1; }
#define WG_BUTTON(name) "[..." WG ".querySelectorAll('button')].find((e) => e.textContent === '" name "')"
#define WG_OPEN "!w.querySelector('.panel').hidden && w.activeElement === w.querySelector('textarea')"

/* The site on a server of its own, and a daemon it may embed the chat of, which lands in #general; `more`, a setting beside, or NULL. */
static stub_http *widget_room(room *r, site *s, const char *more) {
    char path[1024], web[1200], now[64], origins[100];
    memset(r, 0, sizeof *r);
    stub_http *h = stub_http_start(site_page, s, NULL, NULL);
    if (!h) return NULL;
    oc_test_tree_path("build", path, sizeof path);
    snprintf(web, sizeof web, "OPENCHIME_DEV_HARNESS_WEB=%s", path);
    snprintf(now, sizeof now, "OPENCHIME_HARNESS_WALL_MS=%lld", (long long)time(NULL) * 1000);
    snprintf(origins, sizeof origins, "OPENCHIME_WIDGET_ORIGINS=http://127.0.0.1:%d", stub_http_port(h));
    const char *env[] = { web, now, "OPENCHIME_WIDGET=on", origins, "OPENCHIME_WIDGET_CHANNEL=general", more, NULL };
    if (room_open(r, env) != 0) { room_close(r); stub_http_stop(h); r->f.d = NULL; return NULL; }
    s->daemon = ui_daemon_port(r->f.d);
    return h;
}
static int site_open(browser *b, stub_http *h) {
    char url[80];
    snprintf(url, sizeof url, "{\"url\":\"http://127.0.0.1:%d/\"}", stub_http_port(h));
    char *m = br_call(b, "Page.navigate", url);
    free(m);
    return m && br_until(b, "document.querySelector('h1') && document.querySelector('openchime-widget')");
}
static const char VISITORS[] = "SELECT COUNT(*) FROM widget_sessions";

/* widget_chat:
 * - A site that includes the widget's script shows its bubble, and loads the chat behind it only when pressed. (Web)
 * - A visitor's message opens the chat, and a reply in its thread is shown as it is posted; one who writes nothing is nobody to the daemon. (Web)
 * - The chat is opened, written in and closed with the keyboard alone, and a reply while it is closed marks the bubble. (Web)
 * - The chat is there again, with all that was said, when the site is loaded again. (Web)
 * - The site's styles do not reach the chat, and text on the site's colour is black or white, whichever reads on it. (Web)
 * - A message past the limit says it was not sent, and can be sent again. (Web)
 */
static void test_widget_chat(void) {
    room r;
    site s;
    char v[40], text[40];
    stub_http *h = widget_room(&r, &s, NULL);
    CHECK(h != NULL);
    if (!h) return;
    browser *b = br_open();
    CHECK(b != NULL);
    if (b) {
        CHECK_PAGE(b, site_open(b, h) && br_eval(b, "performance.getEntriesByType('resource').filter((e) => e.name.includes('/panel.')).length", v, sizeof v) == 0 && !strcmp(v, "0"));
        CHECK_PAGE(b, wg_is(b, "w.querySelector('.bubble').getAttribute('aria-label') === 'Chat with Acme'") &&
                      wg_is(b, "getComputedStyle(w.querySelector('.bubble')).color === 'rgb(0, 0, 0)'"));
        /* Opened, with the keyboard, which is then in the box to write in. */
        CHECK_PAGE(b, wg_is(b, "(w.querySelector('.bubble').focus(), 1)") && br_key(b, " ", 32) == 0 && wg_until(b, WG_OPEN));
        CHECK_PAGE(b, wg_is(b, "w.querySelector('textarea').getBoundingClientRect().height > 20 && getComputedStyle(w.querySelector('.note')).fontSize === '14px' && "
                            "getComputedStyle(document.querySelector('h1')).color === 'rgb(255, 0, 0)'"));
        CHECK(ui_db_int(r.f.d, VISITORS) == 0);
        CHECK_PAGE(b, wg_say(b, "Where is my order?") == 0 && wg_shows(b, "Where is my order?", 1) && wg_is(b, "!w.querySelector('.out')"));
        const uint64_t root = (uint64_t)ui_db_int(r.f.d, "SELECT thread_root FROM widget_sessions");
        CHECK(ui_db_int(r.f.d, VISITORS) == 1 && root > 0 && said(r.f.d, 1, "Where is my order?") == 1);
        CHECK_PAGE(b, chan_reply(&r.bob, 1, root, 0, "It ships today: https://shop.test/t/1.") == 0 && wg_shows(b, "It ships today: https://shop.test/t/1.", 0));
        CHECK_PAGE(b, wg_is(b, "w.querySelector('.log a').getAttribute('href') === 'https://shop.test/t/1' && "
                            "getComputedStyle(w.querySelector('.mine p')).backgroundColor === 'rgb(255, 230, 0)'"));
        /* Closed by Escape, to the bubble; which says when there is something new. */
        CHECK_PAGE(b, br_key(b, "Escape", 27) == 0 && wg_until(b, "w.querySelector('.panel').hidden && w.activeElement === w.querySelector('.bubble') && w.querySelector('.dot').hidden"));
        CHECK_PAGE(b, chan_reply(&r.bob, 1, root, 0, "Anything else?") == 0 &&
                      wg_until(b, "!w.querySelector('.dot').hidden && w.querySelector('.bubble').getAttribute('aria-label') === 'Chat with Acme, new reply'"));
        /* The site loaded again: the same visitor, and all of it. */
        CHECK_PAGE(b, br_eval(b, "(window.before = 1)", v, sizeof v) == 0);
        free(br_call(b, "Page.reload", "{}"));
        CHECK_PAGE(b, br_until(b, "!window.before && document.querySelector('openchime-widget')") && br_press_of(b, WG ".querySelector('.bubble')") == 0);
        CHECK_PAGE(b, wg_until(b, WG_OPEN) && wg_until(b, "[...w.querySelectorAll('.said p')].map((p) => p.textContent).join('|') === "
                                                          "'Where is my order?|It ships today: https://shop.test/t/1.|Anything else?'"));
        /* Ten in a minute are taken, the first among them; the eleventh is the visitor's still. */
        for (int i = 2; i <= 10; i++) {
            snprintf(text, sizeof text, "More, %d", i);
            CHECK_PAGE(b, wg_say(b, text) == 0 && wg_shows(b, text, 1));
        }
        CHECK_PAGE(b, wg_say(b, "One too many") == 0 && wg_until(b, "w.querySelector('.out .why').textContent.startsWith('Too many messages')"));
        CHECK(said(r.f.d, 1, "One too many") == 0 && ui_db_int(r.f.d, VISITORS) == 1);
        CHECK(ui_advance(r.f.d, NULL, 0, 61000, 61000) == 0);
        CHECK_PAGE(b, br_press_of(b, WG_BUTTON("Send again")) == 0 && wg_shows(b, "One too many", 1) && said(r.f.d, 1, "One too many") == 1);
    }
done:
    br_close(b);
    room_close(&r);
    stub_http_stop(h);
}

/* Before the site's own scripts: every WebSocket refused, as by a proxy that knows none. */
static const char NO_SOCKET[] = "{\"source\":\"const W = WebSocket; window.WebSocket = function (u) { return new W(u + '.none'); };\"}";

/* widget_polls:
 * - Where no WebSocket can be had, the chat is carried on by polling, both ways. (Web)
 * - With the daemon gone the chat says the connection was lost, keeps what was written, and carries on when asked to. (Web)
 */
static void test_widget_polls(void) {
    room r;
    site s;
    stub_http *h = widget_room(&r, &s, NULL);
    CHECK(h != NULL);
    if (!h) return;
    browser *b = br_open();
    CHECK(b != NULL);
    if (b) {
        free(br_call(b, "Page.enable", "{}"));
        free(br_call(b, "Page.addScriptToEvaluateOnNewDocument", NO_SOCKET));
        CHECK_PAGE(b, site_open(b, h) && br_press_of(b, WG ".querySelector('.bubble')") == 0 && wg_until(b, WG_OPEN));
        CHECK_PAGE(b, wg_say(b, "Is anyone there?") == 0 && wg_shows(b, "Is anyone there?", 1));
        const uint64_t root = (uint64_t)ui_db_int(r.f.d, "SELECT thread_root FROM widget_sessions");
        CHECK_PAGE(b, root > 0 && chan_reply(&r.bob, 1, root, 0, "We are.") == 0 && wg_shows(b, "We are.", 0));
        /* Gone: said, and what is written then is not taken for sent. */
        ui_daemon_end(r.f.d);
        CHECK_PAGE(b, wg_until(b, "w.querySelector('.lost').textContent.startsWith('The connection was lost.')"));
        CHECK_PAGE(b, wg_say(b, "Good, thanks") == 0 && wg_until(b, "w.querySelector('.out .why').textContent.startsWith('This was not sent.')"));
        CHECK(ui_daemon_restart(r.f.d, NULL) == 0);
        CHECK_PAGE(b, br_press_of(b, WG_BUTTON("Try again")) == 0 && wg_until(b, "!w.querySelector('.lost').textContent"));
        CHECK_PAGE(b, br_press_of(b, WG_BUTTON("Send again")) == 0 && wg_shows(b, "Good, thanks", 1) && wg_is(b, "!w.querySelector('.out')"));
        CHECK(said(r.f.d, 1, "Good, thanks") == 1 && ui_db_int(r.f.d, VISITORS) == 1);
    }
done:
    br_close(b);
    room_close(&r);
    stub_http_stop(h);
}

/* widget_away:
 * - Outside the hours it is answered in, a visitor who writes is told when somebody will reply, by their own clock, and can leave an email address. (Web)
 * - The address is in the chat, where the team reads it, and is not asked for again; a reply takes the notice away. (Web)
 */
static void test_widget_away(void) {
    static const char D[7][10] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    room r;
    site s;
    char hours[60], cond[200];
    const time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    const char *day = D[(lt.tm_wday + 2) % 7];             /* not today, whatever the hour */
    snprintf(hours, sizeof hours, "OPENCHIME_WIDGET_HOURS=%.3s 09:00-17:00", day);
    stub_http *h = widget_room(&r, &s, hours);
    CHECK(h != NULL);
    if (!h) return;
    browser *b = br_open();
    CHECK(b != NULL);
    if (b) {
        CHECK_PAGE(b, site_open(b, h) && br_press_of(b, WG ".querySelector('.bubble')") == 0 && wg_until(b, WG_OPEN) && wg_is(b, "!w.querySelector('.away')"));
        CHECK_PAGE(b, wg_say(b, "Is anyone there?") == 0 && wg_shows(b, "Is anyone there?", 1));
        snprintf(cond, sizeof cond, "/^We.ll reply after .*%s.* 0?9:00/.test(w.querySelector('.away p').textContent)", day);
        CHECK_PAGE(b, wg_until(b, cond));
        static const char LEAVE[] = WG_BUTTON("Send address");
        CHECK_PAGE(b, wg_is(b, "(w.querySelector('.away input').focus(), w.querySelector('.away button').disabled)") && wg_type(b, "dana@example.com") == 0);
        CHECK_PAGE(b, wg_until(b, "!w.querySelector('.away button').disabled") && br_press_of(b, LEAVE) == 0 &&
                      wg_shows(b, "My email address is dana@example.com", 1));
        CHECK_PAGE(b, wg_until(b, "w.querySelector('.away') && !w.querySelector('.away input')"));
        const uint64_t root = (uint64_t)ui_db_int(r.f.d, "SELECT thread_root FROM widget_sessions WHERE email='dana@example.com'");
        CHECK(root > 0 && said(r.f.d, 1, "My email address is dana@example.com") == 1);
        CHECK_PAGE(b, chan_reply(&r.bob, 1, root, 0, "We are now.") == 0 && wg_shows(b, "We are now.", 0) && wg_is(b, "!w.querySelector('.away')"));
    }
done:
    br_close(b);
    room_close(&r);
    stub_http_stop(h);
}

int run_web_tests(void) {
    printf("web: the web client in a browser, and the chat a website embeds\n");
    FLOW(signed_in);
    FLOW(unsent_preference);
    FLOW(audio_fallback);
    FLOW(widget_chat);
    FLOW(widget_polls);
    FLOW(widget_away);
    return failures;
}
