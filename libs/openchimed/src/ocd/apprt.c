/* The in-workspace apps' runtime: see apprt.h. */
#include "ocd/activity.h"
#include "ocd/apprt.h"
#include "ocs/clock.h"
#include "pyk/pykit.h"
#include "wk/wasmkit.h"

#include "quickjs.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- an app ----------------------------------------------------------------------- */

enum { OVERRUNS_KEPT = 8, BUDGET_SLOTS = 60 };

typedef struct app {
    struct app     *next;
    uint64_t        install;
    ocd_apprt      *rt;
    JSRuntime      *jrt;
    JSContext      *ctx;
    wk_app         *wasm;              /* a WebAssembly app's module, in place of the two above */
    pyk_app        *py;                /* a Python app's interpreter, likewise */
    pthread_mutex_t run;               /* one run of it at a time */
    int             off, quarantined, gone;
    /* the run in progress: its CPU clock's start, and what stopped it */
    struct timespec started;
    int             stop;              /* OCD_APPRT_* the interrupt handler chose */
    int             hit_total;         /* the shared heap refused it */
    /* CPU used, a slot a second over the last minute; overruns' times */
    uint64_t        cpu_ms[BUDGET_SLOTS];
    uint64_t        cpu_sec[BUDGET_SLOTS];
    uint64_t        overrun_at[OVERRUNS_KEPT];
    int             refs;
} app;

enum { JOB_RUN = 0, JOB_LOAD, JOB_TASK };

typedef struct job {
    struct job *next;
    int         kind;
    uint64_t    install, ticket;
    char       *input;              /* a run's input; a load's source */
    size_t      input_len;
    char       *name;               /* a load's file name */
    void      (*fn)(void *);        /* a task */
    void       *arg;
    /* a waited-for run (ocd_apprt_run): its end, here */
    int         waited, finished, rc;
    char       *answer;
    int         busy;               /* queued: counted among the apps' jobs (activity.h) until freed */
} job;

struct ocd_apprt {
    ocd_apprt_limits limits;
    ocd_apprt_host   host;
    pthread_mutex_t  mu;
    pthread_cond_t   more, ended;
    app             *apps;
    job             *head, *tail;
    pthread_t       *threads;
    int              n_threads, stopping, off;
    int              running;           /* jobs with a worker now */
    uint64_t         next_ticket;
    atomic_size_t    heap;              /* every app's, together */
};

/* ---- the heap: an app's counted by QuickJS, every app's here ------------------------- */

typedef struct { size_t size; size_t pad; } hdr;

static void *a_malloc(void *opaque, size_t size) {
    app *a = opaque;
    size_t now = atomic_fetch_add(&a->rt->heap, size);
    if (now + size > a->rt->limits.total_heap) {
        atomic_fetch_sub(&a->rt->heap, size);
        a->hit_total = 1;
        return NULL;
    }
    hdr *h = malloc(sizeof *h + size);
    if (!h) { atomic_fetch_sub(&a->rt->heap, size); return NULL; }
    h->size = size;
    return h + 1;
}

