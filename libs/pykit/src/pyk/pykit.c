/* pykit: see pykit.h.
 *
 * Each app has its own copy of MicroPython's whole state and its own heap, and
 * a thread is told which it is running (pykit.priv.h). An app's CPU is watched
 * by a POSIX timer on the thread's own CPU clock, whose signal goes to that
 * thread. At the deadline it sets a flag, which the interpreter looks at on
 * each branch. MicroPython's built-in operations -- a search, a sort, a
 * regular expression, arithmetic on long integers -- are single C calls that
 * look at nothing, so a run still going PYK_GRACE_MS later is left where it
 * stands, by siglongjmp. That is safe because everything the interpreter
 * touches is the app's own and is thrown away with it, and because it is never
 * done while the thread is in the host's code or where the C library holds a lock.
 *
 * MicroPython does not look at its stack in every place that recurses (its
 * compiler, the comparison of nested values). Its functions are compiled to
 * call __cyg_profile_func_enter as each starts, which leaves the run the same
 * way before the thread's stack ends. */
#include "pyk/pykit.priv.h"
#include "pyk/pykit.h"

#include "py/bc.h"
#include "py/compile.h"
#include "py/cstack.h"
#include "py/gc.h"
#include "py/objexcept.h"
#include "py/objfun.h"
#include "py/objmodule.h"
#include "py/objstr.h"
#include "py/objstringio.h"
#include "py/objtype.h"
#include "py/runtime.h"
#include "py/stream.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#ifndef sigev_notify_thread_id
#define sigev_notify_thread_id _sigev_un._tid
#endif

/* The heap an app starts with, what the thread's stack must have past an app's
 * own for the built-in operations, and an install's limits for its check. */
enum { HEAP_START = 128 << 10, STACK_SPARE = 768 << 10, STACK_MARGIN = 16 << 10,
       CHECK_HEAP = 16 << 20, CHECK_STACK = 256 << 10, CHECK_CPU_MS = 100 };

/* A piece of an app's memory, on its list so that all of it can be given back
 * whatever the interpreter was in the middle of. */
typedef struct piece {
    struct piece *next, **at;
    size_t        size, pad;
} piece;

struct pyk_app {
    mp_state_ctx_t *mp;            /* its interpreter; NULL once stopped mid-operation */
    piece          *pieces;
    size_t          bytes;
    pyk_cfg         cfg;
    char           *name, *src;
    size_t          len;
    int             remade;
    /* the run in progress */
    sigjmp_buf      out;
    volatile int    over;          /* past its deadline: the interpreter stops at its next branch */
    int             stuck;         /* a test's run: taken to be inside an operation that looks at nothing */
    volatile int    busy, kill;    /* in the C library's allocator or its clock; to be left as it comes out */
    volatile int    why;
    char           *stack_end;     /* no function of MicroPython's starts below here */
    timer_t         timer;
    int             run_id;
    uint64_t        host_ms;
    char           *held;          /* the host's answer, until the app has its copy */
};

static __thread pyk_app *g_app;    /* the app this thread is running, but not while the host works for it */
static __thread mp_state_ctx_t *g_mp;
static __thread int g_never;

mp_state_ctx_t pyk_no_app;

mp_state_ctx_t *pyk_ctx(void) { return g_mp; }

/* The CPU a run has used, set by a test instead of read from the thread's clock
 * (pyk_cpu_harness): -1 reads the clock. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#ifdef OC_HARNESS
static atomic_int g_cost = 0;
#else
static atomic_int g_cost = -1;
#endif
static atomic_int g_stuck;
void pyk_cpu_harness(int ms, int stuck) { atomic_store(&g_cost, ms); atomic_store(&g_stuck, stuck); }
static int cpu_held(void) { return atomic_load(&g_cost); }
static int cpu_stuck(void) { return atomic_load(&g_stuck); }
#else
static int cpu_held(void) { return -1; }
static int cpu_stuck(void) { return 0; }
#endif

static uint64_t cpu_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* ---- leaving a run where it stands ------------------------------------------------- */

static _Noreturn void leave(pyk_app *w, int why) {
    w->why = why;
    siglongjmp(w->out, 1);
}

/* An assertion of MicroPython's that failed. */
_Noreturn void pyk_broken(const char *what, const char *file, unsigned line, const char *fn) {
    if (g_app && !g_app->busy) leave(g_app, PYK_ERROR);
    fprintf(stderr, "%s:%u: %s: %s\n", file, line, fn, what);
    abort();
}

/* MicroPython's, for an exception nothing catches: there is always the run's own catch. */
void nlr_jump_fail(void *val) {
    (void)val;
    pyk_broken("an exception outside a run", __FILE__, __LINE__, __func__);
}

