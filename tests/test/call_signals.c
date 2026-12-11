/* Signals in a call (occ/share.h, CALLS.md §5.8): the reaction packet's round
 * trip and refusals, the one-a-second limit, and raised hands listed in the
 * order they went up. */
#include "check.h"
#include "occ/share.h"

#include <string.h>

static void test_call_signals(void) {
    uint8_t buf[8];
    for (int i = 0; i < OCC_N_REACTIONS; i++) {
        CHECK(occ_react_encode(i, buf, sizeof buf) == 2 && buf[0] == OCC_CALLPKT_REACT);
        CHECK(occ_react_decode(buf, 2) == i);
        CHECK(OCC_REACTIONS[i] && OCC_REACTIONS[i][0]);
    }
    CHECK(occ_react_encode(OCC_N_REACTIONS, buf, sizeof buf) == 0 && occ_react_encode(-1, buf, sizeof buf) == 0);
    CHECK(occ_react_encode(0, buf, 1) == 0);
    buf[0] = OCC_CALLPKT_REACT; buf[1] = OCC_N_REACTIONS; CHECK(occ_react_decode(buf, 2) < 0);
    buf[1] = 0; CHECK(occ_react_decode(buf, 1) < 0 && occ_react_decode(buf, 3) < 0);
    buf[0] = OCC_CALLPKT_STATE; CHECK(occ_react_decode(buf, 2) < 0);
    CHECK(!strcmp(OCC_REACTIONS[0], "\xF0\x9F\x91\x8D"));        /* 👍 first */

    /* One a second: the first goes, the next within the second does not. */
    int64_t last = 0;
    CHECK(occ_react_allow(&last, 5000) && last == 5000);
    CHECK(!occ_react_allow(&last, 5999) && last == 5000);
    CHECK(occ_react_allow(&last, 6000) && last == 6000);

    /* The flags are bits of their own. */
    CHECK((OCC_STATE_MUTED & OCC_STATE_HAND) == 0 && (OCC_STATE_HAND & OCC_STATE_BRB) == 0 && OCC_STATE_MUTED == 1);

    /* Hands in the order raised; those down are not listed. */
    int64_t raised[5] = { 300, 0, 100, 200, 0 };
    int order[5];
    CHECK(occ_hands_order(raised, 5, order) == 3);
    CHECK(order[0] == 2 && order[1] == 3 && order[2] == 0);
    int64_t none[2] = { 0, 0 };
    CHECK(occ_hands_order(none, 2, order) == 0);
}

int run_call_signals_tests(void) {
    printf("test_call_signals: signals in a call -- the reaction packet's round trip and refusals, "
           "one a second, raised hands in the order they went up\n");
    test_call_signals();
    return failures;
}