static void *a_calloc(void *opaque, size_t count, size_t size) {
    if (size && count > (size_t)-1 / size) return NULL;
    void *p = a_malloc(opaque, count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

static void a_free(void *opaque, void *ptr) {
    app *a = opaque;
    if (!ptr) return;
    hdr *h = (hdr *)ptr - 1;
    atomic_fetch_sub(&a->rt->heap, h->size);
    free(h);
}

static size_t a_usable(const void *ptr) { return ptr ? ((const hdr *)ptr - 1)->size : 0; }

static void *a_realloc(void *opaque, void *ptr, size_t size) {
    app *a = opaque;
    if (!ptr) return a_malloc(opaque, size);
    if (!size) { a_free(opaque, ptr); return NULL; }
    hdr *h = (hdr *)ptr - 1;
    size_t old = h->size;
    if (size > old) {
        size_t now = atomic_fetch_add(&a->rt->heap, size - old);
        if (now + (size - old) > a->rt->limits.total_heap) {
            atomic_fetch_sub(&a->rt->heap, size - old);
            a->hit_total = 1;
            return NULL;
        }
    }
    hdr *n = realloc(h, sizeof *n + size);
    if (!n) {
        if (size > old) atomic_fetch_sub(&a->rt->heap, size - old);
        return NULL;
    }
    if (size < old) atomic_fetch_sub(&a->rt->heap, old - size);
    n->size = size;
    return n + 1;
}

static const JSMallocFunctions MF = { a_calloc, a_malloc, a_free, a_realloc, a_usable };

/* ---- CPU ----------------------------------------------------------------------------- */

/* The CPU a run has used, set by a test instead of read from the thread's clock
 * (ocd_apprt_cpu_harness): -1 reads the clock. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#ifdef OC_HARNESS
static atomic_int g_cost = 0;
#else
static atomic_int g_cost = -1;
#endif
void ocd_apprt_cpu_harness(int ms) {
    atomic_store(&g_cost, ms);
    wk_cpu_harness(ms);
    pyk_cpu_harness(ms, 0);
}
static int cpu_held(void) { return atomic_load(&g_cost); }
#else
static int cpu_held(void) { return -1; }
#endif

static uint64_t cpu_ms_since(const struct timespec *t0) {
    if (cpu_held() >= 0) return (uint64_t)cpu_held();
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    int64_t ms = (int64_t)(t.tv_sec - t0->tv_sec) * 1000 + (t.tv_nsec - t0->tv_nsec) / 1000000;
    return ms > 0 ? (uint64_t)ms : 0;
}

static uint64_t now_sec(void) { return ocs_clock_mono_ms() / 1000; }

/* CPU the app used in the last minute, before this run. */
static uint64_t minute_used(const app *a) {
    uint64_t now = now_sec(), used = 0;
    for (int i = 0; i < BUDGET_SLOTS; i++)
        if (a->cpu_sec[i] + BUDGET_SLOTS > now) used += a->cpu_ms[i];
    return used;
}

static void minute_add(app *a, uint64_t ms) {
    uint64_t now = now_sec();
    int i = (int)(now % BUDGET_SLOTS);
    if (a->cpu_sec[i] != now) { a->cpu_sec[i] = now; a->cpu_ms[i] = 0; }
    a->cpu_ms[i] += ms;
}

/* Called by QuickJS now and then while the app's JavaScript runs. */
static int interrupt(JSContext *ctx, void *opaque) {
    (void)ctx;
    app *a = opaque;
    if (a->stop) return 1;
    uint64_t ms = cpu_ms_since(&a->started);
    if (ms > a->rt->limits.deadline_ms) { a->stop = OCD_APPRT_DEADLINE; return 1; }
    if (minute_used(a) + ms > a->rt->limits.budget_ms) { a->stop = OCD_APPRT_BUDGET; return 1; }
    return 0;
}

/* ---- the one host function ---------------------------------------------------------- */

/* __host(method, json): the daemon's answer, parsed by the app's own code. */
static JSValue host_call(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    app *a = JS_GetContextOpaque(ctx);
    if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1]))
        return JS_ThrowTypeError(ctx, "__host(method, json): two strings");
    const char *method = JS_ToCString(ctx, argv[0]);
    size_t alen = 0;
    const char *args = JS_ToCStringLen(ctx, &alen, argv[1]);
    if (!method || !args || strlen(args) != alen) {
        JS_FreeCString(ctx, method);
        JS_FreeCString(ctx, args);
        return JS_ThrowTypeError(ctx, "__host: the arguments are not text");
    }
    char err[200] = "not allowed";
    /* The time the daemon spends answering is not the app's. */
    struct timespec t0;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t0);
    char *ans = a->rt->host.call ? a->rt->host.call(a->rt->host.ctx, a->install, method, args, err, sizeof err) : NULL;
    uint64_t spent = cpu_held() >= 0 ? 0 : cpu_ms_since(&t0);
    a->started.tv_sec += (time_t)(spent / 1000);
    a->started.tv_nsec += (long)(spent % 1000) * 1000000L;
    if (a->started.tv_nsec >= 1000000000L) { a->started.tv_sec++; a->started.tv_nsec -= 1000000000L; }
    JS_FreeCString(ctx, method);
    JS_FreeCString(ctx, args);
    if (!ans) return JS_ThrowTypeError(ctx, "%s", err);
    JSValue v = JS_NewString(ctx, ans);
    free(ans);
    return v;
}

