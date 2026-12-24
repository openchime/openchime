/* pykit: Python apps run under limits, on MicroPython (docs/details/APPS.md
 * §10). A self-contained library, the one that links MicroPython: it compiles
 * and runs an app's source under a heap, a stack and a CPU deadline, each app
 * with an interpreter of its own, and hands every call the app makes to its one
 * host callback. The daemon's runtime (libs/openchimed/src/ocd/apprt.c) runs
 * apps with it, and an install checks a package's source by it.
 *
 * An app defines `dispatch(input)`, or its prelude does for it: given a run's
 * input, a string, it returns its answer as one. Its way out is
 * `__host(method, json)`. */
#ifndef PYK_PYKIT_H
#define PYK_PYKIT_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct pyk_app pyk_app;

/* How a load or a run ended; the daemon gives each its own twin. */
enum { PYK_OK, PYK_ERROR, PYK_DEADLINE, PYK_HEAP, PYK_STACK };

/* What an app may use, and how it reaches its host. */
typedef struct {
    size_t         heap_max;     /* its memory, the interpreter's own for it included */
    size_t         stack_max;    /* its stack */
    size_t         total_heap;   /* every app's memory together ... */
    atomic_size_t *total;        /* ... counted here, shared with whatever else counts there; NULL for none */
    uint32_t       cpu_ms;       /* CPU to load it, at first and again after a stop */
    uint64_t       install;
    void          *ctx;          /* the host's call and its ctx: a method and its JSON arguments, the answer or NULL with why */
    char        *(*call)(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap);
    const char    *prelude;      /* run before the app, its names apart from the app's but for those in its __all__; kept by the caller; NULL for none */
} pyk_cfg;

/* A run still going this long past its deadline, in a built-in operation that
 * looks at nothing, is stopped where it stands. In CPU, like the deadline. */
#define PYK_GRACE_MS 50

/* Whether an entry named `name` is Python: it ends in .py. */
int pyk_is(const char *name);

/* The source compiled and run once, under `cfg`'s limits. NULL with why in
 * `err`; `*rc` is then PYK_ERROR, or the limit it met. */
pyk_app *pyk_new(const char *name, const char *src, size_t len, const pyk_cfg *cfg, int *rc, char *err, size_t cap);
void pyk_free(pyk_app *w);

/* Whether `src` compiles, without running it: 0, or -1 with why in `err`, its
 * line named. What an install checks a package's source by. */
int pyk_check(const char *name, const char *src, size_t len, char *err, size_t cap);

/* dispatch(input) on this thread, stopped after `cpu_ms` of its CPU (the
 * daemon's own work in a host call not counted). PYK_OK with the answer (heap)
 * in `*answer`, or the way it ended. `*used_ms` is the CPU it used. An app
 * stopped in the middle of a built-in operation is made again from its source
 * by its next run, so what it held in its globals is gone. */
int pyk_run(pyk_app *w, const char *input, uint32_t cpu_ms, char **answer, uint64_t *used_ms);

/* The memory `w` holds now, in bytes. */
size_t pyk_heap(const pyk_app *w);

/* How many times `w` has been made again after a stop. For the tests. */
int pyk_remade(const pyk_app *w);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The CPU every run is taken to use from here on, `ms`, all of it at its start:
 * a run allowed no more than that is stopped, and any other goes on for as long
 * as it likes. With `stuck`, a run stopped is left where it stands, as one is
 * that is inside an operation that does not end. -1: the thread's own clock, as
 * in what ships. For the tests. */
void pyk_cpu_harness(int ms, int stuck);
#endif

#endif
