/* The per-address connection count (libs/openchimed/src/ocd/srccount.c): an address counted n
 * times reads n, reads 0 once each count is given back, and removing one
 * address from the middle of a cluster leaves the rest reachable -- checked
 * against a plain array as the reference, through a written script over
 * addresses chosen by the slot they hash to, whose cluster wraps the table's end. */

#include "ocd/srccount.h"
#include "check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_basics(void) {
    ocd_srccount m;
    CHECK(ocd_srccount_init(&m, 12) == -1);                /* not a power of two */
    CHECK(ocd_srccount_init(&m, 8) == 0);
    CHECK(ocd_srccount_inc(&m, "") == -1);                 /* "" is "empty" */
    CHECK(ocd_srccount_get(&m, "") == 0);
    CHECK(ocd_srccount_get(&m, "10.0.0.1") == 0);
    CHECK(ocd_srccount_inc(&m, "10.0.0.1") == 1);
    CHECK(ocd_srccount_inc(&m, "10.0.0.1") == 2);          /* the same key, counted up */
    CHECK(ocd_srccount_get(&m, "10.0.0.1") == 2 && m.n == 1);
    CHECK(ocd_srccount_get(&m, "10.0.0.10") == 0);         /* a prefix is another address */
    ocd_srccount_dec(&m, "192.0.2.9");                     /* missing: no effect */
    CHECK(m.n == 1);
    ocd_srccount_dec(&m, "10.0.0.1");
    CHECK(ocd_srccount_get(&m, "10.0.0.1") == 1 && m.n == 1);
    ocd_srccount_dec(&m, "10.0.0.1");
    CHECK(ocd_srccount_get(&m, "10.0.0.1") == 0 && m.n == 0);
    /* Half full is the bound: a fifth address into 8 slots is refused, while
     * another connection from one already held is not. */
    CHECK(ocd_srccount_inc(&m, "a") == 1 && ocd_srccount_inc(&m, "b") == 1);
    CHECK(ocd_srccount_inc(&m, "c") == 1 && ocd_srccount_inc(&m, "d") == 1);
    CHECK(ocd_srccount_inc(&m, "e") == -1);
    CHECK(ocd_srccount_inc(&m, "d") == 2);
    char big[OCD_SRC_LEN + 4];
    memset(big, '1', sizeof big - 1); big[sizeof big - 1] = '\0';
    CHECK(ocd_srccount_inc(&m, big) == -1);                /* longer than any address */
    ocd_srccount_free(&m);
}

/* Against a reference, through a written script: addresses chosen by the slot
 * they hash to, so that a cluster forms at the table's end and wraps to its
 * start, other addresses' homes fall inside it, a count goes up and down
 * without the address leaving, and removals cut the cluster at its start, in
 * its middle and where an address that is home stays put. After every step,
 * every address reads as the reference says, and the count agrees. */
enum { CAP = 16 };

/* The slot `src` takes alone in an empty table: its home. */
static size_t home_of(const char *src) {
    ocd_srccount m;
    size_t s = CAP;
    if (ocd_srccount_init(&m, CAP) != 0) return s;
    ocd_srccount_inc(&m, src);
    for (size_t i = 0; i < CAP; i++) if (strcmp(m.keys[i], src) == 0) s = i;
    ocd_srccount_free(&m);
    return s;
}

/* The `nth` address (from 0) of the form 10.0.x.y whose home is `slot`, into `out`. */
static int addr_homed(size_t slot, int nth, char *out, size_t cap) {
    for (int i = 0; i < 65536; i++) {
        snprintf(out, cap, "10.0.%d.%d", i >> 8, i & 255);
        if (home_of(out) == slot && nth-- == 0) return 0;
    }
    return -1;
}

enum { A1, A2, A3, B, C, D, E, F, G, H, NK };
enum { INC, DEC };