/* ---- making and ending an app ---------------------------------------------------- */

static void app_drop_js(app *a) {
    if (a->ctx) JS_FreeContext(a->ctx);
    if (a->jrt) JS_FreeRuntime(a->jrt);
    wk_free(a->wasm);
    pyk_free(a->py);
    a->ctx = NULL;
    a->jrt = NULL;
    a->wasm = NULL;
    a->py = NULL;
}

/* The context: the language's own objects and __host, nothing else. */
static int app_make_js(app *a) {
    a->jrt = JS_NewRuntime2(&MF, a);
    if (!a->jrt) return -1;
    JS_SetMemoryLimit(a->jrt, a->rt->limits.heap_max);
    JS_SetMaxStackSize(a->jrt, a->rt->limits.stack_max);
    JS_SetInterruptHandler(a->jrt, interrupt, a);
    a->ctx = JS_NewContextRaw(a->jrt);
    if (!a->ctx) return -1;
    if (JS_AddIntrinsicBaseObjects(a->ctx) || JS_AddIntrinsicDate(a->ctx) || JS_AddIntrinsicEval(a->ctx) ||
        JS_AddIntrinsicRegExp(a->ctx) || JS_AddIntrinsicJSON(a->ctx) || JS_AddIntrinsicMapSet(a->ctx) ||
        JS_AddIntrinsicPromise(a->ctx) || JS_AddIntrinsicTypedArrays(a->ctx) || JS_AddIntrinsicBigInt(a->ctx) ||
        JS_AddIntrinsicAToB(a->ctx))
        return -1;
    JS_AddIntrinsicRegExpCompiler(a->ctx);
    JS_SetContextOpaque(a->ctx, a);
    JSValue g = JS_GetGlobalObject(a->ctx);
    int rc = JS_SetPropertyStr(a->ctx, g, "__host", JS_NewCFunction(a->ctx, host_call, "__host", 2));
    JS_FreeValue(a->ctx, g);
    return rc < 0 ? -1 : 0;
}

static app *app_find(ocd_apprt *rt, uint64_t install) {
    for (app *a = rt->apps; a; a = a->next) if (a->install == install && !a->gone) return a;
    return NULL;
}

static void app_unref(ocd_apprt *rt, app *a) {
    if (--a->refs > 0 || !a->gone) return;
    app **pp = &rt->apps;
    while (*pp && *pp != a) pp = &(*pp)->next;
    if (*pp) *pp = a->next;
    app_drop_js(a);
    pthread_mutex_destroy(&a->run);
    free(a);
}

/* The exception pending in `a`, as words and as what stopped it. */
static int exception_of(app *a, char *err, size_t cap) {
    JSValue ex = JS_GetException(a->ctx);
    const char *s = JS_ToCString(a->ctx, ex);
    int rc = OCD_APPRT_ERROR;
    if (a->stop) rc = a->stop;
    else if (a->hit_total) rc = OCD_APPRT_HEAP;
    else if (s && !strcmp(s, "InternalError: out of memory")) rc = OCD_APPRT_HEAP;
    else if (s && strstr(s, "Maximum call stack size exceeded")) rc = OCD_APPRT_STACK;
    if (err && cap) snprintf(err, cap, "%s", s ? s : "an exception");
    JS_FreeCString(a->ctx, s);
    JS_FreeValue(a->ctx, ex);
    return rc;
}

static void run_begin(app *a) {
    JS_UpdateStackTop(a->jrt);           /* this thread's stack, not the last one's */
    a->stop = 0;
    a->hit_total = 0;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a->started);
}

/* Settled promises' jobs run, within the same limits. */
static int drain_jobs(app *a) {
    JSContext *c = NULL;
    for (;;) {
        int r = JS_ExecutePendingJob(a->jrt, &c);
        if (r <= 0) return r;
    }
}

