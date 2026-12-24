/* The in-workspace apps' runtime (docs/details/APPS.md §10): an app's
 * JavaScript, on quickjs-ng, its Python, on MicroPython (libs/pykit), or its
 * WebAssembly module, on WAMR's interpreter (libs/wasmkit), in the daemon's
 * process. The entry chooses: a name ending .wasm and bytes starting with
 * WebAssembly's magic are a module, a name ending .py is Python, anything else
 * JavaScript; everything below is the same for each.
 *
 * - One QuickJS runtime per JavaScript app, its context made raw and given
 *   only the language's own objects (no file, environment, socket, process or
 *   timer) and one host function, `__host(method, json)`, through which every
 *   call the app makes reaches the daemon (ocd_apprt_host.call). A Python app
 *   has an interpreter of its own and the same function. A module may import
 *   only `openchime.call` and `openchime.result`, which reach the same.
 * - Runs happen on a small pool of worker threads, never on the net loop or
 *   the database writer; one app runs on one thread at a time.
 * - Limits per app: its heap, its stack, a CPU deadline per run (counted only
 *   while its own code runs) and a CPU budget a minute; and one heap budget
 *   for every app together. An app past one is stopped, the run fails, and
 *   the daemon goes on; three such overruns in an hour quarantine it until it
 *   is switched on again.
 * - Two switches: the runtime's, for the workspace, and one an app.
 *
 * A JavaScript app defines `dispatch(input)`: given a run's input (a string,
 * JSON), it returns its answer as a string, or a promise of one; a Python app
 * defines the same, answering a string. A module exports
 * `oc_dispatch(ptr, len)`, which does the same from its memory. */
#ifndef OCD_APPRT_H
#define OCD_APPRT_H

#include <stddef.h>
#include <stdint.h>

typedef struct ocd_apprt ocd_apprt;

typedef struct {
    size_t   heap_max;           /* an app's heap */
    size_t   stack_max;          /* an app's stack */
    size_t   total_heap;         /* every app's heap together */
    uint32_t deadline_ms;        /* CPU in one run */
    uint32_t budget_ms;          /* CPU in a minute */
    uint32_t overruns_max;       /* overruns in `overrun_window_ms` that quarantine */
    uint32_t overrun_window_ms;
    int      workers;
} ocd_apprt_limits;

#define OCD_APPRT_HEAP_MAX      (16u << 20)
#define OCD_APPRT_STACK_MAX     (256u << 10)
#define OCD_APPRT_TOTAL_LEAN    (48u << 20)     /* REQ-210 */
#define OCD_APPRT_TOTAL_FULL    (160u << 20)    /* REQ-211 */
#define OCD_APPRT_DEADLINE_MS   100u
#define OCD_APPRT_BUDGET_MS     1000u
#define OCD_APPRT_OVERRUNS      3u
#define OCD_APPRT_WINDOW_MS     3600000u
#define OCD_APPRT_WORKERS       2

/* The defaults of APPS.md §10.2; `lean` the lean profile's heap budget. */
void ocd_apprt_limits_default(ocd_apprt_limits *l, int lean);

/* What a run stopped on. */
enum {
    OCD_APPRT_OK = 0,
    OCD_APPRT_ERROR,        /* the app threw, or answered no string */
    OCD_APPRT_DEADLINE,     /* past its CPU in one run */
    OCD_APPRT_BUDGET,       /* past its CPU in a minute */
    OCD_APPRT_HEAP,         /* out of its heap, or of every app's */
    OCD_APPRT_STACK,        /* past its stack */
    OCD_APPRT_OFF,          /* the runtime, or the app, is switched off */
    OCD_APPRT_QUARANTINED,
    OCD_APPRT_UNKNOWN       /* no such app loaded */
};

