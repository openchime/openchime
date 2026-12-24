/* Tests for wasmkit (libs/wasmkit/src/wk/, docs/details/APPS.md §10): modules
 * put together in memory (wasm_mod.h) checked, loaded and run under their
 * limits, each one's memory counted apart, and their two imports reaching the
 * host callback, alone, with no daemon. */
#include "check.h"
#include "wk/wasmkit.h"
#include "wasm_mod.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_method[64], g_args[200];

static char *host(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap) {
    (void)ctx; (void)install;
    snprintf(g_method, sizeof g_method, "%s", method);
    snprintf(g_args, sizeof g_args, "%s", args);
    if (!strcmp(method, "no")) { snprintf(err, cap, "refused"); return NULL; }
    char *a = malloc(32);
    if (a) snprintf(a, 32, "yes:%s", method);
    return a;
}

static atomic_size_t g_total;

static wk_cfg cfg(void) {
    wk_cfg c = { 4u << 20, 64u << 10, 8u << 20, &g_total, 30, 1, NULL, host };
    return c;
}

static wk_app *load(const wm_spec *s, int *rc, char *err, size_t cap) {
    static uint8_t m[4096];
    size_t n = wm_build(s, m, sizeof m);
    wk_cfg c = cfg();
    return n ? wk_new(m, n, &c, rc, err, cap) : NULL;
}

/* Run `in`: its end, and the answer when `want` is given. */
static int ran(wk_app *w, const char *in, int want_rc, const char *want) {
    char *a = NULL;
    uint64_t used = 0;
    wk_cpu_harness(want_rc == WK_DEADLINE ? 30 : 0);      /* what it uses, of the 30 ms it may */
    int rc = wk_run(w, in, 30, &a, &used);
    wk_cpu_harness(0);
    int ok = rc == want_rc && (!want || (a && !strcmp(a, want)));
    if (!ok) printf("    run: rc %d answer %s\n", rc, a ? a : "(none)");
    free(a);
    return ok;
}

/* A module answers, reaches its host through its two imports, and hears a refusal. */
static void test_runs_and_calls(void) {
    char err[300];
    int rc;
    wm_spec echo = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    wk_app *w = load(&echo, &rc, err, sizeof err);
    CHECK(w && rc == WK_OK);
    CHECK(ran(w, "hello", WK_OK, "hello") && ran(w, "", WK_OK, ""));
    wk_free(w);
    wm_spec caller = { .imports = WM_CALL | WM_RESULT, .pages = 1, .nf = 2,
                       .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_CALLER) } };
    w = load(&caller, &rc, err, sizeof err);
    CHECK(w != NULL);
    CHECK(ran(w, "kv.get", WK_OK, "yes:kv.get") && !strcmp(g_method, "kv.get") && !strcmp(g_args, "kv.get"));
    CHECK(ran(w, "no", WK_OK, "refused"));
    wk_free(w);
}

/* The limits: a loop that calls nothing stopped at its CPU deadline, memory
 * grown past the cap, a stack past its own; the module runs again after each. */
static void test_limits(void) {
    char err[300];
    int rc;
    wm_spec spin = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_SPIN) } };
    wm_spec grow = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_GROW) } };
    wm_spec deep = { .pages = 1, .nf = 3, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_DEEP), WM_F(NULL, 0, WM_DOWN) } };
    wk_app *s = load(&spin, &rc, err, sizeof err), *g = load(&grow, &rc, err, sizeof err), *d = load(&deep, &rc, err, sizeof err);
    CHECK(s && g && d);
    if (s) CHECK(ran(s, "spin", WK_DEADLINE, NULL) && ran(s, "", WK_OK, ""));
    if (g) CHECK(ran(g, "grow", WK_HEAP, NULL) && ran(g, "", WK_OK, "") && wk_heap(g) <= (4u << 20));
    if (d) CHECK(ran(d, "deep", WK_STACK, NULL) && ran(d, "", WK_OK, ""));
    wk_free(s); wk_free(g); wk_free(d);
    /* More memory than the cap from the start: refused as it loads. */
    wm_spec big = { .pages = 128, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    CHECK(load(&big, &rc, err, sizeof err) == NULL && rc == WK_HEAP);
    CHECK(atomic_load(&g_total) == 0);
}

/* Each module's memory is its own: two counted apart, both in the total, and
 * what one held given back when it goes. */
static void test_heaps_apart(void) {
    char err[300];
    int rc;
    wm_spec small = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    wm_spec large = { .pages = 20, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    wk_app *x = load(&small, &rc, err, sizeof err), *y = load(&large, &rc, err, sizeof err);
    CHECK(x && y);
    if (!x || !y) { wk_free(x); wk_free(y); return; }
    size_t hx = wk_heap(x), hy = wk_heap(y);
    CHECK(hx >= 65536 && hx < 20 * 65536 && hy >= 20 * 65536);
    CHECK(atomic_load(&g_total) == hx + hy);
    CHECK(ran(x, "both", WK_OK, "both") && wk_heap(y) == hy);
    wk_free(y);
    CHECK(atomic_load(&g_total) == wk_heap(x));
    wk_free(x);
    CHECK(atomic_load(&g_total) == 0);
}

/* The install's check: a module of an app's shape passes, without running;
 * each other is refused, saying why. */
static void test_check(void) {
    static uint8_t m[4096];
    char err[300];
    wm_spec good = { .pages = 1, .nf = 3, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO), WM_F("oc_init", 2, WM_INIT_SPIN) } };
    size_t n = wm_build(&good, m, sizeof m);
    CHECK(wk_check(m, n, err, sizeof err) == 0);        /* its oc_init would never end: it is not run */
    wm_spec wasi = { .imports = WM_WASI, .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } };
    n = wm_build(&wasi, m, sizeof m);
    CHECK(wk_check(m, n, err, sizeof err) == -1 && strstr(err, "wasi_snapshot_preview1.proc_exit"));
    wm_spec wrong = { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 0, WM_ALLOC) } };
    n = wm_build(&wrong, m, sizeof m);
    CHECK(wk_check(m, n, err, sizeof err) == -1 && strstr(err, "no oc_dispatch"));
    wm_spec own = { .pages = 1, .nf = 3, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO), WM_F("free", 0, WM_ALLOC) } };
    n = wm_build(&own, m, sizeof m);
    CHECK(wk_check(m, n, err, sizeof err) == -1 && strstr(err, "exports free"));
    CHECK(wk_check("not a module", 12, err, sizeof err) == -1 && !strcmp(err, "it is not a WebAssembly module"));
    CHECK(wk_is("app.wasm", "\0asm\1\0\0\0", 8) && !wk_is("app.js", "\0asm\1\0\0\0", 8) && !wk_is("app.wasm", "\0asm\2\0\0\0", 8));
    CHECK(atomic_load(&g_total) == 0);
}

int run_wasmkit_tests(void) {
    atomic_init(&g_total, 0);
    wk_cpu_harness(0);
    test_runs_and_calls();
    test_limits();
    test_heaps_apart();
    test_check();
    wk_thread_end();
    return failures;
}