int ocd_apprt_load(ocd_apprt *rt, uint64_t install, const char *name, const char *src, size_t len, char *err, size_t cap) {
    if (err && cap) err[0] = '\0';
    if (!rt || !install || !src) return -1;
    app *a = calloc(1, sizeof *a);
    if (!a) return -1;
    a->install = install;
    a->rt = rt;
    a->refs = 1;
    pthread_mutex_init(&a->run, NULL);
    char *z = NULL;
    int ok = 1;
    if (wk_is(name, src, len)) {
        /* A WebAssembly module: checked, instantiated and its oc_init run here,
         * under the same limits, before it replaces the old. */
        wk_cfg cfg = { rt->limits.heap_max, rt->limits.stack_max, rt->limits.total_heap, &rt->heap,
                             rt->limits.deadline_ms, install, rt->host.ctx, rt->host.call };
        int wrc = 0;
        a->wasm = wk_new(src, len, &cfg, &wrc, err, cap);
        ok = a->wasm != NULL;
    } else if (pyk_is(name)) {
        pyk_cfg cfg = { .heap_max = rt->limits.heap_max, .stack_max = rt->limits.stack_max, .total_heap = rt->limits.total_heap,
                        .total = &rt->heap, .cpu_ms = rt->limits.deadline_ms, .install = install,
                        .ctx = rt->host.ctx, .call = rt->host.call, .prelude = rt->host.prelude_python };
        int prc = 0;
        a->py = pyk_new(name, src, len, &cfg, &prc, err, cap);
        ok = a->py != NULL;
    } else {
        /* Compiled and run here, under its limits, before it replaces the old. */
        z = malloc(len + 1);
        ok = z != NULL && app_make_js(a) == 0;
        if (ok) {
            memcpy(z, src, len);
            z[len] = '\0';
            run_begin(a);
            if (rt->host.prelude) {
                JSValue p = JS_Eval(a->ctx, rt->host.prelude, strlen(rt->host.prelude), "openchime-app.js",
                                    JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT);
                if (JS_IsException(p)) { (void)exception_of(a, err, cap); ok = 0; }
                JS_FreeValue(a->ctx, p);
            }
            JSValue v = ok ? JS_Eval(a->ctx, z, len, name ? name : "app.js", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT) : JS_UNDEFINED;
            if (JS_IsException(v)) { (void)exception_of(a, err, cap); ok = 0; }
            JS_FreeValue(a->ctx, v);
            if (ok && drain_jobs(a) < 0) { (void)exception_of(a, err, cap); ok = 0; }
            if (ok) {
                JSValue g = JS_GetGlobalObject(a->ctx);
                JSValue d = JS_GetPropertyStr(a->ctx, g, "dispatch");
                if (!JS_IsFunction(a->ctx, d)) { if (err && cap) snprintf(err, cap, "the app defines no dispatch()"); ok = 0; }
                JS_FreeValue(a->ctx, d);
                JS_FreeValue(a->ctx, g);
            }
        } else if (err && cap && !err[0]) snprintf(err, cap, "no memory for the app");
    }
    free(z);
    if (!ok) {
        app_drop_js(a);
        pthread_mutex_destroy(&a->run);
        free(a);
        return -1;
    }
    pthread_mutex_lock(&rt->mu);
    app *old = app_find(rt, install);
    if (old) {   /* its switch and quarantine stay with the install */
        a->off = old->off;
        a->quarantined = old->quarantined;
        memcpy(a->overrun_at, old->overrun_at, sizeof a->overrun_at);
        old->gone = 1;
        app_unref(rt, old);
    }
    a->next = rt->apps;
    rt->apps = a;
    pthread_mutex_unlock(&rt->mu);
    return 0;
}

void ocd_apprt_unload(ocd_apprt *rt, uint64_t install) {
    if (!rt) return;
    pthread_mutex_lock(&rt->mu);
    app *a = app_find(rt, install);
    if (a) { a->gone = 1; app_unref(rt, a); }
    pthread_mutex_unlock(&rt->mu);
}

int ocd_apprt_loaded(ocd_apprt *rt, uint64_t install) {
    if (!rt) return 0;
    pthread_mutex_lock(&rt->mu);
    int on = app_find(rt, install) != NULL;
    pthread_mutex_unlock(&rt->mu);
    return on;
}

/* ---- switches and quarantine -------------------------------------------------------- */