/* ThreadSanitizer holds a signal back until the program next calls something
 * it watches, which a loop in the interpreter never does, and does not follow a
 * jump out of a handler. So under it the clock is read on each branch, and a
 * run past its grace leaves as the next function starts. */
#if defined(__SANITIZE_THREAD__)
#define PYK_UNDER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define PYK_UNDER_TSAN 1
#endif
#endif
#ifndef PYK_UNDER_TSAN
#define PYK_UNDER_TSAN 0
#endif

void __cyg_profile_func_enter(void *fn, void *site);
void __cyg_profile_func_exit(void *fn, void *site);
void __cyg_profile_func_enter(void *fn, void *site) {
    (void)fn; (void)site;
    pyk_app *w = g_app;
    if (!w) return;
    if ((char *)__builtin_frame_address(0) < w->stack_end) leave(w, PYK_STACK);
    if (PYK_UNDER_TSAN && w->kill && !w->busy) leave(w, PYK_DEADLINE);
}
void __cyg_profile_func_exit(void *fn, void *site) { (void)fn; (void)site; }

volatile int *pyk_over(void) {
    if (PYK_UNDER_TSAN) (void)cpu_now_ms();
    return g_app ? &g_app->over : &g_never;
}

/* ---- an app's memory --------------------------------------------------------------- */

static void busy_begin(pyk_app *w) { w->busy = 1; atomic_signal_fence(memory_order_seq_cst); }
static void busy_end(pyk_app *w) {
    atomic_signal_fence(memory_order_seq_cst);
    w->busy = 0;
    if (w->kill && g_app == w) leave(w, PYK_DEADLINE);
}

/* `size` bytes counted against the app and every app, or NULL. */
static void *take(pyk_app *w, size_t size) {
    size_t all = size + sizeof(piece);
    if (all < size || all > w->cfg.heap_max || w->bytes > w->cfg.heap_max - all) return NULL;
    if (w->cfg.total && atomic_fetch_add(w->cfg.total, all) + all > w->cfg.total_heap) {
        atomic_fetch_sub(w->cfg.total, all);
        return NULL;
    }
    piece *p = malloc(all);
    if (!p) { if (w->cfg.total) atomic_fetch_sub(w->cfg.total, all); return NULL; }
    p->size = all;
    p->next = w->pieces;
    p->at = &w->pieces;
    if (p->next) p->next->at = &p->next;
    w->pieces = p;
    w->bytes += all;
    return p + 1;
}

static void give(pyk_app *w, void *ptr) {
    if (!ptr) return;
    piece *p = (piece *)ptr - 1;
    *p->at = p->next;
    if (p->next) p->next->at = p->at;
    w->bytes -= p->size;
    if (w->cfg.total) atomic_fetch_sub(w->cfg.total, p->size);
    free(p);
}

void *pyk_plat_alloc(size_t n) {
    pyk_app *w = g_app;
    busy_begin(w);
    void *p = take(w, n);
    busy_end(w);
    return p;
}

void pyk_plat_free(void *p) {
    pyk_app *w = g_app;
    busy_begin(w);
    give(w, p);
    busy_end(w);
}

/* The most the heap may still grow by (py/gc.c). */
size_t gc_get_max_new_split(void) {
    pyk_app *w = g_app;
    size_t left = w->cfg.heap_max - w->bytes;
    if (w->cfg.total) {
        size_t all = atomic_load(w->cfg.total);
        size_t rest = all < w->cfg.total_heap ? w->cfg.total_heap - all : 0;
        if (rest < left) left = rest;
    }
    return left > sizeof(piece) ? left - sizeof(piece) : 0;
}

/* The words of this thread's stack from here to where the run began, a few at
 * a time through a copy: AddressSanitizer keeps marks between a stack's
 * variables, and would take the reading for a fault. */
#if defined(__SANITIZE_ADDRESS__)
#define NO_ASAN __attribute__((no_sanitize_address))
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NO_ASAN __attribute__((no_sanitize("address")))
#endif
#endif
#ifndef NO_ASAN
#define NO_ASAN
#endif
NO_ASAN static __attribute__((noinline)) void collect_stack(void) {
    void **p = __builtin_frame_address(0), **top = (void **)MP_STATE_THREAD(stack_top);
    while (p < top) {
        void *some[64];
        size_t n = 0;
        while (n < 64 && p < top) some[n++] = *(void *volatile *)p++;
        gc_collect_root(some, n);
    }
}

void gc_collect(void) {
    __builtin_unwind_init();       /* every register that may hold a pointer, onto the stack */
    gc_collect_start();
    collect_stack();
    gc_collect_end();
}

/* ---- what print writes: nowhere, as a JavaScript app has no console ------------------ */

void mp_hal_stdout_tx_strn_cooked(const char *str, size_t len) { (void)str; (void)len; }

