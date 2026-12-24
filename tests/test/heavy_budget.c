/* Tests for the heavy work's memory budget (libs/openchimed/src/ocd/heavy_budget.c;
 * ARCH-111, ARCH-112, ARCH-116, ARCH-135). What they prove: asks that fit are
 * granted and others wait; released memory goes to the waiting in the streams'
 * priority order, then arrival; a waiting ask does not hold back a lower one that
 * fits; one larger than the budget runs alone and holds back what is below it; a
 * wait ends at once when granted, and withdraws when told to quit; the default budget. */
#include "check.h"
#include "ocd/heavy_budget.h"

#include <stdio.h>

#define MB (1024ull * 1024ull)

static uint16_t waiting(ocd_heavy *h, int stream) { ocd_heavy_status st; ocd_heavy_status_get(h, &st); return st.waiting[stream]; }
static uint64_t held(ocd_heavy *h) { ocd_heavy_status st; ocd_heavy_status_get(h, &st); return st.held; }

static void test_fit_and_wait(void) {
    ocd_heavy *h = ocd_heavy_new(100);
    ocd_heavy_ask a, b, c;
    CHECK(ocd_heavy_ask_for(h, &a, OCD_HEAVY_TTS, 60) == 1 && held(h) == 60);
    CHECK(ocd_heavy_ask_for(h, &b, OCD_HEAVY_EXPORT, 50) == 0 && waiting(h, OCD_HEAVY_EXPORT) == 1);
    /* A lower stream that fits is not held back by the export waiting. */
    CHECK(ocd_heavy_ask_for(h, &c, OCD_HEAVY_CALLREC, 30) == 1 && held(h) == 90);
    ocd_heavy_release(h, &a);
    CHECK(ocd_heavy_granted(h, &b) && held(h) == 80 && waiting(h, OCD_HEAVY_EXPORT) == 0);
    ocd_heavy_release(h, &b);
    ocd_heavy_release(h, &c);
    ocd_heavy_release(h, &c);                       /* twice: nothing */
    CHECK(held(h) == 0);
    ocd_heavy_free(h);
}

static void test_priority(void) {
    ocd_heavy *h = ocd_heavy_new(100);
    ocd_heavy_ask full, sum, exp1, exp2, tts;
    CHECK(ocd_heavy_ask_for(h, &full, OCD_HEAVY_CALLREC, 100) == 1);
    CHECK(ocd_heavy_ask_for(h, &sum, OCD_HEAVY_SUMMARY, 40) == 0);     /* first to arrive */
    CHECK(ocd_heavy_ask_for(h, &exp1, OCD_HEAVY_EXPORT, 30) == 0);
    CHECK(ocd_heavy_ask_for(h, &exp2, OCD_HEAVY_EXPORT, 30) == 0);
    CHECK(ocd_heavy_ask_for(h, &tts, OCD_HEAVY_TTS, 40) == 0);
    ocd_heavy_release(h, &full);
    /* Read-aloud first, then the exports in arrival order; the summary waits. */
    CHECK(ocd_heavy_granted(h, &tts) && ocd_heavy_granted(h, &exp1) && ocd_heavy_granted(h, &exp2) && !ocd_heavy_granted(h, &sum));
    ocd_heavy_release(h, &exp1);
    CHECK(!ocd_heavy_granted(h, &sum));
    ocd_heavy_release(h, &exp2);
    CHECK(ocd_heavy_granted(h, &sum) && held(h) == 80);
    ocd_heavy_release(h, &tts); ocd_heavy_release(h, &sum);
    /* Within a stream, arrival: the first export, then the second. */
    CHECK(ocd_heavy_ask_for(h, &full, OCD_HEAVY_STT, 100) == 1);
    CHECK(ocd_heavy_ask_for(h, &exp1, OCD_HEAVY_EXPORT, 60) == 0 && ocd_heavy_ask_for(h, &exp2, OCD_HEAVY_EXPORT, 60) == 0);
    ocd_heavy_release(h, &full);
    CHECK(ocd_heavy_granted(h, &exp1) && !ocd_heavy_granted(h, &exp2));
    ocd_heavy_release(h, &exp2);                    /* withdrawn while waiting */
    CHECK(waiting(h, OCD_HEAVY_EXPORT) == 0 && held(h) == 60);
    ocd_heavy_release(h, &exp1);
    ocd_heavy_free(h);
}

