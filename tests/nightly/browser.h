/* The driver's browser (docs/details/TESTING.md §2.2c): the machine's own
 * Chrome or Chromium, headless, over the web client the daemon serves. It is
 * spoken to in the DevTools protocol on a pair of pipes
 * (--remote-debugging-pipe: JSON messages, each ended by a NUL), so it has no
 * port and needs no driver program.
 *
 * The client is one canvas; what it drew is in the hidden layer it keeps for
 * assistive technology (a11y.web.c), an element per control, with its id and
 * its name, where it is drawn. A flow finds a control there and presses it
 * with the mouse, as a person would.
 *
 * The client is the harness build's (build/web-harness), driven as the desktop
 * one is: it takes `sync` and `clock` from here (harness.web.c), through an
 * object put in the page before its scripts, and has no loop of its own. A step
 * is the act, a `sync`, and one look. A page that is not the client -- the
 * sign-in page, a website with the chat in it -- has no `sync`: there the wait
 * is for the browser's own event, a page having loaded, a request answered.
 * Nothing here has a limit (TESTING.md §3); a page or a browser that is gone,
 * or a client that stopped, fails the step at once.
 * Header-only; every function is static inline (a test folder holds no
 * helper .c). */
#ifndef OC_NIGHTLY_BROWSER_H
#define OC_NIGHTLY_BROWSER_H

#include "check.h"
#include "driver.h"
#include "testenv.h"

#include <fcntl.h>
#include <mbedtls/base64.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    pid_t  pid;
    int    to, from;                   /* the two pipes */
    char   dir[256];                   /* its profile, its log, what it saves (under saved/) */
    char   session[80];                /* the page's */
    int    id;                         /* the last call's number */
    int    saved, unsaved;             /* downloads that ended whole, and that did not */
    int    crashed;                    /* the page is gone, and answers nothing more */
    int    stopped;                    /* the client in the page stopped, or never started: said, and nothing more comes of it */
    int    loaded;                     /* the page at `at` has loaded */
    char   at[600];                    /* the address the page went to last */
    char  *buf;                        /* what was read and not yet taken */
    size_t len, cap;
} browser;

/* `s` as a JSON string, quotes and all (heap). */
static inline char *br_json(const char *s) {
    char *o = malloc(strlen(s) * 6 + 3), *p = o;
    if (!o) return NULL;
    *p++ = '"';
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { *p++ = '\\'; *p++ = *s; }
        else if ((unsigned char)*s < 0x20) p += sprintf(p, "\\u%04x", (unsigned char)*s);
        else *p++ = *s;
    }
    *p++ = '"'; *p = '\0';
    return o;
}

/* The next message (heap), or NULL when the browser has gone. */
static inline char *br_next(browser *b) {
    for (;;) {
        char *end = b->len ? memchr(b->buf, '\0', b->len) : NULL;
        if (end) {
            size_t n = (size_t)(end - b->buf) + 1;
            char *m = malloc(n);
            if (m) memcpy(m, b->buf, n);
            memmove(b->buf, b->buf + n, b->len - n);
            b->len -= n;
            return m;
        }
        if (b->len + 65536 > b->cap) {
            char *g = realloc(b->buf, b->cap * 2 + 65536);
            if (!g) return NULL;
            b->buf = g; b->cap = b->cap * 2 + 65536;
        }
        ssize_t n = read(b->from, b->buf + b->len, b->cap - b->len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return NULL;
        b->len += (size_t)n;
    }
}

/* The string `"key":"..."` of an answer, as far as its closing quote, into `out`: 1 when it is there. */
static inline int br_string(const char *m, const char *key, char *out, size_t cap) {
    char k[64];
    snprintf(k, sizeof k, "\"%s\":\"", key);
    const char *p = m ? strstr(m, k) : NULL;
    if (cap) out[0] = '\0';
    if (!p) return 0;
    size_t o = 0;
    for (p += strlen(k); *p && *p != '"' && o + 1 < cap; p++) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p;
    }
    out[o] = '\0';
    return 1;
}