/* ---- the text json.loads reads (extmod/modjson.c), without the io module ------------ */

static mp_uint_t text_read(mp_obj_t self, void *buf, mp_uint_t size, int *errcode) {
    (void)errcode;
    mp_obj_stringio_t *o = MP_OBJ_TO_PTR(self);
    mp_uint_t left = o->vstr->len > o->pos ? o->vstr->len - o->pos : 0;
    if (size > left) size = left;
    memcpy(buf, o->vstr->buf + o->pos, size);
    o->pos += size;
    return size;
}

static const mp_stream_p_t text_stream = { .read = text_read, .is_text = 1 };

MP_DEFINE_CONST_OBJ_TYPE(mp_type_stringio, MP_QSTR_str, MP_TYPE_FLAG_NONE, protocol, &text_stream);

/* ---- what pykit gives an app --------------------------------------------------------- */

static mp_obj_t name_of(const char *s) { return MP_OBJ_NEW_QSTR(qstr_from_str(s)); }

/* __host(method, json): the daemon's answer, as text. */
static mp_obj_t host_call(mp_obj_t method_in, mp_obj_t args_in) {
    pyk_app *w = g_app;
    if (!mp_obj_is_str(method_in) || !mp_obj_is_str(args_in))
        mp_raise_TypeError(MP_ERROR_TEXT("__host(method, json): two strings"));
    size_t ml, al;
    const char *method = mp_obj_str_get_data(method_in, &ml), *args = mp_obj_str_get_data(args_in, &al);
    if (strlen(method) != ml || strlen(args) != al) mp_raise_TypeError(MP_ERROR_TEXT("__host: the arguments are not text"));
    char err[200] = "not allowed";
    /* The daemon's own work is not the app's: its timer waits meanwhile, and
     * nothing leaves the run. */
    struct itimerspec off, left;
    memset(&off, 0, sizeof off);
    g_app = NULL;
    timer_settime(w->timer, 0, &off, &left);
    uint64_t h0 = cpu_now_ms();
    w->held = w->cfg.call ? w->cfg.call(w->cfg.ctx, w->cfg.install, method, args, err, sizeof err) : NULL;
    w->host_ms += cpu_now_ms() - h0;
    if (cpu_held() < 0 && !left.it_value.tv_sec && !left.it_value.tv_nsec) left.it_value.tv_nsec = 1;
    g_app = w;
    timer_settime(w->timer, 0, &left, NULL);
    if (!w->held) mp_raise_msg_varg(&mp_type_TypeError, MP_ERROR_TEXT("%s"), err);
    mp_obj_t ans = mp_obj_new_str(w->held, strlen(w->held));     /* held is freed as the run ends when this raises */
    busy_begin(w);
    free(w->held);
    w->held = NULL;
    busy_end(w);
    return ans;
}
static MP_DEFINE_CONST_FUN_OBJ_2(host_call_obj, host_call);

/* MicroPython's own shapes for these two are private to their files. */
extern const mp_obj_type_t mp_type_closure;
typedef struct { mp_obj_base_t base; mp_obj_t fun; size_t n_closed; mp_obj_t closed[]; } closure_shape;
typedef struct { mp_obj_base_t base; mp_obj_t meth, self; } bound_shape;

/* __args(f): the names `f` takes, how many of them must be given, and whether
 * it takes any other by name; None when `f` is not a function in Python. */
static mp_obj_t args_of(mp_obj_t f) {
    size_t skip = 0;
    for (;;) {
        if (mp_obj_is_type(f, &mp_type_closure)) { closure_shape *c = MP_OBJ_TO_PTR(f); skip += c->n_closed; f = c->fun; }
        else if (mp_obj_is_type(f, &mp_type_bound_meth)) { bound_shape *b = MP_OBJ_TO_PTR(f); skip++; f = b->meth; }
        else break;
    }
    if (!mp_obj_is_type(f, &mp_type_fun_bc) && !mp_obj_is_type(f, &mp_type_gen_wrap)) return mp_const_none;
    const mp_obj_fun_bc_t *fun = MP_OBJ_TO_PTR(f);
    const uint8_t *ip = fun->bytecode;
    MP_BC_PRELUDE_SIG_DECODE(ip);
    MP_BC_PRELUDE_SIZE_DECODE(ip);
    ip = mp_decode_uint_skip(ip);                                /* its own name */
    mp_obj_t names = mp_obj_new_list(0, NULL);
    size_t n = n_pos_args + n_kwonly_args, need = 0;
    for (size_t i = 0; i < n; i++) {
        qstr q = (qstr)mp_decode_uint(&ip);
        if (i < skip) continue;
        mp_obj_list_append(names, MP_OBJ_NEW_QSTR(q));
        if (i < n_pos_args - n_def_pos_args) need++;
    }
    mp_obj_t r[3] = { names, MP_OBJ_NEW_SMALL_INT(need), mp_obj_new_bool((scope_flags & MP_SCOPE_FLAG_VARKEYWORDS) != 0) };
    return mp_obj_new_tuple(3, r);
}
static MP_DEFINE_CONST_FUN_OBJ_1(args_of_obj, args_of);

