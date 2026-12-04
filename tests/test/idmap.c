/* The net loop's id -> pointer map (libs/openchimed/src/ocd/idmap.c): every key put is found,
 * every key deleted is gone, and deleting from the middle of a cluster leaves
 * the rest reachable -- checked against a plain array as the reference, through
 * a written script of puts and deletes over keys chosen by the slot they hash
 * to, whose cluster wraps the table's end. */

#include "ocd/idmap.h"
#include "check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_basics(void) {
    ocd_idmap m;
    CHECK(ocd_idmap_init(&m, 100) == -1);           /* not a power of two */
    CHECK(ocd_idmap_init(&m, 16) == 0);
    int a, b;
    CHECK(ocd_idmap_put(&m, 0, &a) == -1);          /* 0 is "empty" */
    CHECK(ocd_idmap_get(&m, 0) == NULL);
    CHECK(ocd_idmap_put(&m, 7, &a) == 0);
    CHECK(ocd_idmap_get(&m, 7) == &a);
    CHECK(ocd_idmap_put(&m, 7, &b) == 0);           /* replace, not a second entry */
    CHECK(ocd_idmap_get(&m, 7) == &b && m.n == 1);
    ocd_idmap_del(&m, 99);                          /* missing: no effect */
    CHECK(m.n == 1);
    ocd_idmap_del(&m, 7);
    CHECK(ocd_idmap_get(&m, 7) == NULL && m.n == 0);
    /* Half full is the bound: the ninth distinct key into 16 slots is refused. */
    for (uint64_t k = 1; k <= 8; k++) CHECK(ocd_idmap_put(&m, k, &a) == 0);
    CHECK(ocd_idmap_put(&m, 9, &a) == -1);
    CHECK(ocd_idmap_put(&m, 8, &b) == 0);           /* a replace still is not */
    ocd_idmap_free(&m);
}

/* Against a reference, through a written script: keys chosen by the slot they
 * hash to, so that a cluster forms at the table's end and wraps to its start,
 * other keys' homes fall inside it, and deletes cut it at its start, in its
 * middle and where a key that is home stays put. After every step, every key
 * is found or not as the reference says, and the count agrees. */
enum { CAP = 16 };

/* The slot `key` takes alone in an empty table: its home. */
static size_t home_of(uint64_t key) {
    ocd_idmap m;
    int v;
    size_t s = CAP;
    if (ocd_idmap_init(&m, CAP) != 0) return s;
    ocd_idmap_put(&m, key, &v);
    for (size_t i = 0; i < CAP; i++) if (m.keys[i] == key) s = i;
    ocd_idmap_free(&m);
    return s;
}

/* The `nth` key (from 0) whose home is `slot`. */
static uint64_t key_homed(size_t slot, int nth) {
    for (uint64_t k = 1; k < 100000; k++)
        if (home_of(k) == slot && nth-- == 0) return k;
    return 0;
}

enum { A1, A2, A3, B, C, D, E, F, G, H, NK };
enum { PUT, DEL };

static void test_scripted_against_reference(void) {
    /* A1..A3 home in the last slot, B in the first, C in the second, D in the
     * fourth, E..H anywhere their homes put them. */
    uint64_t key[NK];
    key[A1] = key_homed(CAP - 1, 0); key[A2] = key_homed(CAP - 1, 1); key[A3] = key_homed(CAP - 1, 2);
    key[B] = key_homed(0, 0); key[C] = key_homed(1, 0); key[D] = key_homed(3, 0);
    key[E] = key_homed(5, 0); key[F] = key_homed(7, 0); key[G] = key_homed(9, 0); key[H] = key_homed(11, 0);
    int found = 1;
    for (int i = 0; i < NK; i++) found &= key[i] != 0;
    CHECK(found);
    if (!found) return;

    static const struct { int op, k; } SCRIPT[] = {
        { PUT, A1 }, { PUT, A2 }, { PUT, A3 },       /* the last slot, then wrapped to 0 and 1 */
        { PUT, B }, { PUT, C }, { PUT, D },          /* homes inside the cluster: 2, 3, 4 */
        { PUT, B },                                  /* a replace, not a second entry */
        { DEL, A2 },                                 /* the middle: the rest shift back over the wrap */
        { DEL, A1 },                                 /* its start, at the table's end */
        { DEL, C },                                  /* D, at home behind it, stays */
        { PUT, A1 }, { PUT, A2 }, { PUT, E }, { PUT, F }, { PUT, G },
        { PUT, H },                                  /* past half full: refused */
        { DEL, H },                                  /* not there: nothing */
        { DEL, B }, { PUT, H },                      /* room again */
        { DEL, A3 }, { DEL, A1 }, { DEL, A2 }, { DEL, D }, { DEL, E }, { DEL, F }, { DEL, G }, { DEL, H },
    };
    ocd_idmap m;
    CHECK(ocd_idmap_init(&m, CAP) == 0);
    static int vals[NK];
    int present[NK] = { 0 };
    size_t n = 0;
    int bad_rc = 0, bad_get = 0, bad_n = 0;
    for (size_t s = 0; s < sizeof SCRIPT / sizeof SCRIPT[0]; s++) {
        int k = SCRIPT[s].k;
        if (SCRIPT[s].op == PUT) {
            int rc = ocd_idmap_put(&m, key[k], &vals[k]);
            int want = present[k] || n < CAP / 2 ? 0 : -1;
            if (!present[k] && want == 0) { present[k] = 1; n++; }
            if (rc != want) { printf("  step %zu: put rc %d, want %d\n", s, rc, want); bad_rc = 1; }
        } else {
            ocd_idmap_del(&m, key[k]);
            if (present[k]) { present[k] = 0; n--; }
        }
        for (int q = 0; q < NK; q++)
            if (ocd_idmap_get(&m, key[q]) != (present[q] ? (void *)&vals[q] : NULL)) {
                printf("  step %zu: key %d found wrongly\n", s, q);
                bad_get = 1;
            }
        bad_n |= m.n != n;
        /* The script does what it says: after the first three puts, the
         * cluster runs from the table's last slot round to its first. */
        if (s == 2) CHECK(m.keys[CAP - 1] == key[A1] && m.keys[0] == key[A2] && m.keys[1] == key[A3]);
    }
    CHECK(!bad_rc);
    CHECK(!bad_get);
    CHECK(!bad_n && m.n == 0);
    ocd_idmap_free(&m);
}

int run_idmap_tests(void) {
    printf("test_idmap: put/get/replace/delete, the half-full bound, and a written script against a reference\n");
    test_basics();
    test_scripted_against_reference();
    return failures;
}
