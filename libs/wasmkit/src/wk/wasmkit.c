/* wasmkit: see wasmkit.h.
 *
 * WAMR is one runtime for the whole process, set up once. Its memory comes from
 * the allocator here, which charges each allocation to the app being loaded or
 * run on this thread (g_cur), so a module's linear memory and the runtime's own
 * structures for it count against that app and against every app's budget.
 *
 * A run's CPU is bounded by a POSIX timer on this thread's own CPU clock. When it
 * fires it asks WAMR to stop the module, which the interpreter sees at its next
 * branch or call (the thread manager is what makes it look). Nothing polls. */
#include "wk/wasmkit.h"

#include "wasm_export.h"

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- accounting ------------------------------------------------------------------- */

/* What one app holds. It outlives the app while any of its allocations do. */
typedef struct {
    atomic_size_t  bytes;
    atomic_int     refs;          /* the app's own, and one per allocation */
    atomic_int     hit;           /* an allocation was refused for it */
    size_t         cap, total_cap;
    atomic_size_t *total;
} wacct;

typedef struct { size_t size; wacct *owner; } hdr;

static __thread wacct *g_cur;      /* the app this thread is loading or running */

static void acct_unref(wacct *c) {
    if (c && atomic_fetch_sub(&c->refs, 1) == 1) free(c);
}

/* Room for `size` more bytes for `c`: 1, or 0 with the refusal noted. */
static int acct_take(wacct *c, size_t size) {
    if (!c) return 1;
    size_t mine = atomic_fetch_add(&c->bytes, size);
    size_t all = c->total ? atomic_fetch_add(c->total, size) : 0;
    if (mine + size > c->cap || (c->total && all + size > c->total_cap)) {
        atomic_fetch_sub(&c->bytes, size);
        if (c->total) atomic_fetch_sub(c->total, size);
        atomic_store(&c->hit, 1);
        return 0;
    }
    return 1;
}

static void acct_give(wacct *c, size_t size) {
    if (!c) return;
    atomic_fetch_sub(&c->bytes, size);
    if (c->total) atomic_fetch_sub(c->total, size);
}

static void *w_malloc(mem_alloc_usage_t usage, unsigned int size) {
    (void)usage;
    wacct *c = g_cur;
    if (!acct_take(c, size)) return NULL;
    hdr *h = malloc(sizeof *h + size);
    if (!h) { acct_give(c, size); return NULL; }
    h->size = size;
    h->owner = c;
    if (c) atomic_fetch_add(&c->refs, 1);
    return h + 1;
}

static void w_free(mem_alloc_usage_t usage, void *ptr) {
    (void)usage;
    if (!ptr) return;
    hdr *h = (hdr *)ptr - 1;
    wacct *c = h->owner;
    acct_give(c, h->size);
    free(h);
    acct_unref(c);
}

static void *w_realloc(mem_alloc_usage_t usage, bool full_size_mmaped, void *ptr, unsigned int size) {
    (void)full_size_mmaped;
    if (!ptr) return w_malloc(usage, size);
    hdr *h = (hdr *)ptr - 1;
    wacct *c = h->owner;
    size_t old = h->size;
    if (size > old && !acct_take(c, size - old)) return NULL;
    hdr *n = realloc(h, sizeof *n + size);
    if (!n) { if (size > old) acct_give(c, size - old); return NULL; }
    if (size < old) acct_give(c, old - size);
    n->size = size;
    return n + 1;
}

/* ---- an app -------------------------------------------------------------------------- */

struct wk_app {
    wacct               *acct;
    uint8_t            *code;      /* WAMR keeps pointers into the module's bytes */
    wasm_module_t       module;
    wasm_module_inst_t  inst;
    wasm_function_inst_t f_alloc, f_dispatch, f_init;
    uint32_t            stack_max;
    uint64_t            install;
    void               *ctx;
    char             *(*call)(void *, uint64_t, const char *, const char *, char *, size_t);
    /* the last host call's answer (or its refusal), for openchime.result */
    char               *last;
    size_t              last_len;
    /* the run in progress: its timer, and whether it fired */
    timer_t             timer;
    int                 timed, run_id;
    struct itimerspec   left;
    uint64_t            host_ms;   /* CPU this thread spent in host calls this run: not the app's */
};