#define BR_STOPPED "the client stopped: "
static inline void br_heard(browser *b, const char *m) {
    if (strstr(m, "\"Browser.downloadProgress\"") && strstr(m, "\"state\":\"completed\"")) b->saved++;
    if (strstr(m, "\"Browser.downloadProgress\"") && strstr(m, "\"state\":\"canceled\"")) b->unsaved++;
    if (strstr(m, "\"method\":\"Inspector.targetCrashed\"")) { b->crashed = 1; printf("    the page crashed\n"); }
    /* What the page says on its console, kept with the run; the client's stop among it (BR_PAGE). */
    if (strstr(m, "\"method\":\"Runtime.consoleAPICalled\"") || strstr(m, "\"method\":\"Runtime.exceptionThrown\"")) {
        char said[600] = "";
        if (!br_string(m, "value", said, sizeof said)) br_string(m, "description", said, sizeof said);
        if (oc_ui_trace) fprintf(oc_ui_trace, "browser: says %s\n", said);
        if (!strncmp(said, BR_STOPPED, sizeof BR_STOPPED - 1)) { b->stopped = 1; printf("    %s\n", said); }
    }
    /* The page's own, not a frame's inside it. */
    if (strstr(m, "\"method\":\"Page.frameNavigated\"") && !strstr(m, "\"parentId\"")) { br_string(m, "url", b->at, sizeof b->at); b->loaded = 0; }
    if (strstr(m, "\"method\":\"Page.loadEventFired\"")) b->loaded = 1;
}

/* `method` with `params` (a JSON object): its answer (heap), or NULL. What
 * happened meanwhile is heard on the way. */
static inline char *br_call(browser *b, const char *method, const char *params) {
    if (!b || b->crashed) return NULL;
    size_t cap = strlen(params) + strlen(method) + 200;
    char *out = malloc(cap), head[40];
    if (!out) return NULL;
    int id = ++b->id;
    int n = b->session[0] ? snprintf(out, cap, "{\"id\":%d,\"sessionId\":\"%s\",\"method\":\"%s\",\"params\":%s}", id, b->session, method, params)
                          : snprintf(out, cap, "{\"id\":%d,\"method\":\"%s\",\"params\":%s}", id, method, params);
    for (int at = 0; at <= n; ) {
        ssize_t w = write(b->to, out + at, (size_t)(n + 1 - at));          /* the NUL ends it */
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { free(out); return NULL; }
        at += (int)w;
    }
    free(out);
    int hl = snprintf(head, sizeof head, "{\"id\":%d,", id);
    for (char *m; (m = br_next(b)) != NULL; free(m)) {
        if (!strncmp(m, head, (size_t)hl)) return m;
        br_heard(b, m);
        if (b->crashed) { free(m); return NULL; }
    }
    return NULL;
}

/* The page's answer to `js`, a promise waited for, as a string in `out`: 0, or
 * -1 when it threw or the page went elsewhere meanwhile. */
static inline int br_eval(browser *b, const char *js, char *out, size_t cap) {
    size_t n = strlen(js) + 120;
    char *e = malloc(n), *q = NULL, *params = NULL, *m = NULL;
    int rc = -1;
    if (e) { snprintf(e, n, "(async () => String(await (%s)))()", js); q = br_json(e); }
    if (q && (params = malloc(strlen(q) + 120)) != NULL) {
        sprintf(params, "{\"expression\":%s,\"awaitPromise\":true,\"returnByValue\":true,\"userGesture\":true}", q);
        m = br_call(b, "Runtime.evaluate", params);
        if (m && !strstr(m, "\"exceptionDetails\"") && br_string(m, "value", out, cap)) rc = 0;
        else printf("    the page: %.500s\n", m ? m : "gone");
    }
    free(m); free(params); free(q); free(e);
    return rc;
}

/* What the page has before any script of its own: the time, held at the run's,
 * and the client's line to here (harness.web.c). A command is answered in turn;
 * when the client stops -- its code threw, or it could not load -- every command
 * out, and any after, fails with why. */
static const char BR_PAGE[] =
    "(() => { const wall = %llu, D = Date;"
    " globalThis.Date = class extends D { constructor(...a) { if (a.length) super(...a); else super(wall); } static now() { return wall; } };"
    " const out = []; let why = null;"
    " const h = globalThis.ocHarness = { wall, todo: [], wake: null,"
    "  done(line) { out.shift()[0](line); },"
    "  cmd(line) { return why ? Promise.reject(new Error(why)) : new Promise((ok, no) => { out.push([ok, no]); h.todo.push(line);"
    "   if (h.wake) { const w = h.wake; h.wake = null; w(); } }); } };"
    " const stop = (m) => { if (!why) { why = '" BR_STOPPED "' + m; console.error(why); } for (const o of out.splice(0)) o[1](new Error(why)); };"
    " addEventListener('error', (e) => { if (e.error) stop(e.message); });"
    " addEventListener('unhandledrejection', (e) => { if (e.reason instanceof WebAssembly.RuntimeError) stop(e.reason); });"
    " document.addEventListener('DOMContentLoaded', () => { const l = document.getElementById('load');"
    "  if (l) new MutationObserver(() => { if (l.classList.contains('failed')) stop(l.innerText); }).observe(l, { attributes: true }); }); })();";