/* The daemon, as the runtime reaches it. Each is called on a worker thread. */
typedef struct {
    void *ctx;
    /* App `install` calls host method `method` with `args` (JSON): the
     * answer (JSON, heap), or NULL with why in `err`, which the app gets
     * thrown. NULL: every call is refused. */
    char *(*call)(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap);
    /* App `install` was quarantined, after its overruns (`why` the last). */
    void (*quarantined)(void *ctx, uint64_t install, int why);
    /* A run submitted with ocd_apprt_submit ended: its ticket, how
     * (OCD_APPRT_*), and the app's answer or NULL. */
    void (*done)(void *ctx, uint64_t install, uint64_t ticket, int rc, const char *answer);
    /* Run in every app in JavaScript, and in every app in Python, before its own
     * code: the listener API (apprt.bindings.c, apprt.python.c). NULL: none, and
     * the app defines dispatch() itself. */
    const char *prelude, *prelude_python;
} ocd_apprt_host;

ocd_apprt *ocd_apprt_new(const ocd_apprt_limits *l, const ocd_apprt_host *host);
void ocd_apprt_free(ocd_apprt *rt);

/* App `install`'s code `src` (`len` bytes, named `name` in its errors),
 * compiled and run once, in place of any it had. 0, or -1 with why in `err`. */
int  ocd_apprt_load(ocd_apprt *rt, uint64_t install, const char *name, const char *src, size_t len, char *err, size_t cap);
/* The same on a worker, so the net loop never runs an app's code: the end
 * told to host.done with `*ticket`, OCD_APPRT_OK or OCD_APPRT_ERROR and why
 * as its answer. 0, or OCD_APPRT_HEAP. */
int  ocd_apprt_submit_load(ocd_apprt *rt, uint64_t install, const char *name, const char *src, size_t len, uint64_t *ticket);
/* `fn(arg)` on a worker: the daemon's own work for apps that may block (an
 * exchange with an OAuth provider). 0, or -1. */
int  ocd_apprt_task(ocd_apprt *rt, void (*fn)(void *arg), void *arg);
void ocd_apprt_unload(ocd_apprt *rt, uint64_t install);
int  ocd_apprt_loaded(ocd_apprt *rt, uint64_t install);

/* The switches. An app switched on again is out of quarantine, its overruns
 * forgotten. ocd_apprt_quarantine puts one in quarantine as it starts (its
 * stored state). */
void ocd_apprt_enable(ocd_apprt *rt, int on);
void ocd_apprt_app_enable(ocd_apprt *rt, uint64_t install, int on);
void ocd_apprt_quarantine(ocd_apprt *rt, uint64_t install);
int  ocd_apprt_quarantined(ocd_apprt *rt, uint64_t install);

/* A run of `install`'s dispatch(input), on a worker: its ticket in `*ticket`,
 * the end told to host.done. 0, or the OCD_APPRT_* that refused it. */
int ocd_apprt_submit(ocd_apprt *rt, uint64_t install, const char *input, uint64_t *ticket);
/* The same, waited for: the OCD_APPRT_* it ended with, and the answer
 * (heap) in `*answer` when OK. */
int ocd_apprt_run(ocd_apprt *rt, uint64_t install, const char *input, char **answer);

/* Every app's heap in use now, in bytes. */
size_t ocd_apprt_heap_used(ocd_apprt *rt);

/* An outcome's name: "deadline", "heap", ... */
const char *ocd_apprt_why(int rc);

/* ---- the bindings (apprt.bindings.c) ---------------------------------------
 *
 * What an app's code reaches, written by hand (ARCH-133): the prelude, a
 * Bolt-like listener API (`app.message`, `app.event`, `app.command`,
 * `app.action`, `app.view`, `app.shortcut`, with `ack`, `say`, `respond`
 * and `client.<method>`, docs/plans/BOLT.md §4) and the platform services
 * (`app.store`, `app.files`, `app.secrets`, `app.fetch`, `app.oauth`,
 * `app.schedule`, `app.webhook`; APPS.md §10.4); and, on a worker, every
 * call it makes, each argument checked before anything is asked of the
 * daemon. What needs the daemon's state goes to the net loop through
 * `loop`; an outbound request is made here, only to the app's own hosts and
 * never to a private address.
 *
 * A run's input is {"type": "event" | "slash_commands" | "interactive" |
 * "schedule" | "webhook", "body": ...}: the first three as Socket Mode
 * carries them. Its answer is the acknowledgement's payload (JSON, or ""),
 * or for a webhook {"status", "content_type", "body"}. */