/* json.loads as MicroPython has it, but for one thing: it makes each \u escape a
 * character of its own, so an emoji written as two (a surrogate pair) comes out
 * as text no other program can read. The pairs are put together first. */
static int hex4(const char *p, const char *end) {
    int v = 0;
    if (end - p < 4) return -1;
    for (int i = 0; i < 4; i++) {
        int c = p[i], d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
        if (d < 0) return -1;
        v = v * 16 + d;
    }
    return v;
}

static mp_obj_t json_loads(mp_obj_t text) {
    mp_buffer_info_t b;
    mp_get_buffer_raise(text, &b, MP_BUFFER_READ);
    const char *p = b.buf, *end = p + b.len;
    mp_obj_t loads[2];
    mp_load_method(mp_module_get_builtin(MP_QSTR_json, true), MP_QSTR_loads, loads);
    int pairs = 0;
    for (const char *q = p; !pairs && q + 5 < end; q++)
        pairs = q[0] == '\\' && q[1] == 'u' && (q[2] | 32) == 'd' && q[3] >= '8';
    if (!pairs) return mp_call_function_1(loads[0], text);
    vstr_t v;
    vstr_init(&v, b.len + 1);
    while (p < end) {
        if (*p != '\\' || end - p < 2) { vstr_add_byte(&v, (byte)*p++); continue; }
        int hi = p[1] == 'u' ? hex4(p + 2, end) : -1;
        if (hi < 0xD800 || hi > 0xDFFF) { vstr_add_strn(&v, p, 2); p += 2; continue; }
        p += 6;
        int lo = hi < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u' ? hex4(p + 2, end) : -1;
        if (lo >= 0xDC00 && lo <= 0xDFFF) {
            p += 6;
            vstr_add_char(&v, 0x10000 + (unichar)((hi - 0xD800) << 10) + (unichar)(lo - 0xDC00));
        } else vstr_add_char(&v, 0xFFFD);                       /* half of a pair, alone */
    }
    return mp_call_function_1(loads[0], mp_obj_new_str_from_vstr(&v));
}
static MP_DEFINE_CONST_FUN_OBJ_1(json_loads_obj, json_loads);

/* time: what the clock says, and no way to wait. */
static mp_obj_t time_time(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return mp_obj_new_float((mp_float_t)t.tv_sec + (mp_float_t)t.tv_nsec / 1e9);
}
static MP_DEFINE_CONST_FUN_OBJ_0(time_time_obj, time_time);

static mp_obj_t time_gmtime(size_t n, const mp_obj_t *a) {
    mp_float_t at = mp_obj_get_float(n && a[0] != mp_const_none ? a[0] : time_time());
    struct tm tm;
    time_t s = at >= -62135596800.0 && at < 253402300800.0 ? (time_t)at : 0;
    /* From the year 1 to the year 9999. The C library takes a lock for it. */
    int ok = 0;
    if (at >= -62135596800.0 && at < 253402300800.0) {
        busy_begin(g_app);
        ok = gmtime_r(&s, &tm) != NULL;
        busy_end(g_app);
    }
    if (!ok) mp_raise_ValueError(MP_ERROR_TEXT("time out of range"));
    mp_obj_t r[9] = { MP_OBJ_NEW_SMALL_INT(tm.tm_year + 1900), MP_OBJ_NEW_SMALL_INT(tm.tm_mon + 1), MP_OBJ_NEW_SMALL_INT(tm.tm_mday),
                      MP_OBJ_NEW_SMALL_INT(tm.tm_hour), MP_OBJ_NEW_SMALL_INT(tm.tm_min), MP_OBJ_NEW_SMALL_INT(tm.tm_sec),
                      MP_OBJ_NEW_SMALL_INT((tm.tm_wday + 6) % 7), MP_OBJ_NEW_SMALL_INT(tm.tm_yday + 1), MP_OBJ_NEW_SMALL_INT(0) };
    return mp_obj_new_tuple(9, r);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(time_gmtime_obj, 0, 1, time_gmtime);

/* random: from the system each time, so no app shares or sees another's seed. */
static uint64_t random_u64(void) {
    uint64_t v = 0;
    busy_begin(g_app);
    int ok = getrandom(&v, sizeof v, 0) == (ssize_t)sizeof v;
    busy_end(g_app);
    if (!ok) mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("no random numbers"));
    return v;
}
/* One of `n` numbers from 0, each as likely. */
static uint64_t random_below(uint64_t n) {
    uint64_t past = UINT64_MAX - UINT64_MAX % n, v;
    do v = random_u64(); while (v >= past);
    return v % n;
}
static mp_obj_t random_random(void) { return mp_obj_new_float((mp_float_t)(random_u64() >> 11) / 9007199254740992.0); }
static MP_DEFINE_CONST_FUN_OBJ_0(random_random_obj, random_random);
static mp_obj_t random_randint(mp_obj_t a_in, mp_obj_t b_in) {
    mp_int_t a = mp_obj_get_int(a_in), b = mp_obj_get_int(b_in);
    if (a > b) mp_raise_ValueError(MP_ERROR_TEXT("empty range"));
    uint64_t n = (uint64_t)b - (uint64_t)a + 1;
    return mp_obj_new_int((mp_int_t)((uint64_t)a + (n ? random_below(n) : random_u64())));
}
static MP_DEFINE_CONST_FUN_OBJ_2(random_randint_obj, random_randint);
static mp_obj_t random_choice(mp_obj_t seq) {
    mp_int_t n = mp_obj_get_int(mp_obj_len(seq));
    if (n <= 0) mp_raise_msg(&mp_type_IndexError, MP_ERROR_TEXT("nothing to choose from"));
    return mp_obj_subscr(seq, mp_obj_new_int_from_uint(random_below((uint64_t)n)), MP_OBJ_SENTINEL);
}
static MP_DEFINE_CONST_FUN_OBJ_1(random_choice_obj, random_choice);