void ocd_apprt_enable(ocd_apprt *rt, int on) {
    if (!rt) return;
    pthread_mutex_lock(&rt->mu);
    rt->off = !on;
    pthread_mutex_unlock(&rt->mu);
}

void ocd_apprt_app_enable(ocd_apprt *rt, uint64_t install, int on) {
    if (!rt) return;
    pthread_mutex_lock(&rt->mu);
    app *a = app_find(rt, install);
    if (a) {
        a->off = !on;
        if (on) { a->quarantined = 0; memset(a->overrun_at, 0, sizeof a->overrun_at); }
    }
    pthread_mutex_unlock(&rt->mu);
}

void ocd_apprt_quarantine(ocd_apprt *rt, uint64_t install) {
    if (!rt) return;
    pthread_mutex_lock(&rt->mu);
    app *a = app_find(rt, install);
    if (a) a->quarantined = 1;
    pthread_mutex_unlock(&rt->mu);
}

int ocd_apprt_quarantined(ocd_apprt *rt, uint64_t install) {
    if (!rt) return 0;
    pthread_mutex_lock(&rt->mu);
    app *a = app_find(rt, install);
    int q = a && a->quarantined;
    pthread_mutex_unlock(&rt->mu);
    return q;
}

/* An overrun counted: 1 when it is the one that quarantines. Under rt->mu. */
static int overrun(app *a) {
    uint64_t now = ocs_clock_mono_ms() + 1;   /* never 0 */
    int oldest = 0, n = 0;
    for (int i = 0; i < OVERRUNS_KEPT; i++) {
        if (a->overrun_at[i] && a->overrun_at[i] + a->rt->limits.overrun_window_ms > now) n++;
        else a->overrun_at[i] = 0;
        if (a->overrun_at[i] < a->overrun_at[oldest]) oldest = i;
    }
    a->overrun_at[oldest] = now;
    n++;
    if (n >= (int)a->rt->limits.overruns_max && !a->quarantined) { a->quarantined = 1; return 1; }
    return 0;
}

/* ---- a run -------------------------------------------------------------------------- */

/* A module's run and a Python app's end the same ways. */
_Static_assert((int)WK_OK == (int)PYK_OK && (int)WK_ERROR == (int)PYK_ERROR && (int)WK_DEADLINE == (int)PYK_DEADLINE &&
               (int)WK_HEAP == (int)PYK_HEAP && (int)WK_STACK == (int)PYK_STACK, "one set of outcomes");