typedef struct ocd_apphost ocd_apphost;

/* The net loop, asked from a worker and waited for: `kind` "api" (a Web API
 * method as the app's bot: {"method","args"}), "svc" (a service:
 * {"op","text","value","value_b64","user"}) or "respond" ({"url",
 * "message"}). The answer's JSON (heap), or NULL with why in `err`. */
typedef char *(*ocd_apphost_loop_fn)(void *ctx, uint64_t install, const char *kind, const char *json, char *err, size_t cap);

/* One outbound request: 0 with the answer's status, type (heap, may be
 * NULL) and body (heap, `*out_len` bytes, NUL-terminated), or -1. */
typedef int (*ocd_apphost_send_fn)(void *ctx, const char *method, const char *url, const char *ctype, const char *body,
                                  size_t len, const char *headers, int timeout_ms, int *status, char **out_ctype,
                                  char **out, size_t *out_len);

#define OCD_APPHOST_FETCH_MAX   (1u << 20)   /* a request's body, and an answer's */
#define OCD_APPHOST_FETCH_MS    10000

ocd_apphost *ocd_apphost_new(ocd_apphost_loop_fn loop, void *loop_ctx);
void ocd_apphost_free(ocd_apphost *h);
/* The outbound sender: NULL for the real one (unfurl.h's gated request). */
void ocd_apphost_set_sender(ocd_apphost *h, ocd_apphost_send_fn fn, void *ctx);
/* What install `install` may reach, from its manifest: its hosts. 0, or -1. */
int  ocd_apphost_set_app(ocd_apphost *h, uint64_t install, const char *manifest);
void ocd_apphost_drop_app(ocd_apphost *h, uint64_t install);
/* The prelude every app runs first, in JavaScript and in Python
 * (ocd_apprt_host.prelude, .prelude_python). */
const char *ocd_apprt_prelude(void);
const char *ocd_apprt_prelude_python(void);

/* `text` with its `__METHODS__` the Web API's method names, as a JSON array (heap), or NULL. */
char *ocd_apprt_with_methods(const char *text);
/* ocd_apprt_host.call, with `ctx` the apphost. */
char *ocd_apphost_call(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap);
/* Whether `url` is one install `install` may reach: https, a host its
 * manifest names, and every address it has a public one. 1 or 0, with why. */
int  ocd_apphost_url_ok(ocd_apphost *h, uint64_t install, const char *url, char *why, size_t cap);
/* An OAuth provider's token address asked, the form `form`
 * (x-www-form-urlencoded) posted: what it answered, kept as the daemon
 * keeps a connection's tokens, {"access_token","refresh_token",
 * "expires_at_ms"} (heap), or NULL with why. On a worker. */
char *ocd_apphost_token_exchange(ocd_apphost *h, const char *token_url, const char *form, const char *old_refresh,
                                 char *err, size_t cap);

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The CPU every app's run is taken to use from here on, `ms`, all of it at its
 * start (wk_cpu_harness, pyk_cpu_harness): a run allowed no more than that is
 * stopped at its limit, and any other goes on for as long as it likes. -1: the
 * thread's own clock, as in what ships. */
void ocd_apprt_cpu_harness(int ms);
/* Returns once no job is queued and no worker is in one. Not for a thread the
 * workers' calls wait on, while one may be calling. */
void ocd_apprt_quiet_harness(ocd_apprt *rt);
#endif

#endif
