/* wasmkit: WebAssembly apps run under limits, on WAMR's interpreter
 * (docs/details/APPS.md §10). A self-contained library, the one that links
 * WAMR: it loads and checks a module of an app's shape, runs it under a heap,
 * a stack and a CPU deadline, counts each module's memory apart, and hands
 * every call the module makes to its one host callback. The daemon's runtime
 * (libs/openchimed/src/ocd/apprt.c) runs modules with it, and an install
 * checks a package's module by it. An app is a module that imports only
 * `openchime.call` and `openchime.result` and exports `memory`, `oc_alloc` and
 * `oc_dispatch` (and, if it likes, `oc_init`); see apprt.h. */
#ifndef WK_WASMKIT_H
#define WK_WASMKIT_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct wk_app wk_app;

/* How a load or a run ended; the daemon gives each its own twin. */
enum { WK_OK, WK_ERROR, WK_DEADLINE, WK_HEAP, WK_STACK };

/* What an app may use, and how it reaches its host. */
typedef struct {
    size_t         heap_max;     /* its memory, the module's own and the runtime's for it */
    size_t         stack_max;    /* its stack */
    size_t         total_heap;   /* every app's memory together ... */
    atomic_size_t *total;        /* ... counted here, shared with whatever else counts there */
    uint32_t       cpu_ms;       /* CPU for oc_init at load */
    uint64_t       install;
    void          *ctx;          /* the host's call and its ctx: a method and its JSON arguments, the answer or NULL with why */
    char        *(*call)(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap);
} wk_cfg;

/* Whether `src` is a WebAssembly module: its entry ends in .wasm and it starts
 * with the module's magic and version. */
int wk_is(const char *name, const char *src, size_t len);

/* The module checked, instantiated and its oc_init run, under `cfg`'s limits.
 * NULL with why in `err`; `*rc` is then WK_ERROR, or the limit it met. */
wk_app *wk_new(const void *src, size_t len, const wk_cfg *cfg, int *rc, char *err, size_t cap);
void wk_free(wk_app *w);

/* Whether `src` is a module of an app's shape (its imports, its exports and
 * their types, every function's code), without instantiating or running it:
 * 0, or -1 with why in `err`. What an install checks a package's module by. */
int wk_check(const void *src, size_t len, char *err, size_t cap);

/* oc_dispatch(input) on this thread, stopped after `cpu_ms` of its CPU (the
 * daemon's own work in a host call not counted). WK_OK with the answer
 * (heap) in `*answer`; WK_DEADLINE when the CPU ran out; or
 * WK_ERROR, _HEAP or _STACK. `*used_ms` is the CPU it used. */
int wk_run(wk_app *w, const char *input, uint32_t cpu_ms, char **answer, uint64_t *used_ms);

/* The memory `w` holds now, in bytes. */
size_t wk_heap(const wk_app *w);

/* The run in progress on this thread, by its id (0 for none), and its CPU
 * timer's expiry delivered as the timer delivers it: an id whose run has
 * ended stops nothing. For the tests, which deliver one late. */
int  wk_run_now(void);
void wk_expire(int run);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The CPU every run is taken to use from here on, `ms`, all of it at its start:
 * a run allowed no more than that is stopped, and any other goes on for as long
 * as it likes. -1: the thread's own clock, as in what ships. For the tests. */
void wk_cpu_harness(int ms);
#endif

/* A worker thread done with WebAssembly, as it ends. */
void wk_thread_end(void);

#endif