/* The CPU a run has used, set by a test instead of read from the thread's clock
 * (wk_cpu_harness): -1 reads the clock. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#ifdef OC_HARNESS
static atomic_int g_cost = 0;
#else
static atomic_int g_cost = -1;
#endif
void wk_cpu_harness(int ms) { atomic_store(&g_cost, ms); }
static int cpu_held(void) { return atomic_load(&g_cost); }
#else
static int cpu_held(void) { return -1; }
#endif

static uint64_t cpu_now_ms(void) {
    if (cpu_held() >= 0) return 0;
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* ---- the CPU timer -------------------------------------------------------------------- */

/* The runs a timer may stop, by id: a timer that fires after its run has ended
 * finds nothing and does nothing. */
enum { RUNS_MAX = 64 };
static pthread_mutex_t g_runs_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { int id; wasm_module_inst_t inst; int fired; } g_runs[RUNS_MAX];
static int g_next_run;
static __thread int g_run_now;     /* this thread's run in progress, 0 for none */

int wk_run_now(void) { return g_run_now; }

void wk_expire(int run) {
    pthread_mutex_lock(&g_runs_mu);
    for (int i = 0; i < RUNS_MAX; i++)
        if (g_runs[i].id == run && g_runs[i].inst) {
            g_runs[i].fired = 1;
            wasm_runtime_terminate(g_runs[i].inst);
        }
    pthread_mutex_unlock(&g_runs_mu);
}

static void expired(union sigval v) { wk_expire(v.sival_int); }

/* A run registered and its timer armed for `ms` of this thread's CPU. 0, or -1
 * when no timer could be had (the run is then refused). */