static void put(mp_obj_dict_t *d, const char *name, mp_obj_t v) { mp_obj_dict_store(MP_OBJ_FROM_PTR(d), name_of(name), v); }

static mp_obj_dict_t *module(const char *name) { return mp_obj_module_get_globals(mp_obj_new_module(qstr_from_str(name))); }

/* ---- an interpreter made ---------------------------------------------------------------- */

/* Where the prelude's names are kept: under a key no import can name. */
#define PRELUDE_KEY MP_OBJ_NEW_SMALL_INT(0)

static mp_obj_dict_t *prelude_names(void) {
    mp_map_elem_t *e = mp_map_lookup(&MP_STATE_VM(mp_loaded_modules_dict).map, PRELUDE_KEY, MP_MAP_LOOKUP);
    return e ? MP_OBJ_TO_PTR(e->value) : NULL;
}

/* `src` compiled as `name`, its names in `d`, and run when `run`. */
static void exec_in(mp_obj_dict_t *d, const char *name, const char *src, size_t len, int run) {
    mp_globals_set(d);
    mp_locals_set(d);
    mp_lexer_t *lex = mp_lexer_new_from_str_len(qstr_from_str(name), src, len, 0);
    qstr file = lex->source_name;
    mp_parse_tree_t tree = mp_parse(lex, MP_PARSE_FILE_INPUT);
    mp_obj_t f = mp_compile(&tree, file, false);
    if (run) mp_call_function_0(f);
}

static mp_obj_t find_dispatch(void) {
    mp_obj_dict_t *d = prelude_names();
    mp_map_elem_t *e = d ? mp_map_lookup(&d->map, name_of("dispatch"), MP_MAP_LOOKUP) : NULL;
    if (!e) e = mp_map_lookup(&MP_STATE_VM(dict_main).map, name_of("dispatch"), MP_MAP_LOOKUP);
    return e && mp_obj_is_callable(e->value) ? e->value : MP_OBJ_NULL;
}

/* The interpreter begun, and the app's modules. */
static void begin(pyk_app *w) {
    void *heap = pyk_plat_alloc(HEAP_START);
    if (!heap) leave(w, PYK_HEAP);
    gc_init(heap, (char *)heap + HEAP_START);
    mp_init();
    mp_obj_dict_t *mine = &MP_STATE_VM(dict_main);
    /* __main__ as this app's own, before MicroPython's constant one is found. */
    mp_module_context_t *m = m_new_obj(mp_module_context_t);
    m->module.base.type = &mp_type_module;
    m->module.globals = mine;
    mp_obj_dict_store(MP_OBJ_FROM_PTR(&MP_STATE_VM(mp_loaded_modules_dict)), name_of("__main__"), MP_OBJ_FROM_PTR(m));
    mp_obj_dict_t *d = module("json");
    mp_obj_t of[2];
    mp_load_method(mp_module_get_builtin(MP_QSTR_json, true), MP_QSTR_dumps, of);
    put(d, "dumps", of[0]);
    put(d, "loads", MP_OBJ_FROM_PTR(&json_loads_obj));
    d = module("time");
    put(d, "time", MP_OBJ_FROM_PTR(&time_time_obj));
    put(d, "gmtime", MP_OBJ_FROM_PTR(&time_gmtime_obj));
    d = module("random");
    put(d, "random", MP_OBJ_FROM_PTR(&random_random_obj));
    put(d, "randint", MP_OBJ_FROM_PTR(&random_randint_obj));
    put(d, "choice", MP_OBJ_FROM_PTR(&random_choice_obj));
}

