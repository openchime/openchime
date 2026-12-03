/* The auth pool (libs/openchimed/src/ocd/authpool.c), with no threads: checks
 * wait until ocd_authpool_seam_step makes them on this thread, one at a time. Every
 * check handed over comes back once, a right password matches and a wrong one
 * does not, a change's new password is derived only once the old one has
 * matched, a held pool starts nothing and counts what waits, and checks still
 * queued at stop come back unchecked. */

#include "ocd/authpool.h"
#include "ocd/auth.h"
#include "check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { N = 12 };
static int g_back[N + 2];
static int g_ok[N + 2];
static int g_returned;

static void done(ocd_auth_check *c, void *ctx) {
    (void)ctx;
    int i = (int)(intptr_t)c->owner;
    g_back[i]++;
    g_ok[i] = c->ok;
    g_returned++;
}

/* Make every check waiting, one step at a time. How many steps made one. */
static int step_all(ocd_authpool *p) {
    int n = 0;
    while (ocd_authpool_seam_step(p)) n++;
    return n;
}

/* A check of `pw` against a stored "right" at a low count. */
static ocd_auth_check *mk(int i, const char *pw) {
    ocd_auth_check *c = calloc(1, sizeof *c);
    memset(c->salt, 0x11, 16);
    c->slen = 16;
    c->mem = 1000;
    ocd_pw_derive("right", 5, c->salt, c->slen, c->mem, c->stored);
    c->password = pw;
    c->pwlen = strlen(pw);
    c->owner = (void *)(intptr_t)i;
    return c;
}

static void test_authpool_all(void) {
    memset(g_back, 0, sizeof g_back); memset(g_ok, 0, sizeof g_ok); g_returned = 0;
    ocd_authpool *p = ocd_authpool_start(0, done, NULL);
    CHECK(p != NULL);
    if (!p) return;
    ocd_auth_check *cs[N];
    for (int i = 0; i < N; i++) { cs[i] = mk(i, i % 3 ? "right" : "wrong"); ocd_authpool_submit(p, cs[i]); }
    /* Handed over, nothing is made until a step makes it: all wait. */
    CHECK(ocd_authpool_waiting(p) == N && g_returned == 0);
    /* One step, one check, the first handed over. */
    CHECK(ocd_authpool_seam_step(p) == 1);
    CHECK(g_returned == 1 && g_back[0] == 1 && ocd_authpool_waiting(p) == N - 1);
    CHECK(step_all(p) == N - 1);
    int bad = 0;
    for (int i = 0; i < N; i++) bad |= g_back[i] != 1 || g_ok[i] != (i % 3 ? 1 : 0);
    CHECK(g_returned == N && !bad);
    CHECK(ocd_authpool_seam_step(p) == 0);                  /* none left */

    /* A change: the new password's key, derived only after the old one matched. */
    ocd_auth_check *chg = mk(0, "right");
    chg->new_password = "fresh"; chg->new_pwlen = 5;
    memset(chg->new_salt, 0x22, sizeof chg->new_salt); chg->new_mem = 1000;
    ocd_auth_check *nochg = mk(1, "wrong");
    nochg->new_password = "fresh"; nochg->new_pwlen = 5;
    memset(nochg->new_salt, 0x22, sizeof nochg->new_salt); nochg->new_mem = 1000;
    int before = g_returned;
    ocd_authpool_submit(p, chg);
    ocd_authpool_submit(p, nochg);
    CHECK(step_all(p) == 2);
    CHECK(g_returned == before + 2);
    uint8_t want[OCD_PW_HASH_LEN];
    ocd_pw_derive("fresh", 5, chg->new_salt, sizeof chg->new_salt, 1000, want);
    CHECK(chg->ok == 1 && chg->derived == 1 && memcmp(chg->new_hash, want, sizeof want) == 0);
    CHECK(nochg->ok == 0 && nochg->derived == 0);

    /* Held: nothing starts, and what waits is counted. Released: all of it comes back. */
    before = g_returned;
    ocd_authpool_hold(p, 1);
    ocd_auth_check *h[3];
    for (int i = 0; i < 3; i++) { h[i] = mk(i, "right"); ocd_authpool_submit(p, h[i]); }
    /* The positive: all three were taken in and are counted as waiting; then
     * the negative, that a step while held makes none of them. */
    CHECK(ocd_authpool_waiting(p) == 3);
    CHECK(ocd_authpool_seam_step(p) == 0);
    CHECK(g_returned == before);
    ocd_authpool_hold(p, 0);
    CHECK(step_all(p) == 3);
    CHECK(g_returned == before + 3 && ocd_authpool_waiting(p) == 0);

    /* Stopped with checks queued: they come back, unchecked. */
    before = g_returned;
    ocd_authpool_hold(p, 1);
    ocd_auth_check *q[2];
    for (int i = 0; i < 2; i++) { q[i] = mk(N + i, "right"); ocd_authpool_submit(p, q[i]); }
    ocd_authpool_stop(p);
    CHECK(g_returned == before + 2 && g_back[N] == 1 && g_back[N + 1] == 1);
    CHECK(g_ok[N] == -1 && g_ok[N + 1] == -1);

    for (int i = 0; i < N; i++) free(cs[i]);
    free(chg); free(nochg);
    for (int i = 0; i < 3; i++) free(h[i]);
    for (int i = 0; i < 2; i++) free(q[i]);
}

int run_authpool_tests(void) {
    printf("test_authpool: checks come back once, right and wrong passwords, a change's derivation, hold, stop\n");
    test_authpool_all();
    return failures;
}