static void test_scripted_against_reference(void) {
    /* A1..A3 home in the last slot, B in the first, C in the second, D in the
     * fourth, E..H further on. */
    static char name[NK][OCD_SRC_LEN];
    static const struct { int k; size_t slot; int nth; } WHERE[NK] = {
        { A1, CAP - 1, 0 }, { A2, CAP - 1, 1 }, { A3, CAP - 1, 2 }, { B, 0, 0 }, { C, 1, 0 },
        { D, 3, 0 }, { E, 5, 0 }, { F, 7, 0 }, { G, 9, 0 }, { H, 11, 0 },
    };
    int found = 1;
    for (int i = 0; i < NK; i++)
        found &= addr_homed(WHERE[i].slot, WHERE[i].nth, name[WHERE[i].k], sizeof name[0]) == 0;
    CHECK(found);
    if (!found) return;

    static const struct { int op, k; } SCRIPT[] = {
        { INC, A1 }, { INC, A2 }, { INC, A3 },       /* the last slot, then wrapped to 0 and 1 */
        { INC, B }, { INC, C }, { INC, D },          /* homes inside the cluster: 2, 3, 4 */
        { INC, B }, { INC, B }, { DEC, B },          /* counted up and down: B stays, at 2 */
        { DEC, A2 },                                 /* the middle: the rest shift back over the wrap */
        { DEC, A1 },                                 /* its start, at the table's end */
        { DEC, C },                                  /* D, at home behind it, stays */
        { INC, A1 }, { INC, A2 }, { INC, E }, { INC, F }, { INC, G },
        { INC, H },                                  /* past half full: refused */
        { DEC, H },                                  /* not there: nothing */
        { INC, A3 },                                 /* one already held: still counted */
        { DEC, B }, { DEC, B }, { INC, H },          /* B gone: room again */
        { DEC, A3 }, { DEC, A3 }, { DEC, A1 }, { DEC, A2 }, { DEC, D }, { DEC, E }, { DEC, F },
        { DEC, G }, { DEC, H },
    };
    ocd_srccount m;
    CHECK(ocd_srccount_init(&m, CAP) == 0);
    int count[NK] = { 0 };
    size_t n = 0;
    int bad_rc = 0, bad_get = 0, bad_n = 0;
    for (size_t s = 0; s < sizeof SCRIPT / sizeof SCRIPT[0]; s++) {
        int k = SCRIPT[s].k;
        if (SCRIPT[s].op == INC) {
            int rc = ocd_srccount_inc(&m, name[k]);
            int want = count[k] ? ++count[k] : n < CAP / 2 ? (n++, count[k] = 1) : -1;
            if (rc != want) { printf("  step %zu: inc %d, want %d\n", s, rc, want); bad_rc = 1; }
        } else {
            ocd_srccount_dec(&m, name[k]);
            if (count[k] && --count[k] == 0) n--;
        }
        for (int q = 0; q < NK; q++)
            if (ocd_srccount_get(&m, name[q]) != count[q]) {
                printf("  step %zu: %s reads %d, want %d\n", s, name[q], ocd_srccount_get(&m, name[q]), count[q]);
                bad_get = 1;
            }
        bad_n |= m.n != n;
        /* The script does what it says: after the first three, the cluster
         * runs from the table's last slot round to its first. */
        if (s == 2) CHECK(!strcmp(m.keys[CAP - 1], name[A1]) && !strcmp(m.keys[0], name[A2]) &&
                          !strcmp(m.keys[1], name[A3]));
    }
    CHECK(!bad_rc);
    CHECK(!bad_get);
    CHECK(!bad_n && m.n == 0);
    ocd_srccount_free(&m);
}

/* The key a source is counted under: IPv4 as it is, IPv6 by its /64 -- one host
 * can vary its address across a /64 -- and an IPv4-mapped address as its IPv4
 * address, so a client has one key however it arrived. */
static void test_source_key(void) {
    static const struct { const char *in, *want; } T[] = {
        { "10.0.0.1",                    "10.0.0.1" },
        { "2001:db8:1:2:aaaa::1",        "2001:db8:1:2::/64" },
        { "2001:db8:1:2:ffff:ffff:ffff:ffff", "2001:db8:1:2::/64" },
        { "2001:db8:1:3::1",             "2001:db8:1:3::/64" },
        { "::ffff:192.0.2.7",            "192.0.2.7" },
        { "::1",                         "::/64" },
        { "not-an-address",              "not-an-address" },
        { "",                            "" },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        char k[OCD_SRC_LEN];
        ocd_source_key(T[i].in, k, sizeof k);
        if (strcmp(k, T[i].want) != 0) printf("  key(%s) = %s, want %s\n", T[i].in, k, T[i].want);
        CHECK(strcmp(k, T[i].want) == 0);
    }
    /* In the map: two addresses in one /64 are one source; another /64 is not. */
    ocd_srccount m;
    CHECK(ocd_srccount_init(&m, 8) == 0);
    CHECK(ocd_srccount_inc(&m, "2001:db8:1:2::a") == 1);
    CHECK(ocd_srccount_inc(&m, "2001:db8:1:2::b") == 2);
    CHECK(ocd_srccount_get(&m, "2001:db8:1:2::c") == 2);
    CHECK(ocd_srccount_get(&m, "2001:db8:1:3::a") == 0);
    CHECK(ocd_srccount_inc(&m, "::ffff:10.0.0.9") == 1 && ocd_srccount_get(&m, "10.0.0.9") == 1);
    ocd_srccount_dec(&m, "2001:db8:1:2::a");
    CHECK(ocd_srccount_get(&m, "2001:db8:1:2::b") == 1);
    ocd_srccount_free(&m);
}

int run_srccount_tests(void) {
    printf("test_srccount: count up and down, the half-full bound, a written script against a reference, keys by /64\n");
    test_basics();
    test_source_key();
    test_scripted_against_reference();
    return failures;
}