static int timer_begin(wk_app *w, uint32_t ms) {
    pthread_mutex_lock(&g_runs_mu);
    int slot = -1;
    for (int i = 0; i < RUNS_MAX && slot < 0; i++) if (!g_runs[i].inst) slot = i;
    if (slot >= 0) {
        if (++g_next_run <= 0) g_next_run = 1;
        g_runs[slot].id = g_next_run;
        g_runs[slot].inst = w->inst;
        g_runs[slot].fired = 0;
        w->run_id = g_next_run;
    }
    pthread_mutex_unlock(&g_runs_mu);
    if (slot < 0) return -1;
    clockid_t cid;
    struct sigevent se;
    memset(&se, 0, sizeof se);
    se.sigev_notify = SIGEV_THREAD;
    se.sigev_notify_function = expired;
    se.sigev_value.sival_int = w->run_id;
    if (pthread_getcpuclockid(pthread_self(), &cid) != 0 || timer_create(cid, &se, &w->timer) != 0) {
        pthread_mutex_lock(&g_runs_mu);
        g_runs[slot].inst = NULL;
        pthread_mutex_unlock(&g_runs_mu);
        return -1;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    its.it_value.tv_sec = ms / 1000;
    its.it_value.tv_nsec = (long)(ms % 1000) * 1000000L;
    if (!ms) its.it_value.tv_nsec = 1;
    if (cpu_held() >= 0) {                      /* a test's: past it from the start, or never */
        its.it_value.tv_sec = 0;
        its.it_value.tv_nsec = (uint32_t)cpu_held() >= ms;
    }
    timer_settime(w->timer, 0, &its, NULL);
    w->timed = 1;
    g_run_now = w->run_id;
    return 0;
}

/* The run unregistered and its timer gone: 1 when it fired. */
static int timer_end(wk_app *w) {
    if (!w->timed) return 0;
    int fired = 0;
    pthread_mutex_lock(&g_runs_mu);
    for (int i = 0; i < RUNS_MAX; i++)
        if (g_runs[i].id == w->run_id && g_runs[i].inst) { fired = g_runs[i].fired; g_runs[i].inst = NULL; }
    pthread_mutex_unlock(&g_runs_mu);
    timer_delete(w->timer);
    w->timed = 0;
    g_run_now = 0;
    return fired;
}


/* ---- the two imports ------------------------------------------------------------------- */

static char *dup_n(const char *s, size_t n) {
    char *z = malloc(n + 1);
    if (z) { memcpy(z, s, n); z[n] = '\0'; }
    return z;
}

/* The two imports are WAMR's raw natives: called from plain C with the call's
 * arguments as WebAssembly has them, an array of 64-bit slots, the result
 * written back into the first. Every address and length is the module's, and
 * is checked here against its memory before anything goes through it. */

/* The module's bytes [at, at+n) as the daemon's, or NULL when outside its memory. */
static char *app_bytes(wasm_module_inst_t inst, uint32_t at, uint32_t n) {
    if (!wasm_runtime_validate_app_addr(inst, at, n ? n : 1)) return NULL;
    return wasm_runtime_addr_app_to_native(inst, at);
}

/* openchime.call(method, method_len, args, args_len) -> i32: the answer's
 * length, or minus the refusal's. An address outside its memory traps. */
static void imp_call(wasm_exec_env_t env, uint64_t *slot) {
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    wk_app *w = wasm_runtime_get_custom_data(inst);
    uint32_t mp = (uint32_t)slot[0], ml = (uint32_t)slot[1], ap = (uint32_t)slot[2], al = (uint32_t)slot[3];
    const char *m = app_bytes(inst, mp, ml), *a = m ? app_bytes(inst, ap, al) : NULL;
    if (!m || !a) return;                       /* validate_app_addr has set the trap */
    free(w->last);
    w->last = NULL;
    w->last_len = 0;
    char *method = dup_n(m, ml), *args = dup_n(a, al), err[200] = "not allowed";
    char *ans = NULL;
    if (method && args && strlen(method) == ml && strlen(args) == al) {
        /* The daemon's own work is not the app's: its timer waits meanwhile. */
        if (w->timed) {
            struct itimerspec off;
            memset(&off, 0, sizeof off);
            timer_settime(w->timer, 0, &off, &w->left);
        }
        wacct *cur = g_cur;
        g_cur = NULL;                          /* nor is the daemon's memory */
        uint64_t h0 = cpu_now_ms();
        ans = w->call ? w->call(w->ctx, w->install, method, args, err, sizeof err) : NULL;
        w->host_ms += cpu_now_ms() - h0;
        g_cur = cur;
        if (w->timed) {
            if (cpu_held() < 0 && !w->left.it_value.tv_sec && !w->left.it_value.tv_nsec) w->left.it_value.tv_nsec = 1;
            timer_settime(w->timer, 0, &w->left, NULL);
        }
    } else snprintf(err, sizeof err, "the method and its arguments must be text");
    free(method);
    free(args);
    int32_t r;
    if (ans) {
        w->last = ans;
        w->last_len = strlen(ans);
        r = w->last_len > INT32_MAX ? INT32_MAX : (int32_t)w->last_len;
    } else {
        w->last = strdup(err);
        w->last_len = w->last ? strlen(w->last) : 0;
        r = -(int32_t)w->last_len;
    }
    slot[0] = (uint32_t)r;
}

/* openchime.result(dst, cap) -> i32: the last call's answer or refusal, as much as fits. */
static void imp_result(wasm_exec_env_t env, uint64_t *slot) {
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    wk_app *w = wasm_runtime_get_custom_data(inst);
    uint32_t dp = (uint32_t)slot[0], cap = (uint32_t)slot[1];
    char *dst = app_bytes(inst, dp, cap);
    if (!dst) return;                           /* validate_app_addr has set the trap */
    size_t n = w->last_len < cap ? w->last_len : cap;
    if (n && w->last) memcpy(dst, w->last, n);
    slot[0] = (uint32_t)n;
}

static NativeSymbol g_natives[] = {
    { "call", (void *)imp_call, "(iiii)i", NULL },
    { "result", (void *)imp_result, "(ii)i", NULL },
};

/* ---- the runtime, once ------------------------------------------------------------------- */

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_ready;

static void runtime_init(void) {
    RuntimeInitArgs args;
    memset(&args, 0, sizeof args);
    args.mem_alloc_type = Alloc_With_Allocator;
    args.mem_alloc_option.allocator.malloc_func = (void *)w_malloc;
    args.mem_alloc_option.allocator.realloc_func = (void *)w_realloc;
    args.mem_alloc_option.allocator.free_func = (void *)w_free;
    if (!wasm_runtime_full_init(&args)) return;
    if (!wasm_runtime_register_natives_raw("openchime", g_natives, sizeof g_natives / sizeof g_natives[0])) return;
    wasm_runtime_set_log_level(WASM_LOG_LEVEL_FATAL);
    g_ready = 1;
}

static int thread_ready(void) {
    pthread_once(&g_once, runtime_init);
    if (!g_ready) return 0;
    return wasm_runtime_thread_env_inited() || wasm_runtime_init_thread_env();
}

void wk_thread_end(void) {
    if (g_ready && wasm_runtime_thread_env_inited()) wasm_runtime_destroy_thread_env();
}

/* ---- loading ------------------------------------------------------------------------------- */

int wk_is(const char *name, const char *src, size_t len) {
    size_t n = name ? strlen(name) : 0;
    return n > 5 && !strcmp(name + n - 5, ".wasm") && len >= 8 && !memcmp(src, "\0asm\1\0\0\0", 8);
}

/* Whether function `f` takes `np` parameters of `pk` and gives `nr` results of `rk`. */
static int sig_is(wasm_module_inst_t inst, wasm_function_inst_t f, uint32_t np, wasm_valkind_t pk, uint32_t nr, wasm_valkind_t rk) {
    if (!f || wasm_func_get_param_count(f, inst) != np || wasm_func_get_result_count(f, inst) != nr) return 0;
    wasm_valkind_t k[4];
    if (np) { wasm_func_get_param_types(f, inst, k); for (uint32_t i = 0; i < np; i++) if (k[i] != pk) return 0; }
    if (nr) { wasm_func_get_result_types(f, inst, k); for (uint32_t i = 0; i < nr; i++) if (k[i] != rk) return 0; }
    return 1;
}

/* What the module imports and exports, against the interface: NULL when it fits. */
static const char *shape_error(wasm_module_t mod, char *why, size_t cap) {
    int32_t ni = wasm_runtime_get_import_count(mod);
    for (int32_t i = 0; i < ni; i++) {
        wasm_import_t im;
        wasm_runtime_get_import_type(mod, i, &im);
        int ok = im.kind == WASM_IMPORT_EXPORT_KIND_FUNC && im.module_name && !strcmp(im.module_name, "openchime") &&
                 im.name && (!strcmp(im.name, "call") || !strcmp(im.name, "result"));
        if (!ok) {
            snprintf(why, cap, "the module imports %s.%s, and an app may import only openchime.call and openchime.result",
                     im.module_name ? im.module_name : "?", im.name ? im.name : "?");
            return why;
        }
    }
    int32_t ne = wasm_runtime_get_export_count(mod);
    int memory = 0;
    for (int32_t i = 0; i < ne; i++) {
        wasm_export_t ex;
        wasm_runtime_get_export_type(mod, i, &ex);
        if (!ex.name) continue;
        if (!strcmp(ex.name, "malloc") || !strcmp(ex.name, "free")) {
            snprintf(why, cap, "the module exports %s, which an app may not: name its allocator oc_alloc", ex.name);
            return why;
        }
        if (!strcmp(ex.name, "memory") && ex.kind == WASM_IMPORT_EXPORT_KIND_MEMORY) memory = 1;
    }
    if (!memory) { snprintf(why, cap, "the module exports no memory"); return why; }
    return NULL;
}

/* The exception pending in `w`'s instance as a WK_*, its words in `err`. */
static int failure_of(wk_app *w, int fired, char *err, size_t cap) {
    const char *ex = wasm_runtime_get_exception(w->inst);
    if (err && cap) snprintf(err, cap, "%s", ex ? ex : "the app failed");
    if (fired) return WK_DEADLINE;
    if (atomic_load(&w->acct->hit)) return WK_HEAP;
    if (ex && strstr(ex, "stack overflow")) return WK_STACK;
    if (ex && (strstr(ex, "out of memory") || strstr(ex, "allocate memory failed"))) return WK_HEAP;
    return WK_ERROR;
}

/* Under AddressSanitizer a function's locals may live on its fake stack, away
 * from the thread's, so WAMR's check of the native stack -- a local's address
 * against the stack's bottom -- would see every run overflow. There the
 * sanitizer itself catches a real overflow, and WAMR is given a bottom no
 * address is below. Every other build keeps WAMR's check. */
#if defined(__SANITIZE_ADDRESS__)
#define WK_UNDER_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define WK_UNDER_ASAN 1
#endif
#endif

/* `fn(argv)` on a fresh exec env for this thread, under the timer: WK_*. */
static int call_timed(wk_app *w, wasm_function_inst_t fn, uint32_t argc, uint32_t *argv, uint32_t cpu_ms,
                      char *err, size_t cap) {
    wasm_exec_env_t env = wasm_runtime_create_exec_env(w->inst, w->stack_max);
    if (!env) { if (err && cap) snprintf(err, cap, "no memory to run the app"); return WK_HEAP; }
#ifdef WK_UNDER_ASAN
    wasm_runtime_set_native_stack_boundary(env, (uint8_t *)1);
#endif
    if (timer_begin(w, cpu_ms) != 0) {
        wasm_runtime_destroy_exec_env(env);
        if (err && cap) snprintf(err, cap, "no CPU timer for the run");
        return WK_ERROR;
    }
    bool ok = wasm_runtime_call_wasm(env, fn, argc, argv);
    int fired = timer_end(w);
    int rc = ok && !fired ? WK_OK : failure_of(w, fired, err, cap);
    wasm_runtime_clear_exception(w->inst);
    wasm_runtime_destroy_exec_env(env);
    return rc;
}

static wk_app *make(const void *src, size_t len, const wk_cfg *cfg, int run_init, int *rc, char *err, size_t cap) {
    *rc = WK_ERROR;
    if (err && cap) err[0] = '\0';
    if (!thread_ready()) { if (err && cap) snprintf(err, cap, "the WebAssembly runtime could not start"); return NULL; }
    if (len > UINT32_MAX) { if (err && cap) snprintf(err, cap, "the module is too large"); return NULL; }
    wk_app *w = calloc(1, sizeof *w);
    wacct *c = calloc(1, sizeof *c);
    if (!w || !c) { free(w); free(c); if (err && cap) snprintf(err, cap, "no memory for the app"); *rc = WK_HEAP; return NULL; }
    atomic_init(&c->refs, 1);
    c->cap = cfg->heap_max;
    c->total_cap = cfg->total_heap;
    c->total = cfg->total;
    w->acct = c;
    w->stack_max = (uint32_t)cfg->stack_max;
    w->install = cfg->install;
    w->ctx = cfg->ctx;
    w->call = cfg->call;
    wacct *was = g_cur;
    g_cur = c;
    char why[300] = "";
    int ok = (w->code = wasm_runtime_malloc((uint32_t)len)) != NULL;
    if (ok) {
        memcpy(w->code, src, len);
        w->module = wasm_runtime_load(w->code, (uint32_t)len, why, sizeof why);
        ok = w->module != NULL;
        if (!ok && !why[0]) snprintf(why, sizeof why, "the module could not be read");
    } else snprintf(why, sizeof why, "the module is larger than an app may hold");
    if (ok && shape_error(w->module, why, sizeof why)) ok = 0;
    if (ok) {
        w->inst = wasm_runtime_instantiate(w->module, 0, 0, why, sizeof why);
        if (!w->inst) {
            ok = 0;
            if (atomic_load(&c->hit)) { snprintf(why, sizeof why, "the module asks for more memory than an app may have"); *rc = WK_HEAP; }
        }
    }
    if (ok) {
        wasm_runtime_set_custom_data(w->inst, w);
        w->f_alloc = wasm_runtime_lookup_function(w->inst, "oc_alloc");
        w->f_dispatch = wasm_runtime_lookup_function(w->inst, "oc_dispatch");
        w->f_init = wasm_runtime_lookup_function(w->inst, "oc_init");
        if (!sig_is(w->inst, w->f_alloc, 1, WASM_I32, 1, WASM_I32))
            { ok = 0; snprintf(why, sizeof why, "the module exports no oc_alloc(i32) -> i32"); }
        else if (!sig_is(w->inst, w->f_dispatch, 2, WASM_I32, 1, WASM_I64))
            { ok = 0; snprintf(why, sizeof why, "the module exports no oc_dispatch(i32, i32) -> i64"); }
        else if (w->f_init && !sig_is(w->inst, w->f_init, 0, WASM_I32, 0, WASM_I32))
            { ok = 0; snprintf(why, sizeof why, "the module's oc_init must take and give nothing"); }
    }
    if (ok && w->f_init && run_init) {
        int r = call_timed(w, w->f_init, 0, NULL, cfg->cpu_ms, why, sizeof why);
        if (r != WK_OK) { ok = 0; *rc = r; }
    }
    g_cur = was;
    if (!ok) {
        if (err && cap) snprintf(err, cap, "%s", why[0] ? why : "the module could not be loaded");
        wk_free(w);
        return NULL;
    }
    *rc = WK_OK;
    return w;
}

wk_app *wk_new(const void *src, size_t len, const wk_cfg *cfg, int *rc, char *err, size_t cap) {
    return make(src, len, cfg, 1, rc, err, cap);
}

/* Whether export `name` is a function of `np` parameters of `pk` and `nr`
 * results of `rk`, from the module's types alone. */
static int export_is(wasm_module_t mod, const char *name, uint32_t np, wasm_valkind_t pk, uint32_t nr, wasm_valkind_t rk) {
    int32_t ne = wasm_runtime_get_export_count(mod);
    for (int32_t i = 0; i < ne; i++) {
        wasm_export_t ex;
        wasm_runtime_get_export_type(mod, i, &ex);
        if (!ex.name || strcmp(ex.name, name) != 0) continue;
        if (ex.kind != WASM_IMPORT_EXPORT_KIND_FUNC) return 0;
        wasm_func_type_t ft = ex.u.func_type;
        if (wasm_func_type_get_param_count(ft) != np || wasm_func_type_get_result_count(ft) != nr) return 0;
        for (uint32_t k = 0; k < np; k++) if (wasm_func_type_get_param_valkind(ft, k) != pk) return 0;
        for (uint32_t k = 0; k < nr; k++) if (wasm_func_type_get_result_valkind(ft, k) != rk) return 0;
        return 1;
    }
    return -1;
}

int wk_check(const void *src, size_t len, char *err, size_t cap) {
    if (len < 8 || len > UINT32_MAX || memcmp(src, "\0asm\1\0\0\0", 8) != 0) {
        if (err && cap) snprintf(err, cap, "it is not a WebAssembly module");
        return -1;
    }
    if (!thread_ready()) { if (err && cap) snprintf(err, cap, "the WebAssembly runtime could not start"); return -1; }
    /* Loaded uncounted: nothing of it is kept, and no app's share is at stake. */
    wacct *was = g_cur;
    g_cur = NULL;
    char why[300] = "";
    uint8_t *code = wasm_runtime_malloc((uint32_t)len);
    wasm_module_t mod = NULL;
    int ok = code != NULL;
    if (!ok) snprintf(why, sizeof why, "no memory to check the module");
    else {
        memcpy(code, src, len);
        mod = wasm_runtime_load(code, (uint32_t)len, why, sizeof why);
        ok = mod != NULL;
        if (!ok && !why[0]) snprintf(why, sizeof why, "the module could not be read");
    }
    if (ok && shape_error(mod, why, sizeof why)) ok = 0;
    if (ok && export_is(mod, "oc_alloc", 1, WASM_I32, 1, WASM_I32) != 1)
        { ok = 0; snprintf(why, sizeof why, "the module exports no oc_alloc(i32) -> i32"); }
    if (ok && export_is(mod, "oc_dispatch", 2, WASM_I32, 1, WASM_I64) != 1)
        { ok = 0; snprintf(why, sizeof why, "the module exports no oc_dispatch(i32, i32) -> i64"); }
    if (ok && export_is(mod, "oc_init", 0, WASM_I32, 0, WASM_I32) == 0)
        { ok = 0; snprintf(why, sizeof why, "the module's oc_init must take and give nothing"); }
    if (mod) wasm_runtime_unload(mod);
    if (code) wasm_runtime_free(code);
    g_cur = was;
    if (!ok && err && cap) snprintf(err, cap, "%s", why);
    return ok ? 0 : -1;
}

void wk_free(wk_app *w) {
    if (!w) return;
    wacct *was = g_cur;
    g_cur = w->acct;
    if (w->inst) wasm_runtime_deinstantiate(w->inst);
    if (w->module) wasm_runtime_unload(w->module);
    if (w->code) wasm_runtime_free(w->code);
    g_cur = was;
    free(w->last);
    acct_unref(w->acct);
    free(w);
}

size_t wk_heap(const wk_app *w) { return w ? atomic_load(&w->acct->bytes) : 0; }

/* ---- a run ---------------------------------------------------------------------------------- */

int wk_run(wk_app *w, const char *input, uint32_t cpu_ms, char **answer, uint64_t *used_ms) {
    *answer = NULL;
    *used_ms = 0;
    if (!w || !thread_ready()) return WK_ERROR;
    size_t n = input ? strlen(input) : 0;
    if (n > INT32_MAX) return WK_ERROR;
    wacct *was = g_cur;
    g_cur = w->acct;
    atomic_store(&w->acct->hit, 0);
    w->host_ms = 0;
    uint64_t t0 = cpu_now_ms();
    char err[200];
    /* The input, into memory the module gives: oc_alloc's answer is checked
     * before anything is written through it. */
    uint32_t argv[2] = { (uint32_t)n, 0 };
    int rc = call_timed(w, w->f_alloc, 1, argv, cpu_ms, err, sizeof err);
    uint32_t at = argv[0];
    if (rc == WK_OK && !wasm_runtime_validate_app_addr(w->inst, at, n ? n : 1)) {
        wasm_runtime_clear_exception(w->inst);
        rc = WK_ERROR;
    }
    if (rc == WK_OK) {
        if (n) memcpy(wasm_runtime_addr_app_to_native(w->inst, at), input, n);
        uint64_t spent = cpu_now_ms() - t0 - w->host_ms;
        uint32_t left = spent >= cpu_ms ? 0 : cpu_ms - (uint32_t)spent;
        uint32_t dv[2] = { at, (uint32_t)n };
        rc = left ? call_timed(w, w->f_dispatch, 2, dv, left, err, sizeof err) : WK_DEADLINE;
        if (rc == WK_OK) {
            uint64_t v = (uint64_t)dv[0] | ((uint64_t)dv[1] << 32);
            uint32_t p = (uint32_t)(v >> 32), l = (uint32_t)v;
            if (!wasm_runtime_validate_app_addr(w->inst, p, l ? l : 1)) {
                wasm_runtime_clear_exception(w->inst);
                rc = WK_ERROR;
            } else if (!(*answer = dup_n(l ? wasm_runtime_addr_app_to_native(w->inst, p) : "", l))) rc = WK_HEAP;
        }
    }
    uint64_t all = cpu_now_ms() - t0;
    *used_ms = cpu_held() >= 0 ? (uint64_t)cpu_held() : all > w->host_ms ? all - w->host_ms : 0;
    g_cur = was;
    return rc;
}
