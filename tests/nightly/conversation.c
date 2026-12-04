/* The conversation proof (docs/details/TESTING.md, "The nightly suite"): the
 * harness build of the daemon, started as a deployment starts it, and two
 * harness builds of the graphical client, alice's and bob's, each signed in
 * through the daemon's page. Alice writes to bob and bob sees it; bob answers
 * and alice sees that. Every step ends on a command's answer or the daemon's
 * barrier, and four key frames are compared with their goldens. */
#include "check.h"
#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T0 1767268800000ull   /* 2026-01-01 12:00 UTC: the daemon's and every client's held clock */

#define USERS "alice:pw-alice-harness:owner,bob:pw-bob-harness:member"

/* Whether the conversation `c` shows has `text` in it. */
static int shows(ui_client *c, const char *text) {
    char *t = ui_tree(c);
    int has = t && strstr(t, text) != NULL;
    free(t);
    return has;
}

/* `text` written in the composer and sent; done once the daemon has it and its
 * fan-out has reached both clients. */
static int say(ui_client *from, ui_client *to, const char *text) {
    return ui_click_id(from, "composer") == 0 && ui_text(from, text) == 0 && ui_key(from, "Return", 0, 0) == 0 &&
           ui_sync(from) == 0 && ui_sync(to) == 0;
}

static void test_conversation(void) {
    ui_daemon *d = ui_daemon_start(USERS, T0);
    CHECK(d != NULL);
    if (!d) return;
    ui_client *a = ui_client_start(&UI_DEFAULT, T0);
    ui_client *b = ui_client_start(&UI_DEFAULT, T0);
    CHECK(a != NULL && b != NULL);
    if (a && b) {
        CHECK(ui_signin(a, d, "alice", "pw-alice-harness") == 0);
        CHECK(ui_signin(b, d, "bob", "pw-bob-harness") == 0);
        CHECK(ui_sync(a) == 0);
        CHECK(ui_sync(b) == 0);
        CHECK(ui_check(a, "conversation", "alice-before-send", &UI_DEFAULT) == 0);

        CHECK(say(a, b, "Hello Bob, this is Alice."));
        CHECK(shows(b, "Hello Bob, this is Alice."));
        CHECK(ui_check(b, "conversation", "bob-received", &UI_DEFAULT) == 0);

        CHECK(say(b, a, "Hi Alice, Bob here."));
        CHECK(shows(a, "Hi Alice, Bob here."));
        CHECK(ui_check(a, "conversation", "alice-reply-received", &UI_DEFAULT) == 0);
        CHECK(ui_check(b, "conversation", "bob-after-reply", &UI_DEFAULT) == 0);
    }
    ui_client_stop(a);
    ui_client_stop(b);
    ui_daemon_stop(d);
}

int run_conversation_tests(void) {
    printf("conversation: the harness daemon and two harness clients; alice writes, bob sees it and answers, "
           "alice sees that; four key frames against their goldens\n");
    /* Before any program starts: without the goldens there is nothing to
     * compare with, and that is a failure, never a skip. */
    if (ui_goldens_ready() != 0) { failures++; return failures; }
    test_conversation();
    if (ui_baseline() == 1) ui_goldens_print_manifest();
    return failures;
}
