/* The workspace checklist's steps (libs/ocapp/src/oca/onboarding.c): each
 * ticks from what the client holds, and one ticked before stays ticked. */

#include <stdio.h>
#include <string.h>

#include "check.h"
#include "oca/onboarding.h"

/* A model of one owner, `me`, in a workspace of `n_users` people. */
static void model_of(oca_model *m, oca_member *users, size_t n_users) {
    memset(m, 0, sizeof *m);
    m->authed = 1;
    m->user_id = 1;
    for (size_t i = 0; i < n_users; i++) {
        memset(&users[i], 0, sizeof users[i]);
        users[i].user_id = (uint64_t)(i + 1);
        snprintf(users[i].name, sizeof users[i].name, "u%zu", i + 1);
    }
    m->users = users;
    m->n_users = n_users;
}

/* Nothing done: none ticked; each step by what shows it; and kept ones stay. */
static void test_steps(void) {
    static oca_model m;
    static oca_member users[3];
    model_of(&m, users, 1);
    CHECK(oca_setup_steps(&m, 0, 0) == 0);
    /* Notifications on on this device. */
    CHECK(oca_setup_steps(&m, 1, 0) == (1u << 4));
    /* A profile picture of my own; someone else's is not mine. */
    model_of(&m, users, 2);
    users[1].avatar_id = 9;
    CHECK(oca_setup_steps(&m, 0, 0) == (1u << 1));          /* someone else here: invited */
    users[0].avatar_id = 7;
    CHECK(oca_setup_steps(&m, 0, 0) == ((1u << 1) | (1u << 3)));
    /* Nobody but me, an agent, or a deactivated account is not someone invited. */
    model_of(&m, users, 3);
    users[1].agent = 1; users[2].disabled = 1;
    CHECK((oca_setup_steps(&m, 0, 0) & (1u << 1)) == 0);
    /* A channel I made, and a message I posted, in it; a call's chat or a DM I
     * made, or someone else's message, are neither. */
    model_of(&m, users, 1);
    static oca_channel ch[3];
    static oca_msg msgs[2];
    memset(ch, 0, sizeof ch); memset(msgs, 0, sizeof msgs);
    ch[0].channel_id = 10; ch[0].kind = OCW_CHANNEL_KIND_DM; ch[0].creator_id = 1;
    ch[1].channel_id = 11; ch[1].kind = OCW_CHANNEL_KIND; ch[1].creator_id = 1; ch[1].call_id = 5;
    ch[2].channel_id = 12; ch[2].kind = OCW_CHANNEL_KIND; ch[2].creator_id = 2;
    msgs[0].author_id = 2;
    ch[2].msgs = msgs; ch[2].n_msgs = 1;
    m.channels = ch; m.n_channels = 3;
    CHECK(oca_setup_steps(&m, 0, 0) == 0);
    ch[2].creator_id = 1;
    CHECK(oca_setup_steps(&m, 0, 0) == (1u << 0));
    msgs[1].author_id = 1;
    ch[2].n_msgs = 2;
    CHECK(oca_setup_steps(&m, 0, 0) == ((1u << 0) | (1u << 2)));
    /* What was ticked before stays, whatever the model says now. */
    m.n_channels = 0;
    CHECK(oca_setup_steps(&m, 0, (1u << 0) | (1u << 2)) == ((1u << 0) | (1u << 2)));
}

int run_checklist_tests(void) {
    printf("checklist: the setup steps\n");
    test_steps();
    return failures;
}