static void begin_app(pyk_app *w) {
    mp_obj_dict_t *mine = &MP_STATE_VM(dict_main);
    if (!w->cfg.prelude) put(mine, "__host", MP_OBJ_FROM_PTR(&host_call_obj));
    else {
        mp_obj_dict_t *d = MP_OBJ_TO_PTR(mp_obj_new_dict(0));
        mp_obj_dict_store(MP_OBJ_FROM_PTR(&MP_STATE_VM(mp_loaded_modules_dict)), PRELUDE_KEY, MP_OBJ_FROM_PTR(d));
        put(d, "__name__", name_of("openchime"));
        put(d, "__host", MP_OBJ_FROM_PTR(&host_call_obj));
        put(d, "__args", MP_OBJ_FROM_PTR(&args_of_obj));
        exec_in(d, "openchime", w->cfg.prelude, strlen(w->cfg.prelude), 1);
        size_t n;
        mp_obj_t *all;
        mp_obj_get_array(mp_obj_dict_get(MP_OBJ_FROM_PTR(d), name_of("__all__")), &n, &all);
        for (size_t i = 0; i < n; i++) mp_obj_dict_store(MP_OBJ_FROM_PTR(mine), all[i], mp_obj_dict_get(MP_OBJ_FROM_PTR(d), all[i]));
    }
    exec_in(mine, w->name, w->src, w->len, 1);
    if (find_dispatch() == MP_OBJ_NULL) mp_raise_msg(&mp_type_NameError, MP_ERROR_TEXT("the app defines no dispatch()"));
}

/* ---- the CPU timer --------------------------------------------------------------------- */

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_signal, g_handled;
static __thread int g_runs;

static void on_timer(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)uc;
    pyk_app *w = g_app;
    if (!w || si->si_value.sival_int != w->run_id) return;       /* a run that has ended */
    if (!w->over && !w->stuck) { w->over = 1; return; }
    if (w->busy || PYK_UNDER_TSAN) { w->kill = 1; return; }
    leave(w, PYK_DEADLINE);
}

static void timer_once(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_timer;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    g_signal = SIGRTMIN + 4;
    g_handled = sigaction(g_signal, &sa, NULL) == 0;
}

/* The timer armed for `ms` of this thread's CPU, then each PYK_GRACE_MS. 0, or -1. */
static int timer_begin(pyk_app *w, uint32_t ms) {
    pthread_once(&g_once, timer_once);
    if (++g_runs <= 0) g_runs = 1;
    w->run_id = g_runs;
    struct sigevent se;
    memset(&se, 0, sizeof se);
    se.sigev_notify = SIGEV_THREAD_ID;
    se.sigev_signo = g_signal;
    se.sigev_value.sival_int = w->run_id;
    se.sigev_notify_thread_id = gettid();
    if (!g_handled || timer_create(CLOCK_THREAD_CPUTIME_ID, &se, &w->timer) != 0) return -1;
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    its.it_value.tv_sec = ms / 1000;
    its.it_value.tv_nsec = ms ? (long)(ms % 1000) * 1000000L : 1;
    its.it_interval.tv_nsec = PYK_GRACE_MS * 1000000L;
    w->stuck = cpu_stuck();
    if (cpu_held() >= 0) {                      /* a test's: past it from the start, or never */
        its.it_value.tv_sec = 0;
        its.it_value.tv_nsec = (uint32_t)cpu_held() < ms ? 0 : w->stuck ? 1000000L : 1;
    }
    timer_settime(w->timer, 0, &its, NULL);
    return 0;
}

/* ---- running the interpreter ------------------------------------------------------------- */

/* One thing for the interpreter to do, and how it ended. */
enum { DO_CHECK, DO_LOAD, DO_RUN };
typedef struct {
    int         what;
    const char *input;
    char       *answer;
    char       *err;
    size_t      cap;
} task;

typedef struct { char *at; size_t left; } words;
static void words_put(void *data, const char *s, size_t n) {
    words *o = data;
    if (n > o->left) n = o->left;
    memcpy(o->at, s, n);
    o->at += n;
    o->left -= n;
    *o->at = '\0';
}

/* The exception as words, "SyntaxError: invalid syntax (main.py, line 3)", and
 * as how a run ended. Its own words may be the app's code to make. */