/* One command to the client, answered: 0, or -1. */
static inline int br_cmd(browser *b, const char *line) {
    char v[300], *q = br_json(line), *js = q ? malloc(strlen(q) + 40) : NULL;
    int rc = -1;
    if (js) {
        sprintf(js, "ocHarness.cmd(%s)", q);
        if (oc_ui_trace) fprintf(oc_ui_trace, "browser> %s\n", line);
        if (br_eval(b, js, v, sizeof v) == 0 && strstr(v, "\"ok\":true")) rc = 0;
        if (oc_ui_trace) fprintf(oc_ui_trace, "browser< %s\n", rc == 0 ? v : "failed");
    }
    free(js); free(q);
    return rc;
}
/* Until all the client has under way is done and drawn, its transfers with it. */
static inline int br_sync(browser *b) { return br_cmd(b, "{\"cmd\":\"sync\",\"transfers\":1}"); }

/* The client's clock on by `ms`, and what fell due done. */
static inline int br_clock(browser *b, unsigned ms) {
    char line[64];
    snprintf(line, sizeof line, "{\"cmd\":\"clock\",\"advance_ms\":%u}", ms);
    return br_cmd(b, line) == 0 ? br_sync(b) : -1;
}

/* Whether `cond`, a JavaScript expression, is true of the page now. */
static inline int br_is(browser *b, const char *cond) {
    size_t n = strlen(cond) + 20;
    char *js = malloc(n), v[8] = "";
    if (!js) return 0;
    snprintf(js, n, "(%s) ? 1 : 0", cond);
    if (oc_ui_trace) fprintf(oc_ui_trace, "browser: %s\n", cond);
    int yes = br_eval(b, js, v, sizeof v) == 0 && v[0] == '1';
    free(js);
    return yes;
}

/* What the page does by itself -- the browser's sound going by, a request's
 * answer shown -- as the change to the document that says so: 1 once `cond` is
 * true under `root`, or 0 when the page is gone. */
static inline int br_event(browser *b, const char *root, const char *cond) {
    size_t n = strlen(cond) + strlen(root) + 400;
    char *js = malloc(n), v[8] = "";
    if (!js) return 0;
    snprintf(js, n, "new Promise((done) => { const w = %s; let on; const look = () => { if (!(%s)) return; if (on) on.disconnect(); done(1); }; "
                    "on = new MutationObserver(look); on.observe(w, { subtree: true, childList: true, attributes: true, characterData: true }); look(); })", root, cond);
    if (oc_ui_trace) fprintf(oc_ui_trace, "browser: event %s\n", cond);
    int seen = br_eval(b, js, v, sizeof v) == 0 && v[0] == '1';
    free(js);
    return seen;
}

/* The page sent to `url`, and one reloaded, not waited for (br_arrived). */
static inline int br_go(browser *b, const char *url) {
    char p[300];
    snprintf(p, sizeof p, "{\"url\":\"%s\"}", url);
    b->loaded = b->stopped = 0; b->at[0] = '\0';
    char *m = br_call(b, "Page.navigate", p);
    int went = m && !strstr(m, "\"errorText\"");
    free(m);
    return went ? 0 : -1;
}
static inline int br_reload(browser *b) {
    b->loaded = b->stopped = 0; b->at[0] = '\0';
    char *m = br_call(b, "Page.reload", "{}");
    free(m);
    return m ? 0 : -1;
}
/* Until a page whose address holds `where` has loaded, those it goes through
 * on the way passed by: 1, or 0 when the page is gone. */
static inline int br_arrived(browser *b, const char *where) {
    if (oc_ui_trace) fprintf(oc_ui_trace, "browser: arrive %s\n", where);
    while (!b->crashed && !b->stopped && !(b->loaded && strstr(b->at, where))) {
        char *m = br_next(b);
        if (!m) return 0;
        br_heard(b, m);
        free(m);
    }
    return !b->crashed && !b->stopped;
}
/* The client told to settle where, knowing nobody, it sends the page to sign
 * in: the page there, 1. The command goes with the page that is left, so its
 * answer is not waited for; what the client shows if it stays is said on the
 * page's console. */
