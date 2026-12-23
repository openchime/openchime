/* The harness's repeatable bytes (libs/ocsys/src/ocs/random.c, and the daemon's
 * and the end-to-end cryptography's own draws through it): what they prove is
 * that with a seed the same caller's same call gives the same bytes whatever
 * others ask between, that another seed, caller or call gives others, and that
 * with none the system's generator answers. */
#include "ocs/random.h"
#include "ocd/auth.h"
#include "ocx/hpke.h"
#include "check.h"

#include <stdio.h>
#include <string.h>

static int first(uint8_t out[40])  { return ocs_random_bytes(out, 40); }
static int second(uint8_t out[40]) { return ocs_random_bytes(out, 40); }
static int daemons(uint8_t out[40]) { return ocd_rand_bytes(out, 40); }
static int keys(uint8_t out[40])    { return ocx_e2e_random(out, 40); }

static void test_random_seeded(void) {
    static int (*const DRAW[])(uint8_t *) = { first, second, daemons, keys };
    enum { N = sizeof DRAW / sizeof DRAW[0] };
    uint8_t a[N][2][40], b[N][2][40], c[40];
    /* Each asked twice, one after another; then again in another order. */
    ocs_random_seed_harness("one");
    for (int i = 0; i < N; i++) for (int k = 0; k < 2; k++) CHECK(DRAW[i](a[i][k]) == 0);
    ocs_random_seed_harness("one");
    for (int k = 0; k < 2; k++) for (int i = N - 1; i >= 0; i--) CHECK(DRAW[i](b[i][k]) == 0);
    CHECK(memcmp(a, b, sizeof a) == 0);
    for (int i = 0; i < 2 * N; i++)
        for (int j = i + 1; j < 2 * N; j++) CHECK(memcmp(a[i / 2][i % 2], a[j / 2][j % 2], 40) != 0);
    ocs_random_seed_harness("two");
    CHECK(first(c) == 0 && memcmp(c, a[0][0], 40) != 0);
    /* A length that is no multiple of the generator's word: a prefix, and nothing past it. */
    uint8_t d[8] = { 0, 0, 0, 0, 0, 0xAA, 0xAA, 0xAA };
    ocs_random_seed_harness("one");
    CHECK(ocs_random_seeded_harness("first", d, 5) == 1 && memcmp(d, a[0][0], 5) == 0 && d[5] == 0xAA);
    /* None: the system's. */
    ocs_random_seed_harness(NULL);
    CHECK(ocs_random_seeded_harness("first", d, 5) == 0);
    for (int i = 0; i < N; i++) CHECK(DRAW[i](b[i][0]) == 0 && DRAW[i](b[i][1]) == 0 && memcmp(b[i][0], b[i][1], 40) != 0 && memcmp(b[i][0], a[i][0], 40) != 0);
}

int run_random_tests(void) {
    printf("test_random: a seed's bytes by caller and call, another seed's, and the system's with none\n");
    test_random_seeded();
    return failures;
}