static void test_too_large(void) {
    ocd_heavy *h = ocd_heavy_new(100);
    ocd_heavy_ask small, big, below, above;
    CHECK(ocd_heavy_ask_for(h, &small, OCD_HEAVY_STT, 10) == 1);
    CHECK(ocd_heavy_ask_for(h, &big, OCD_HEAVY_EXPORT, 150) == 0);
    CHECK(ocd_heavy_ask_for(h, &below, OCD_HEAVY_SUMMARY, 10) == 0);   /* fits, but below it */
    CHECK(ocd_heavy_ask_for(h, &above, OCD_HEAVY_TTS, 10) == 1);       /* above it: granted */
    ocd_heavy_release(h, &small);
    CHECK(!ocd_heavy_granted(h, &big));
    ocd_heavy_release(h, &above);
    CHECK(ocd_heavy_granted(h, &big) && !ocd_heavy_granted(h, &below) && held(h) == 150);   /* alone */
    ocd_heavy_release(h, &big);
    CHECK(ocd_heavy_granted(h, &below));
    ocd_heavy_release(h, &below);
    ocd_heavy_free(h);
}

/* ---- waiting ----
 * Driven on one thread: an ask already granted is waited for not at all, and
 * a worker that is stopping withdraws its ask rather than wait. */
static int quit_now(void *ctx) { (void)ctx; return 1; }
static int quit_never(void *ctx) { (void)ctx; return 0; }

static void test_waits(void) {
    ocd_heavy *h = ocd_heavy_new(100);
    ocd_heavy_ask hold, sum;
    CHECK(ocd_heavy_ask_for(h, &hold, OCD_HEAVY_TTS, 80) == 1);
    CHECK(ocd_heavy_wait(h, &hold, quit_never, NULL) == 1);             /* granted: at once */
    CHECK(ocd_heavy_ask_for(h, &sum, OCD_HEAVY_SUMMARY, 60) == 0);
    CHECK(ocd_heavy_wait(h, &sum, quit_now, NULL) == 0);                /* the worker stops */
    CHECK(waiting(h, OCD_HEAVY_SUMMARY) == 0 && held(h) == 80);
    ocd_heavy_release(h, &hold);
    CHECK(held(h) == 0 && sum.state == 0);                              /* withdrawn, not granted later */
    ocd_heavy_free(h);
}

static void test_defaults(void) {
    CHECK(ocd_heavy_budget_bytes(10000 * MB, 0) == 6000 * MB);
    CHECK(ocd_heavy_budget_bytes(100 * MB, 0) == 256 * MB);          /* at least 256 */
    CHECK(ocd_heavy_budget_bytes(10000 * MB, 512) == 512 * MB);      /* the setting */
    CHECK(ocd_heavy_budget_bytes(10000 * MB, 100) == 256 * MB);
    /* A container's limit, when smaller than the machine, is what 60% is of. */
    int lim = -1;
    CHECK(ocd_heavy_limit_of(64000 * MB, "2147483648\n", NULL, &lim) == 2048 * MB && lim == 1);   /* cgroup v2 */
    CHECK(ocd_heavy_limit_of(64000 * MB, "max\n", NULL, &lim) == 64000 * MB && lim == 0);         /* no limit */
    CHECK(ocd_heavy_limit_of(64000 * MB, NULL, "1073741824\n", &lim) == 1024 * MB && lim == 1);   /* cgroup v1 */
    CHECK(ocd_heavy_limit_of(64000 * MB, NULL, "9223372036854771712\n", &lim) == 64000 * MB && lim == 0);   /* v1's none */
    CHECK(ocd_heavy_limit_of(1024 * MB, "4294967296", NULL, &lim) == 1024 * MB && lim == 0);      /* the machine is smaller */
    CHECK(ocd_heavy_limit_of(8000 * MB, "", "garbage", &lim) == 8000 * MB && lim == 0);
    CHECK(ocd_heavy_budget_bytes(ocd_heavy_limit_of(64000 * MB, "2147483648", NULL, NULL), 0) == 2048 * MB / 10 * 6);
    ocd_heavy_ask a;                                                /* no budget: everything granted */
    CHECK(ocd_heavy_ask_for(NULL, &a, OCD_HEAVY_TTS, 1ull << 40) == 1 && ocd_heavy_granted(NULL, &a));
    ocd_heavy_release(NULL, &a);
}

int run_heavy_budget_tests(void) {
    printf("test_heavy_budget: fit and wait, priority then arrival, a lower stream that fits, too large runs alone, waits and quitting, defaults and a container's limit\n");
    test_fit_and_wait();
    test_priority();
    test_too_large();
    test_waits();
    test_defaults();
    return failures;
}