static inline int br_leaves(browser *b) {
    char v[8];
    return br_eval(b, "(ocHarness.cmd('{\"cmd\":\"sync\"}').then(() => console.log('settled: ' + [...document.querySelectorAll('#oc-a11y [data-aid]')]"
                      ".map((e) => e.getAttribute('aria-label')).join(' | ')), () => 0), 1)", v, sizeof v) == 0 && br_arrived(b, "/signin");
}

/* A control the client drew, by its id; with `name`, one of that name. */
static inline int br_has(browser *b, const char *aid, const char *name) {
    char js[700];
    snprintf(js, sizeof js, "[...document.querySelectorAll('#oc-a11y [data-aid=\"%s\"]')].some((e) => !'%s' || e.getAttribute('aria-label') === '%s')",
             aid, name ? name : "", name ? name : "");
    return br_sync(b) == 0 && br_is(b, js);
}
static inline int br_gone(browser *b, const char *aid) {
    char js[300];
    snprintf(js, sizeof js, "document.querySelector('#oc-a11y') && !document.querySelector('#oc-a11y [data-aid=\"%s\"]')", aid);
    return br_sync(b) == 0 && br_is(b, js);
}

/* Where the element that the expression `el` is, or that `css` finds, is in the window: 0, or -1. */
static inline int br_rect_of(browser *b, const char *el, double r[4]) {
    char js[600], v[160];
    snprintf(js, sizeof js, "(() => { const r = (%s).getBoundingClientRect(); return [r.left, r.top, r.width, r.height].join(' '); })()", el);
    return br_eval(b, js, v, sizeof v) == 0 && sscanf(v, "%lf %lf %lf %lf", &r[0], &r[1], &r[2], &r[3]) == 4 && r[2] > 0 && r[3] > 0 ? 0 : -1;
}

static inline int br_rect(browser *b, const char *css, double r[4]) {
    char el[300];
    snprintf(el, sizeof el, "document.querySelector('%s')", css);
    return br_rect_of(b, el, r);
}

/* The mouse, pressed and let go in the middle of that element. */
static inline int br_press_of(browser *b, const char *el) {
    static const char *const STEP[] = { "mouseMoved\",\"button\":\"none", "mousePressed\",\"button\":\"left", "mouseReleased\",\"button\":\"left" };
    double r[4];
    if (br_rect_of(b, el, r) != 0) return -1;
    for (int i = 0; i < 3; i++) {
        char p[200];
        snprintf(p, sizeof p, "{\"type\":\"%s\",\"clickCount\":%d,\"x\":%.1f,\"y\":%.1f}", STEP[i], i ? 1 : 0, r[0] + r[2] / 2, r[1] + r[3] / 2);
        char *m = br_call(b, "Input.dispatchMouseEvent", p);
        if (!m) return -1;
        free(m);
    }
    return 0;
}
static inline int br_press(browser *b, const char *css) {
    char el[300];
    snprintf(el, sizeof el, "document.querySelector('%s')", css);
    return br_press_of(b, el);
}
/* The control `aid` pressed, and what the press set going done. The client takes
 * the browser's mouse only with a command, so a press alone would wait for one. */
static inline int br_click(browser *b, const char *aid) {
    char css[200];
    snprintf(css, sizeof css, "#oc-a11y [data-aid=\"%s\"]", aid);
    return br_has(b, aid, NULL) && br_press(b, css) == 0 ? br_sync(b) : -1;
}

/* A key with no text, by its name and its virtual code ("PageDown", 34). */
static inline int br_key(browser *b, const char *key, int vk) {
    static const char *const STEP[] = { "rawKeyDown", "keyUp" };
    for (int i = 0; i < 2; i++) {
        char p[200];
        snprintf(p, sizeof p, "{\"type\":\"%s\",\"key\":\"%s\",\"code\":\"%s\",\"windowsVirtualKeyCode\":%d}", STEP[i], key, key, vk);
        char *m = br_call(b, "Input.dispatchKeyEvent", p);
        if (!m) return -1;
        free(m);
    }
    return 0;
}

/* `text` typed into the page's field `css`. */
static inline int br_type(browser *b, const char *css, const char *text) {
    char js[200], v[8], p[300];
    snprintf(js, sizeof js, "(document.querySelector('%s').focus(), 1)", css);
    if (br_eval(b, js, v, sizeof v) != 0) return -1;
    snprintf(p, sizeof p, "{\"text\":\"%s\"}", text);
    char *m = br_call(b, "Input.insertText", p);
    free(m);
    return m ? 0 : -1;
}