/* dispatch(input) on `a`, on this thread: OCD_APPRT_*, the answer in `*answer`. */
static int run_one(app *a, const char *input, char **answer) {
    *answer = NULL;
    uint64_t used = minute_used(a);
    if (used >= a->rt->limits.budget_ms) return OCD_APPRT_BUDGET;
    if (a->wasm || a->py) {
        /* Its CPU: the run's deadline, or what is left of its minute when less. */
        uint64_t left = a->rt->limits.budget_ms - used;
        int by_budget = left < a->rt->limits.deadline_ms;
        uint64_t spent = 0;
        uint32_t ms = (uint32_t)(by_budget ? left : a->rt->limits.deadline_ms);
        int rc = a->wasm ? wk_run(a->wasm, input, ms, answer, &spent) : pyk_run(a->py, input, ms, answer, &spent);
        minute_add(a, spent);
        switch (rc) {
        case WK_OK:       return OCD_APPRT_OK;
        case WK_DEADLINE: return by_budget ? OCD_APPRT_BUDGET : OCD_APPRT_DEADLINE;
        case WK_HEAP:     return OCD_APPRT_HEAP;
        case WK_STACK:    return OCD_APPRT_STACK;
        default:                return OCD_APPRT_ERROR;
        }
    }
    run_begin(a);
    JSContext *c = a->ctx;
    JSValue g = JS_GetGlobalObject(c);
    JSValue fn = JS_GetPropertyStr(c, g, "dispatch");
    JSValue arg = JS_NewString(c, input ? input : "");
    JSValue v = JS_IsFunction(c, fn) ? JS_Call(c, fn, g, 1, (JSValueConst *)&arg) : JS_ThrowTypeError(c, "no dispatch()");
    JS_FreeValue(c, arg);
    JS_FreeValue(c, fn);
    JS_FreeValue(c, g);
    int rc = OCD_APPRT_OK;
    char err[200];
    if (JS_IsException(v)) rc = exception_of(a, err, sizeof err);
    else if (drain_jobs(a) < 0) { JS_FreeValue(c, v); v = JS_UNDEFINED; rc = exception_of(a, err, sizeof err); }
    if (rc == OCD_APPRT_OK && JS_IsPromise(v)) {
        JSPromiseStateEnum st = JS_PromiseState(c, v);
        JSValue r = JS_PromiseResult(c, v);
        JS_FreeValue(c, v);
        v = r;
        if (st == JS_PROMISE_REJECTED) {
            const char *s = JS_ToCString(c, v);
            rc = a->stop ? a->stop : (s && strstr(s, "out of memory")) || a->hit_total ? OCD_APPRT_HEAP
               : (s && strstr(s, "Maximum call stack size exceeded")) ? OCD_APPRT_STACK : OCD_APPRT_ERROR;
            JS_FreeCString(c, s);
        } else if (st != JS_PROMISE_FULFILLED) rc = OCD_APPRT_ERROR;   /* waits on nothing the host gives */
    }
    if (rc == OCD_APPRT_OK) {
        if (!JS_IsString(v)) rc = OCD_APPRT_ERROR;
        else {
            size_t n = 0;
            const char *s = JS_ToCStringLen(c, &n, v);
            if (s && (*answer = malloc(n + 1))) { memcpy(*answer, s, n); (*answer)[n] = '\0'; }
            else rc = OCD_APPRT_HEAP;
            JS_FreeCString(c, s);
        }
    }
    JS_FreeValue(c, v);
    minute_add(a, cpu_ms_since(&a->started));
    if (rc != OCD_APPRT_OK && rc != OCD_APPRT_ERROR) JS_RunGC(a->jrt);
    return rc;
}

/* A job, taken by a worker: its app run if it may, and the end told. */
static void job_free(job *jb) {
    if (jb->busy) ocd_activity_end(OCD_BUSY_APP_JOBS);
    free(jb->input);
    free(jb->name);
    free(jb);
}

static void work(ocd_apprt *rt, job *jb) {
    if (jb->kind == JOB_TASK) { jb->fn(jb->arg); job_free(jb); return; }
    if (jb->kind == JOB_LOAD) {
        char err[300];
        int rc = ocd_apprt_load(rt, jb->install, jb->name, jb->input, jb->input_len, err, sizeof err) == 0 ? OCD_APPRT_OK : OCD_APPRT_ERROR;
        if (rt->host.done) rt->host.done(rt->host.ctx, jb->install, jb->ticket, rc, rc == OCD_APPRT_OK ? NULL : err);
        job_free(jb);
        return;
    }
    pthread_mutex_lock(&rt->mu);
    app *a = app_find(rt, jb->install);
    int rc = !a ? OCD_APPRT_UNKNOWN : rt->off || a->off ? OCD_APPRT_OFF : a->quarantined ? OCD_APPRT_QUARANTINED : OCD_APPRT_OK;
    if (rc == OCD_APPRT_OK) a->refs++;
    pthread_mutex_unlock(&rt->mu);
    char *answer = NULL;
    if (rc == OCD_APPRT_OK) {
        pthread_mutex_lock(&a->run);
        rc = run_one(a, jb->input, &answer);
        pthread_mutex_unlock(&a->run);
        int quarantine = 0;
        pthread_mutex_lock(&rt->mu);
        if (rc == OCD_APPRT_DEADLINE || rc == OCD_APPRT_BUDGET || rc == OCD_APPRT_HEAP || rc == OCD_APPRT_STACK)
            quarantine = overrun(a);
        app_unref(rt, a);
        pthread_mutex_unlock(&rt->mu);
        if (quarantine && rt->host.quarantined) rt->host.quarantined(rt->host.ctx, jb->install, rc);
    }
    if (jb->waited) {
        pthread_mutex_lock(&rt->mu);
        jb->rc = rc;
        jb->answer = answer;
        jb->finished = 1;
        pthread_cond_broadcast(&rt->ended);
        pthread_mutex_unlock(&rt->mu);
        return;
    }
    if (rt->host.done) rt->host.done(rt->host.ctx, jb->install, jb->ticket, rc, answer);
    free(answer);
    job_free(jb);
}