static void say_exception(pyk_app *w, mp_obj_t ex, char *err, size_t cap) {
    if (!err || !cap) return;
    char at[80] = "";
    size_t n = 0, *tb = NULL;
    mp_obj_exception_get_traceback(ex, &n, &tb);
    busy_begin(w);
    for (size_t i = 0; i + 2 < n && !at[0]; i += 3)              /* the innermost line of the app's own */
        if (!strcmp(qstr_str((qstr)tb[i]), w->name)) snprintf(at, sizeof at, " (%.40s, line %u)", w->name, (unsigned)tb[i + 1]);
    busy_end(w);
    size_t room = strlen(at) + 1;
    if (cap <= room) return;
    words o = { err, cap - room };
    mp_print_t pr = { &o, words_put };
    mp_obj_print_helper(&pr, ex, PRINT_EXC);
    memcpy(o.at, at, room);
}

static int kind_of(mp_obj_t ex) {
    const mp_obj_type_t *t = mp_obj_get_type(ex);
    if (mp_obj_is_subclass_fast(MP_OBJ_FROM_PTR(t), MP_OBJ_FROM_PTR(&mp_type_MemoryError))) return PYK_HEAP;
    if (t == &mp_type_RuntimeError) {
        mp_obj_t v = mp_obj_exception_get_value(ex);
        if (mp_obj_is_str(v) && !strcmp(mp_obj_str_get_str(v), "maximum recursion depth exceeded")) return PYK_STACK;
    }
    return PYK_ERROR;
}

/* The task itself, in the interpreter. */
static void do_task(pyk_app *w, task *t) {
    if (t->what == DO_CHECK) { begin(w); exec_in(&MP_STATE_VM(dict_main), w->name, w->src, w->len, 0); return; }
    if (t->what == DO_LOAD) { begin(w); begin_app(w); return; }
    mp_obj_t f = find_dispatch();
    if (f == MP_OBJ_NULL) mp_raise_msg(&mp_type_NameError, MP_ERROR_TEXT("no dispatch()"));
    mp_obj_t a = mp_call_function_1(f, mp_obj_new_str(t->input, strlen(t->input)));
    if (!mp_obj_is_str(a)) mp_raise_TypeError(MP_ERROR_TEXT("dispatch() must answer a string"));
    size_t n;
    const char *s = mp_obj_str_get_data(a, &n);
    busy_begin(w);
    char *z = malloc(n + 1);
    if (z) { memcpy(z, s, n); z[n] = '\0'; }
    t->answer = z;
    busy_end(w);
    if (!z) mp_raise_msg(&mp_type_MemoryError, NULL);
}

/* The task with every exception caught: PYK_*. */
static __attribute__((noinline)) int caught(pyk_app *w, task *t) {
    nlr_buf_t nlr;
    nlr.ret_val = NULL;
    volatile int rc;
    if (nlr_push(&nlr) == 0) {
        nlr_set_abort(&nlr);
        do_task(w, t);
        nlr_pop();
        rc = PYK_OK;
    } else if (!nlr.ret_val) {
        rc = PYK_DEADLINE;
        if (t->err) snprintf(t->err, t->cap, "it ran past its CPU time");
    } else {
        mp_obj_t ex = MP_OBJ_FROM_PTR(nlr.ret_val);
        rc = kind_of(ex);
        nlr_buf_t again;                                         /* saying it may raise, or run on */
        again.ret_val = NULL;
        if (nlr_push(&again) == 0) {
            nlr_set_abort(&again);
            say_exception(w, ex, t->err, t->cap);
            nlr_pop();
        } else if (!again.ret_val) rc = PYK_DEADLINE;
    }
    nlr_set_abort(NULL);
    MP_STATE_VM(vm_abort) = false;
    MP_STATE_THREAD(nlr_top) = NULL;
    return rc;
}

/* Everything the interpreter holds given back. */
static void drop(pyk_app *w) {
    while (w->pieces) give(w, w->pieces + 1);
    w->mp = NULL;
}

/* `t` done by `w`'s interpreter on this thread within `cpu_ms`: PYK_*. A run
 * left where it stood takes the interpreter with it. */