/* What the window shows of the control `aid`, left as build/ui-out/<name>.png
 * to look at: its pixels (heap, RGBA), or NULL. */
static inline uint8_t *br_shot(browser *b, const char *aid, const char *name, int *w, int *h) {
    char css[200], p[300], path[300];
    double r[4];
    snprintf(css, sizeof css, "#oc-a11y [data-aid=\"%s\"]", aid);
    if (br_rect(b, css, r) != 0) return NULL;
    snprintf(p, sizeof p, "{\"format\":\"png\",\"clip\":{\"x\":%.0f,\"y\":%.0f,\"width\":%.0f,\"height\":%.0f,\"scale\":1}}", r[0], r[1], r[2], r[3]);
    char *m = br_call(b, "Page.captureScreenshot", p), *d = m ? strstr(m, "\"data\":\"") : NULL;
    uint8_t *px = NULL, *png = NULL;
    size_t n = 0;
    if (d) {
        d += 8;
        size_t l = strcspn(d, "\"");
        png = malloc(l);
        if (png && mbedtls_base64_decode(png, l, &n, (const unsigned char *)d, l) != 0) n = 0;
    }
    mkdir("build/ui-out", 0755);
    snprintf(path, sizeof path, "build/ui-out/%s.png", name);
    FILE *f = n ? fopen(path, "wb") : NULL;
    if (f) {
        size_t put = fwrite(png, 1, n, f);
        if (fclose(f) == 0 && put == n) px = png_read(path, w, h);
    }
    free(png); free(m);
    return px;
}

static inline void br_close(browser *b) {
    if (!b) return;
    if (b->to >= 0) close(b->to);
    if (b->from >= 0) close(b->from);
    if (b->pid > 0) { kill(-b->pid, SIGKILL); waitpid(b->pid, NULL, 0); }
    if (b->dir[0]) oc_test_rmtree(b->dir);
    free(b->buf);
    free(b);
}

/* The browser, on an empty page of its own: NULL when there is none here, said. */
static inline browser *br_open(void) {
    static const char *const NAME[] = { "google-chrome", "google-chrome-stable", "chromium", "chromium-browser" };
    browser *b = calloc(1, sizeof *b);
    int in[2] = { -1, -1 }, out[2] = { -1, -1 };
    if (!b) return NULL;
    b->to = b->from = -1;
    if (oc_test_mkdtemp("browser", b->dir, sizeof b->dir) != 0 || pipe2(in, O_CLOEXEC) != 0 || pipe2(out, O_CLOEXEC) != 0) { br_close(b); return NULL; }
    char prof[300], log[300], saved[300];
    snprintf(prof, sizeof prof, "--user-data-dir=%s/profile", b->dir);
    snprintf(log, sizeof log, "%s/browser.log", b->dir);
    snprintf(saved, sizeof saved, "%s/saved", b->dir);
    mkdir(saved, 0700);
    fflush(NULL);
    b->pid = fork();
    if (b->pid == 0) {
        setpgid(0, 0);
        /* Its ends as descriptors 3 and 4, moved clear of them first. */
        int r = fcntl(in[0], F_DUPFD, 10), w = fcntl(out[1], F_DUPFD, 10);
        if (r < 0 || w < 0 || dup2(r, 3) < 0 || dup2(w, 4) < 0) _exit(126);
        close(r); close(w);
        int lf = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600), nul = open("/dev/null", O_RDONLY);
        if (lf < 0 || nul < 0 || dup2(nul, 0) < 0 || dup2(lf, 1) < 0 || dup2(lf, 2) < 0) _exit(126);
        for (size_t i = 0; i < sizeof NAME / sizeof NAME[0]; i++)
            execlp(NAME[i], NAME[i], "--headless=new", "--remote-debugging-pipe", prof, "--no-first-run", "--no-default-browser-check",
                   "--disable-background-networking", "--disable-component-update", "--disable-sync", "--disable-dev-shm-usage",
                   "--ignore-certificate-errors",              /* the daemon's own, made for the run */
                   /* A microphone and a camera of its own, pretended, and nobody to ask. */
                   "--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream",
                   "--window-size=1120,820", "--lang=en-US", "about:blank", (char *)NULL);
        _exit(127);
    }
    if (b->pid > 0) setpgid(b->pid, b->pid);
    close(in[0]); close(out[1]);
    b->to = in[1]; b->from = out[0];
    void (*was)(int) = signal(SIGPIPE, SIG_IGN);               /* one that never started answers with an end of file */
    char *m = b->pid > 0 ? br_call(b, "Target.createTarget", "{\"url\":\"about:blank\",\"newWindow\":true,\"width\":1120,\"height\":820}") : NULL;
    signal(SIGPIPE, was);
    char target[80], p[500];
    int ok = br_string(m, "targetId", target, sizeof target);
    if (m && !ok) printf("    the browser answered %.300s\n", m);
    free(m);
    if (ok) {
        snprintf(p, sizeof p, "{\"behavior\":\"allow\",\"downloadPath\":\"%s\",\"eventsEnabled\":true}", saved);
        free(br_call(b, "Browser.setDownloadBehavior", p));
        snprintf(p, sizeof p, "{\"targetId\":\"%s\",\"flatten\":true}", target);
        m = br_call(b, "Target.attachToTarget", p);
        ok = br_string(m, "sessionId", b->session, sizeof b->session);
        free(m);
        static char page[sizeof BR_PAGE + 40];
        snprintf(page, sizeof page, BR_PAGE, (unsigned long long)UI_T0);
        char *q = br_json(page), *src = q ? malloc(strlen(q) + 40) : NULL;
        if (src) sprintf(src, "{\"source\":%s}", q);
        free(br_call(b, "Runtime.enable", "{}"));
        char *e1 = br_call(b, "Inspector.enable", "{}"), *e2 = br_call(b, "Page.enable", "{}"),
             *e3 = src ? br_call(b, "Page.addScriptToEvaluateOnNewDocument", src) : NULL;
        ok = ok && e1 && e2 && e3;
        free(e1); free(e2); free(e3); free(src); free(q);
    }
    if (ok) return b;
    size_t said_n = 0;
    char *said = read_file(log, &said_n);
    printf("    the browser did not start%s%.600s\n", said && *said ? ": " : " (is Chrome or Chromium installed?)", said ? said : "");
    free(said);
    br_close(b);
    return NULL;
}

