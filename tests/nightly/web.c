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

int run_web_tests(void) {
    printf("web: the web client in a browser: its storage and its audio\n");
    FLOW(signed_in);
    return failures;
}