static __attribute__((noinline)) int guarded(pyk_app *w, task *t, uint32_t cpu_ms) {
    if (!w->mp) {
        w->mp = take(w, sizeof *w->mp);
        if (!w->mp) { if (t->err) snprintf(t->err, t->cap, "no memory for the app"); return PYK_HEAP; }
        memset(w->mp, 0, sizeof *w->mp);
    }
    w->over = w->busy = w->kill = 0;
    w->why = PYK_OK;
    char *top = __builtin_frame_address(0);
    w->stack_end = top - w->cfg.stack_max - STACK_SPARE;
    /* The signal let through while the run lasts, whatever the thread had. */
    sigset_t mine, was;
    if (timer_begin(w, cpu_ms) != 0) { if (t->err) snprintf(t->err, t->cap, "no CPU timer for the run"); return PYK_ERROR; }
    sigemptyset(&mine);
    sigaddset(&mine, g_signal);
    pthread_sigmask(SIG_UNBLOCK, &mine, &was);
    g_mp = w->mp;
    volatile int rc = PYK_ERROR;
    if (sigsetjmp(w->out, 1) == 0) {
        g_app = w;
        atomic_signal_fence(memory_order_seq_cst);
        mp_cstack_init_with_top(top, w->cfg.stack_max + STACK_MARGIN);
        rc = caught(w, t);
        atomic_signal_fence(memory_order_seq_cst);
        g_app = NULL;
    } else {
        g_app = NULL;
        rc = w->why;
        drop(w);
        if (t->err) snprintf(t->err, t->cap, "%s", rc == PYK_STACK ? "it is nested too deeply" : rc == PYK_DEADLINE ? "it ran past its CPU time" :
                             rc == PYK_HEAP ? "no memory for the app" : "the interpreter failed");
    }
    timer_delete(w->timer);
    pthread_sigmask(SIG_SETMASK, &was, NULL);
    free(w->held);
    w->held = NULL;
    if (rc != PYK_OK) { free(t->answer); t->answer = NULL; }
    return rc;
}

/* ---- the library -------------------------------------------------------------------------- */

int pyk_is(const char *name) {
    size_t n = name ? strlen(name) : 0;
    return n > 3 && !strcmp(name + n - 3, ".py");
}

static pyk_app *make(const char *name, const char *src, size_t len, const pyk_cfg *cfg, int what, int *rc, char *err, size_t cap) {
    if (err && cap) err[0] = '\0';
    *rc = PYK_HEAP;
    pyk_app *w = calloc(1, sizeof *w);
    if (!w) { if (err && cap) snprintf(err, cap, "no memory for the app"); return NULL; }
    w->cfg = *cfg;
    w->len = len;
    w->name = strdup(name ? name : "app.py");
    /* Its source is kept to make it again from, and counts as its memory. */
    size_t kept = len + 1;
    size_t all = cfg->total ? atomic_fetch_add(cfg->total, kept) + kept : 0;
    if (kept <= cfg->heap_max && all <= cfg->total_heap) w->src = malloc(kept);
    if (w->name && w->src) {
        memcpy(w->src, src, len);
        w->src[len] = '\0';
        w->cfg.heap_max -= kept;
        task t = { .what = what, .err = err && cap ? err : NULL, .cap = cap };
        *rc = guarded(w, &t, cfg->cpu_ms);
    } else if (err && cap) snprintf(err, cap, "it is larger than an app may hold");
    if (*rc == PYK_OK) return w;
    if (err && cap && !err[0]) snprintf(err, cap, "it could not be loaded");
    pyk_free(w);
    return NULL;
}

pyk_app *pyk_new(const char *name, const char *src, size_t len, const pyk_cfg *cfg, int *rc, char *err, size_t cap) {
    return make(name, src, len, cfg, DO_LOAD, rc, err, cap);
}

void pyk_free(pyk_app *w) {
    if (!w) return;
    drop(w);
    if (w->cfg.total) atomic_fetch_sub(w->cfg.total, w->len + 1);
    free(w->src);
    free(w->name);
    free(w);
}

int pyk_check(const char *name, const char *src, size_t len, char *err, size_t cap) {
    pyk_cfg cfg = { .heap_max = CHECK_HEAP, .stack_max = CHECK_STACK, .cpu_ms = CHECK_CPU_MS };
    int rc;
    pyk_app *w = make(name, src, len, &cfg, DO_CHECK, &rc, err, cap);
    pyk_free(w);
    return rc == PYK_OK ? 0 : -1;
}

int pyk_run(pyk_app *w, const char *input, uint32_t cpu_ms, char **answer, uint64_t *used_ms) {
    *answer = NULL;
    uint64_t t0 = cpu_now_ms();
    w->host_ms = 0;
    int rc = PYK_OK;
    if (!w->mp) {
        task again = { .what = DO_LOAD };
        rc = guarded(w, &again, w->cfg.cpu_ms);
        if (rc == PYK_OK) w->remade++;
        else drop(w);
    }
    if (rc == PYK_OK) {
        task t = { .what = DO_RUN, .input = input ? input : "" };
        rc = guarded(w, &t, cpu_ms);
        *answer = t.answer;
    }
    uint64_t all = cpu_now_ms() - t0;
    *used_ms = cpu_held() >= 0 ? (uint64_t)cpu_held() : all > w->host_ms ? all - w->host_ms : 0;
    return rc;
}

size_t pyk_heap(const pyk_app *w) { return w ? w->bytes + w->len + 1 : 0; }

int pyk_remade(const pyk_app *w) { return w->remade; }