/* The daemon's web client, signed in to as `user` on the daemon's own page: 0,
 * or -1. Nobody known, the client's first `sync` sends the page to sign in, so
 * that command has no answer: it is sent and not waited for. Back with the
 * token, one `sync` ends the sign-in and the next settles the workspace. */
static inline int br_signin(browser *b, ui_daemon *d, const char *user) {
    char url[80], pw[80];
    snprintf(url, sizeof url, "https://127.0.0.1:%d/app/", ui_daemon_port(d));
    if (br_go(b, url) != 0 || !br_arrived(b, "/app/")) return -1;
    if (!br_leaves(b)) return -1;
    snprintf(pw, sizeof pw, "pw-%s-harness", user);
    if (br_type(b, "#username", user) != 0 || br_type(b, "#password", pw) != 0) return -1;
    b->loaded = b->stopped = 0; b->at[0] = '\0';
    if (br_press(b, "form button[type=submit]") != 0 || !br_arrived(b, "/app/")) return -1;
    return br_sync(b) == 0 && br_sync(b) == 0 && br_is(b, "!document.getElementById('load') && !!document.querySelector('#oc-a11y [data-aid]')") ? 0 : -1;
}

/* CHECK for a step in the browser: failing, the controls it showed are said,
 * and the flow's later steps, which stand on this one, are left out. */
#define CHECK_PAGE(b, expr)                                                                         \
    do {                                                                                            \
        int ok_page_ = (expr);                                                                      \
        if (!ok_page_) br_said(b);                                                                  \
        CHECK(ok_page_);                                                                            \
        if (!ok_page_) goto done;                                                                   \
    } while (0)
static inline void br_said(browser *b) {
    static char all[6000];
    if (br_eval(b, "location.pathname + ': ' + [...document.querySelectorAll('#oc-a11y [data-aid]')].map((e) => '[' + e.dataset.aid + '] ' + e.getAttribute('aria-label')).join(' ') + ' | ' + document.body.innerText.slice(0, 400)", all, sizeof all) == 0)
        printf("    the page: %s\n", all);
}

/* Until `n` files have been saved, as the browser says when one has: 1, or 0
 * when it stopped one or has gone. */
static inline int br_saved(browser *b, int n) {
    if (oc_ui_trace) fprintf(oc_ui_trace, "browser: saved %d\n", n);
    while (b->saved < n && !b->unsaved && !b->crashed) {
        char *m = br_next(b);
        if (!m) return 0;
        br_heard(b, m);
        free(m);
    }
    return b->saved >= n;
}

#endif /* OC_NIGHTLY_BROWSER_H */