static void *worker(void *arg) {
    ocd_apprt *rt = arg;
    pthread_mutex_lock(&rt->mu);
    for (;;) {
        while (!rt->head && !rt->stopping) pthread_cond_wait(&rt->more, &rt->mu);
        if (!rt->head) break;
        job *jb = rt->head;
        rt->head = jb->next;
        if (!rt->head) rt->tail = NULL;
        rt->running++;
        pthread_mutex_unlock(&rt->mu);
        work(rt, jb);
        pthread_mutex_lock(&rt->mu);
        if (!--rt->running) pthread_cond_broadcast(&rt->ended);
    }
    pthread_mutex_unlock(&rt->mu);
    wk_thread_end();
    return NULL;
}

static int enqueue(ocd_apprt *rt, job *jb, uint64_t *ticket) {
    pthread_mutex_lock(&rt->mu);
    app *a = jb->kind == JOB_RUN ? app_find(rt, jb->install) : NULL;
    int rc = jb->kind != JOB_RUN ? OCD_APPRT_OK
           : !a ? OCD_APPRT_UNKNOWN : rt->off || a->off ? OCD_APPRT_OFF : a->quarantined ? OCD_APPRT_QUARANTINED : OCD_APPRT_OK;
    if (rc == OCD_APPRT_OK) {
        jb->ticket = ++rt->next_ticket;
        if (ticket) *ticket = jb->ticket;   /* read here: once queued, the job is a worker's */
        if (rt->tail) rt->tail->next = jb; else rt->head = jb;
        rt->tail = jb;
        jb->busy = 1;
        ocd_activity_begin(OCD_BUSY_APP_JOBS);
        pthread_cond_signal(&rt->more);
    }
    pthread_mutex_unlock(&rt->mu);
    return rc;
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
void ocd_apprt_quiet_harness(ocd_apprt *rt) {
    if (!rt) return;
    pthread_mutex_lock(&rt->mu);
    while (rt->head || rt->running) pthread_cond_wait(&rt->ended, &rt->mu);
    pthread_mutex_unlock(&rt->mu);
}
#endif

int ocd_apprt_submit(ocd_apprt *rt, uint64_t install, const char *input, uint64_t *ticket) {
    if (!rt) return OCD_APPRT_OFF;
    job *jb = calloc(1, sizeof *jb);
    if (!jb || !(jb->input = strdup(input ? input : ""))) { free(jb); return OCD_APPRT_HEAP; }
    jb->install = install;
    int rc = enqueue(rt, jb, ticket);
    if (rc != OCD_APPRT_OK) { job_free(jb); return rc; }
    return OCD_APPRT_OK;
}

int ocd_apprt_submit_load(ocd_apprt *rt, uint64_t install, const char *name, const char *src, size_t len, uint64_t *ticket) {
    if (!rt || !src) return OCD_APPRT_HEAP;
    job *jb = calloc(1, sizeof *jb);
    if (!jb || !(jb->input = malloc(len + 1)) || !(jb->name = strdup(name ? name : "app.js"))) {
        if (jb) job_free(jb);
        return OCD_APPRT_HEAP;
    }
    memcpy(jb->input, src, len);
    jb->input[len] = '\0';
    jb->input_len = len;
    jb->kind = JOB_LOAD;
    jb->install = install;
    (void)enqueue(rt, jb, ticket);
    return OCD_APPRT_OK;
}

int ocd_apprt_task(ocd_apprt *rt, void (*fn)(void *arg), void *arg) {
    if (!rt || !fn) return -1;
    job *jb = calloc(1, sizeof *jb);
    if (!jb) return -1;
    jb->kind = JOB_TASK;
    jb->fn = fn;
    jb->arg = arg;
    (void)enqueue(rt, jb, NULL);
    return 0;
}

int ocd_apprt_run(ocd_apprt *rt, uint64_t install, const char *input, char **answer) {
    if (answer) *answer = NULL;
    if (!rt) return OCD_APPRT_OFF;
    job *jb = calloc(1, sizeof *jb);
    if (!jb || !(jb->input = strdup(input ? input : ""))) { free(jb); return OCD_APPRT_HEAP; }
    jb->install = install;
    jb->waited = 1;
    int rc = enqueue(rt, jb, NULL);
    if (rc == OCD_APPRT_OK) {
        pthread_mutex_lock(&rt->mu);
        while (!jb->finished) pthread_cond_wait(&rt->ended, &rt->mu);
        pthread_mutex_unlock(&rt->mu);
        rc = jb->rc;
        if (answer) *answer = jb->answer; else free(jb->answer);
    }
    job_free(jb);
    return rc;
}

/* ---- the whole ---------------------------------------------------------------------- */

void ocd_apprt_limits_default(ocd_apprt_limits *l, int lean) {
    memset(l, 0, sizeof *l);
    l->heap_max = OCD_APPRT_HEAP_MAX;
    l->stack_max = OCD_APPRT_STACK_MAX;
    l->total_heap = lean ? OCD_APPRT_TOTAL_LEAN : OCD_APPRT_TOTAL_FULL;
    l->deadline_ms = OCD_APPRT_DEADLINE_MS;
    l->budget_ms = OCD_APPRT_BUDGET_MS;
    l->overruns_max = OCD_APPRT_OVERRUNS;
    l->overrun_window_ms = OCD_APPRT_WINDOW_MS;
    l->workers = OCD_APPRT_WORKERS;
}

ocd_apprt *ocd_apprt_new(const ocd_apprt_limits *l, const ocd_apprt_host *host) {
    ocd_apprt *rt = calloc(1, sizeof *rt);
    if (!rt) return NULL;
    if (l) rt->limits = *l; else ocd_apprt_limits_default(&rt->limits, 1);
    if (host) rt->host = *host;
    if (rt->limits.workers < 1) rt->limits.workers = 1;
    atomic_init(&rt->heap, 0);
    pthread_mutex_init(&rt->mu, NULL);
    pthread_cond_init(&rt->more, NULL);
    pthread_cond_init(&rt->ended, NULL);
    rt->threads = calloc((size_t)rt->limits.workers, sizeof *rt->threads);
    for (int i = 0; rt->threads && i < rt->limits.workers; i++) {
        pthread_attr_t at;
        pthread_attr_init(&at);
        /* Room for an app's own stack, its limit, and the daemon's calls. */
        pthread_attr_setstacksize(&at, rt->limits.stack_max + (2u << 20));
        if (pthread_create(&rt->threads[i], &at, worker, rt) == 0) rt->n_threads++;
        pthread_attr_destroy(&at);
    }
    if (!rt->n_threads) { ocd_apprt_free(rt); return NULL; }
    return rt;
}

void ocd_apprt_free(ocd_apprt *rt) {
    if (!rt) return;
    pthread_mutex_lock(&rt->mu);
    rt->stopping = 1;
    pthread_cond_broadcast(&rt->more);
    pthread_mutex_unlock(&rt->mu);
    for (int i = 0; i < rt->n_threads; i++) pthread_join(rt->threads[i], NULL);
    free(rt->threads);
    while (rt->head) { job *j = rt->head; rt->head = j->next; job_free(j); }
    while (rt->apps) { app *a = rt->apps; rt->apps = a->next; app_drop_js(a); pthread_mutex_destroy(&a->run); free(a); }
    pthread_cond_destroy(&rt->ended);
    pthread_cond_destroy(&rt->more);
    pthread_mutex_destroy(&rt->mu);
    free(rt);
}

size_t ocd_apprt_heap_used(ocd_apprt *rt) { return rt ? atomic_load(&rt->heap) : 0; }

const char *ocd_apprt_why(int rc) {
    switch (rc) {
    case OCD_APPRT_OK:          return "ok";
    case OCD_APPRT_ERROR:       return "error";
    case OCD_APPRT_DEADLINE:    return "deadline";
    case OCD_APPRT_BUDGET:      return "budget";
    case OCD_APPRT_HEAP:        return "heap";
    case OCD_APPRT_STACK:       return "stack";
    case OCD_APPRT_OFF:         return "off";
    case OCD_APPRT_QUARANTINED: return "quarantined";
    default:                    return "unknown";
    }
}
