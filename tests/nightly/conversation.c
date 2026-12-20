/* The conversation proof (docs/details/TESTING.md, "The nightly suite"): the
 * harness build of the daemon, started as a deployment starts it, and two
 * harness builds of the graphical client, alice's and bob's, each signed in
 * through the daemon's page. Alice writes to bob and bob sees it; bob answers
 * and alice sees that. Every step ends on a command's answer or the daemon's
 * barrier, and four key frames are compared with their baseline frames. */
#include "check.h"
#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_conversation(void) {
    ui_daemon *d = ui_daemon_start(UI_USERS, UI_T0);
    CHECK(d != NULL);
    if (!d) return;
    ui_client *a = ui_client_start(&UI_DEFAULT, UI_T0);
    ui_client *b = ui_client_start(&UI_DEFAULT, UI_T0);
    CHECK(a != NULL && b != NULL);
    if (a && b) {
        CHECK(ui_signin(a, d, "alice", "pw-alice-harness") == 0);
        CHECK(ui_signin(b, d, "bob", "pw-bob-harness") == 0);
        CHECK(ui_sync(a) == 0);
        CHECK(ui_sync(b) == 0);
        CHECK(ui_check(a, "conversation", "alice-before-send", &UI_DEFAULT) == 0);

        CHECK(ui_say(a, b, "Hello Bob, this is Alice."));
        CHECK(ui_shows(b, "Hello Bob, this is Alice."));
        CHECK(ui_check(b, "conversation", "bob-received", &UI_DEFAULT) == 0);

        CHECK(ui_say(b, a, "Hi Alice, Bob here."));
        CHECK(ui_shows(a, "Hi Alice, Bob here."));
        CHECK(ui_check(a, "conversation", "alice-reply-received", &UI_DEFAULT) == 0);
        CHECK(ui_check(b, "conversation", "bob-after-reply", &UI_DEFAULT) == 0);
    }
    ui_client_stop(a);
    ui_client_stop(b);
    ui_daemon_stop(d);
}

int run_conversation_tests(void) {
    printf("conversation: the harness daemon and two harness clients; alice writes, bob sees it and answers, "
           "alice sees that; four key frames against their baseline frames\n");
    /* Before any program starts: without the baseline there is nothing to
     * compare with, and that is a failure, never a skip. */
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(conversation);
    return failures;
}
