/*
 * The nightly suite's driver (docs/details/TESTING.md, "The nightly suite"):
 * the harness build of the daemon in a process of its own, as a deployment
 * starts it, and the harness build of the graphical client in others, driven
 * over a local connection, one command and one frame at a time.
 *
 * Nothing here waits on a clock. The daemon is up when it says so (READY=1 on
 * NOTIFY_SOCKET); a client's step ends when its command is answered, and one
 * that needs the daemon ends on `ui_sync`, the daemon's barrier (SYNC). The
 * daemon's wall clock is held at the instant the run names
 * (OPENCHIME_HARNESS_WALL_MS), and each client's by `ui_clock_*`.
 *
 * Key frames are compared with baseline frames (`ui_check`): build/nightly-store/baseline/,
 * fetched by `make test-rc` from the bucket with their manifest,
 * build/nightly-store/baseline.manifest, for the commit (tools/nightly/baseline.sh),
 * each checked first against that manifest (`ui_baseline_ready`). `make test-baseline` captures new ones (`--baseline`).
 *
 * The clients always run headless. Every command sent to a client and its
 * answer go to build/ui-out/trace.log (`oc_ui_trace`), so a failure can be
 * read back without running again.
 */
#ifndef OC_TEST_UI_DRIVER_H
#define OC_TEST_UI_DRIVER_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Set by the runner (tests/nightly/main.c): 1 in a baseline run (`--baseline`),
 * and the trace every command and answer is written to, or NULL. */
extern int oc_ui_baseline;
extern FILE *oc_ui_trace;
#define UI_TRACE_FILE "build/ui-out/trace.log"

#define UI_DAEMON_BIN "build/harness/openchimed"
#define UI_CLIENT_BIN "build/harness/openchime-gui"
#define UI_BASELINE    "build/nightly-store/baseline"
#define UI_MANIFEST   "build/nightly-store/baseline.manifest"
#define UI_CHANGED    "build/ui-out/changed"
#define UI_MAX_BASELINE 8192

/* The instant every flow starts at (2026-01-01 12:00 UTC), and the four people
 * every daemon starts with: alice the owner, dave an admin, bob and carol
 * members, each with the password pw-<name>-harness. A flow that needs another
 * account makes it through the product. */
#define UI_T0    1767268800000ull
#define UI_USERS "alice:pw-alice-harness:owner,dave:pw-dave-harness:admin," \
                 "bob:pw-bob-harness:member,carol:pw-carol-harness:member"

/* The daemon: development mode, its users from `users` (name:password:role,
 * ...), both its clocks held, the wall clock at `wall_ms`, its data in a
 * directory of its own, its test hooks on. NULL when it did not say it was
 * serving. */
typedef struct ui_daemon ui_daemon;
static inline ui_daemon *ui_daemon_start(const char *users, uint64_t wall_ms);
/* The same with settings of the flow's own beside the driver's: `env` is
 * "NAME=VALUE" strings, NULL-ended (NULL for none); one the driver sets is
 * overridden by the flow's. */
static inline ui_daemon *ui_daemon_start_env(const char *users, uint64_t wall_ms, const char *const *env);
/* Started as an operator starts it: `env` alone (the driver adds only its data
 * directory, the readiness socket and the held clock, unless `env` names them)
 * and `argv` after the program's name (NULL-ended, NULL for none). Returns the
 * daemon whether or not it came up: ui_daemon_served says which, and one that
 * ended has its exit code in ui_daemon_exit_code. NULL only when it could not
 * be started at all. */
static inline ui_daemon *ui_daemon_run(const char *const *env, const char *const *argv);
static inline int        ui_daemon_served(const ui_daemon *d);
/* The exit code of a daemon that has ended (256 + signal for one killed), or
 * -1 while it runs. ui_daemon_end stops a running one (SIGTERM) and waits for
 * it, keeping its directory: its log and data stay readable. */
static inline int        ui_daemon_exit_code(const ui_daemon *d);
static inline int        ui_daemon_end(ui_daemon *d);
/* The daemon ended and started again over the same data directory, with
 * `env` (as ui_daemon_start_env's; NULL for the same as before). The same
 * handle; 0 when it is serving again. */
static inline int        ui_daemon_restart(ui_daemon *d, const char *const *env);
static inline int        ui_daemon_port(const ui_daemon *d);
static inline int        ui_daemon_health_port(const ui_daemon *d);
/* Its data directory, and its log (heap, NUL-terminated; NULL when unreadable). */
static inline const char *ui_daemon_data(const ui_daemon *d);
static inline char      *ui_daemon_log(const ui_daemon *d);
/* Whether the log has a line containing `text`. */
static inline int        ui_daemon_logged(const ui_daemon *d, const char *text);
/* Until it has: 1; or 0 when the daemon has ended without. */
static inline int        ui_daemon_until_logged(const ui_daemon *d, const char *text);
static inline void       ui_daemon_stop(ui_daemon *d);

/* What the daemon stored: `sql` run on a read-only connection to its database
 * (after a step that ended on its barrier, so what it did is written). Rows
 * one a line, columns separated by '|', into `out`. The number of rows, or -1
 * with the error in `out`. */
static inline int ui_db(ui_daemon *d, const char *sql, char *out, size_t cap);
/* The first column of the first row as a number, or -1. */
static inline long long ui_db_int(ui_daemon *d, const char *sql);

/* One HTTP request to the daemon's port, as an outside caller makes it (an
 * incoming webhook, the HTTP API, an MCP client, a browser on its pages): TLS
 * with the certificate pinned, `headers` (lines each ending "\r\n", or NULL)
 * beside the request's own. The status, or -1; the whole response in `resp`.
 * A "Content-Length:" line among `headers` is sent in place of the body's,
 * and no body: a route's limit is refused on the declared length. A "Host:"
 * line is sent in place of web.test. */
static inline int ui_http(ui_daemon *d, const char *method, const char *path, const char *headers,
                          const char *ctype, const char *body, char *resp, size_t cap);

/* The person's browser, as the driver plays it. ui_browse makes one request
 * to `url` (http, or https without checking the certificate, as a person who
 * accepted it would), `origin` as its Origin header when given: the status,
 * or -1, the whole answer in `resp`. ui_browser_link is the last link the
 * client asked the desktop to open (platform's "browser"), into `url`; 1 when
 * there is one. ui_browser_signin finishes a sign-in the client sent the
 * browser to: the page's form posted with `user` and `pass` and the
 * redirect it answers with followed back to the client; the last status. */
static inline int ui_browse(const char *method, const char *url, const char *origin, const char *ctype, const char *body,
                            char *resp, size_t cap);

/* Time. ui_daemon_clock moves both the daemon's clocks by `ms` (CLOCK_ADVANCE,
 * PROTOCOL.md §5.16s) and returns once what that brought due is done: 0, or
 * -1 when it was not answered. ui_advance moves the daemon and every client of
 * the flow together, `step` ms at a time (0: all at once): each step the
 * daemon first, then each client's clock and media clock. A flow's steps are
 * no longer than the shortest timer it is exercising. */
static inline int ui_daemon_clock(ui_daemon *d, uint64_t ms);

/* The settings a run chooses; a baseline frame belongs to them. */
typedef struct { int dpi, w, h; const char *tz; const char *theme; int textsize; const char *motion; int density; } ui_settings;
/* UI_DEFAULT, below: 96 DPI, 1120x820, UTC, dark, text size 1, motion "on" (as designed; "reduced", "system"), density 1 (cozy; 0 compact). */

/* A client: the harness build of the Linux graphical client, headless, its
 * clock held at `wall_ms`, its home a directory of its own. NULL when it did not start or did not present
 * its token. */
typedef struct ui_client ui_client;
static inline int ui_browser_link(ui_client *c, char *url, size_t cap);
static inline int ui_browser_signin(ui_client *c, const char *user, const char *pass, char *resp, size_t cap);
static inline ui_client *ui_client_start(const ui_settings *s, uint64_t wall_ms);
static inline ui_client *ui_client_start_tokens(const ui_settings *s, uint64_t wall_ms, const char *present, const char *expect);
static inline void       ui_client_stop(ui_client *c);
/* Whether a client that was refused has gone (its process ended). */
static inline int        ui_client_gone(ui_client *c);

/* One command. 0 when answered ok; `reply` (may be NULL) gets the line. */
static inline int ui_cmd(ui_client *c, const char *json, char *reply, size_t cap);
/* The frame number the last answer named. */
static inline uint64_t ui_frame(const ui_client *c);
static inline int ui_settings_apply(ui_client *c, const ui_settings *s);
static inline int ui_signin(ui_client *c, ui_daemon *d, const char *user, const char *pass);
static inline int ui_sync(ui_client *c);
static inline int ui_clock_advance(ui_client *c, uint64_t ms);
/* Its clock moved on to `ms` past its start, however far waits have moved it: a
 * screenshot after a wait of no fixed length is then of the same moment on every
 * run. -1 when it is past that already. */
static inline int ui_clock_upto(ui_client *c, uint64_t ms);
static inline int ui_click_id(ui_client *c, const char *id);
/* A click at a point of control `id`, `fx` and `fy` its fractions across and
 * down: the mouse at that point, not an invoke. */
static inline int ui_click_at(ui_client *c, const char *id, double fx, double fy);
static inline int ui_key(ui_client *c, const char *key, int ctrl, int shift);
/* The mouse wheel turned `dy` notches (negative: down the page) at x, y. */
static inline int ui_wheel(ui_client *c, int x, int y, int dy);
/* The pointer moved to x, y; the left button dragged from x, y to x2, y2; an
 * input method's text being composed, its caret at `start` ("" ends it). */
static inline int ui_move(ui_client *c, int x, int y);
static inline int ui_drag(ui_client *c, int x, int y, int x2, int y2);
static inline int ui_compose(ui_client *c, const char *s, int start);
/* The wheel turned sideways `dx` and down `dy` at x, y, with Shift held when `shift`. */
static inline int ui_wheel_ex(ui_client *c, int x, int y, int dx, int dy, int shift);
static inline int ui_text(ui_client *c, const char *s);
/* The accessibility tree as JSON (heap; the frame number left out), and the
 * last frame's pixels (heap RGBA). */
static inline char    *ui_tree(ui_client *c);
static inline uint8_t *ui_shot(ui_client *c, int *w, int *h);
/* Whether the tree names `id`, and its name in `name`. */
static inline int ui_tree_has(ui_client *c, const char *id, char *name, size_t cap);
/* Whether the client shows `text` anywhere in its tree. */
static inline int ui_shows(ui_client *c, const char *text);
/* `text` written in the composer and sent; done once the daemon has it and its
 * fan-out has reached `to` (may be NULL). 1 when every step was answered. */
static inline int ui_say(ui_client *from, ui_client *to, const char *text);

/* What the client asked of the desktop, its notification server and its
 * keyring (`platform`): heap JSON {"desktop":[...],"notify":[...],"secret":[...]};
 * ui_platform_clear forgets it after reading. ui_platform_set sets what the
 * desktop answers (platform.h's keys, and notify_act, notify_caps, keyring,
 * focus): 0 when the client took it. */
static inline char *ui_platform(ui_client *c);
static inline char *ui_platform_clear(ui_client *c);
static inline int   ui_platform_set(ui_client *c, const char *key, const char *value);
/* The files the file picker answers with next: each `names[i]` written with
 * `lens[i]` bytes of `bodies[i]` in a folder of the client's home, and the
 * picker set to answer them, in order. 0, or -1. */
static inline int   ui_files(ui_client *c, const char *const *names, const void *const *bodies, const size_t *lens, int n);
/* The client ended and started again in the same home, as a person reopens
 * the app: what it stored is there. The same handle; 0 when it is driven again. */
static inline int   ui_client_restart(ui_client *c, const ui_settings *s, uint64_t wall_ms);
/* Its home, where it keeps what it stores. */
static inline const char *ui_client_home(const ui_client *c);
/* A setting ("NAME=VALUE") its next start takes (ui_client_restart), beside the
 * ones it was started with; the same NAME given again replaces it. */
static inline void ui_client_setenv(ui_client *c, const char *kv);
/* Every client of a flow and its daemon moved by `ms`, `step` at a time. */
static inline int ui_advance(ui_daemon *d, ui_client *const *cs, int n, uint64_t ms, uint64_t step);

/* Whether the baseline are there to compare with: every file the manifest
 * names, with its hash, and nothing else. 0 ready; -1 not, saying why and
 * that a new baseline must be captured. In a baseline run, always 0: there is
 * nothing yet to check. */
static inline int ui_baseline_ready(void);
/* The run's mode: 1 for a baseline run (`--baseline`), which writes the baseline;
 * 0 for a normal one, which compares with them. */
static inline int ui_baseline(void);
/* Compare the tree and the frame with the baseline <test>/<step>, exactly.
 * In a baseline run, they are written instead. 0 equal (or written); -1 different,
 * saying which on stderr and leaving what was seen under build/ui-out/. */
static inline int ui_check(ui_client *c, const char *test, const char *step, const ui_settings *s);
/* The same where a flow ends: what anyone did last, another person, an app or the
 * daemon itself, has reached `c` first, so the frame is of the end and not of
 * how far it had got. */
static inline int ui_check_end(ui_client *c, const char *test, const char *step, const ui_settings *s);
/* A baseline run: write the manifest of the baseline written to
 * build/nightly-store/baseline.manifest, which make test-baseline uploads with
 * the frames, and print it. */
static inline void ui_baseline_print_manifest(void);
/* A baseline run's report: only the screenshots that are new and those that
 * differ from the ones saved before the run, a before and an after of each
 * changed one left under build/ui-out/changed/. Their number. */
static inline int ui_baseline_report(void);


/* ---- the implementation, inlined: a test folder holds no helper .c ---- */
#include "ocw/protocol.h"
#include "ocn/tls.h"
#include "testenv.h"
#include "testsignin.h"
#include "spng.h"
#include <sqlite3.h>
#include <mbedtls/sha256.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static inline void mkdirs(const char *path);

/* The address the clients and the daemon meet on: this machine's loopback. */
static inline const char *ui_host(void) { return "127.0.0.1"; }

static const ui_settings UI_DEFAULT = { 96, 1120, 820, "UTC", "dark", 1, "on", 1 };

/* ---- the daemon ------------------------------------------------------------ */

struct ui_daemon {
    pid_t   pid;
    int     port, hport;
    int     served;        /* it said it was serving */
    int     code;          /* its exit code once ended; -1 while it runs */
    uint8_t fp[OCN_TLS_FINGERPRINT_LEN];
    char    dir[256];
    char    users[32768];
    uint64_t wall_ms;
    int     own_env;       /* run by ui_daemon_run: only the flow's settings */
    char   *env[64];       /* the flow's settings, copied */
    int     nenv;
    char   *argv[16];
    int     nargv;
    void   *clock;         /* the connection its clock is moved over (ui_daemon_clock), while it runs */
};
static inline void ui_daemon_clock_close(ui_daemon *d);

/* A datagram socket at `path` for the daemon's readiness word: its descriptor, or -1. */
static inline int ui_notify_socket(const char *path) {
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a.sun_path) return -1;
    memcpy(a.sun_path, path, strlen(path));
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    return fd;
}

/* Until the daemon says it is serving: 1; or until it ends without saying so:
 * 0. Blocked on both at once, for as long as it takes, with no timer. */
static inline int ui_wait_ready(int nfd, pid_t pid) {
    int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
    int ready = 0;
    for (;;) {
        struct pollfd p[2] = { { nfd, POLLIN, 0 }, { pfd, POLLIN, 0 } };
        if (poll(p, pfd >= 0 ? 2 : 1, -1) < 0) { if (errno == EINTR) continue; break; }
        if (p[0].revents & POLLIN) {
            char msg[256];
            ssize_t n = recv(nfd, msg, sizeof msg - 1, 0);
            if (n > 0) { msg[n] = '\0'; if (strstr(msg, "READY=1")) { ready = 1; break; } }
            continue;
        }
        if (pfd >= 0 && p[1].revents) break;
    }
    if (pfd >= 0) close(pfd);
    return ready;
}

/* The certificate the daemon presents, as a client first meets it: its
 * fingerprint, which every connection after pins. */
static inline int ui_daemon_pin(ui_daemon *d) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)d->port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { if (fd >= 0) close(fd); return -1; }
    ocn_tls_client cli; ocn_tls_conn conn;
    if (ocn_tls_client_init_ex(&cli, NULL, NULL) != 0) { close(fd); return -1; }
    int rc = -1;
    if (ocn_tls_conn_init(&conn, &cli.conf, fd) == 0) {
        ocn_tls_status st;
        do st = ocn_tls_handshake(&conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
        if (st == OCN_TLS_OK && ocn_tls_peer_fingerprint(&conn, d->fp) == 0) rc = 0;
        ocn_tls_conn_free(&conn);
    }
    ocn_tls_client_free(&cli);
    close(fd);
    return rc;
}

/* Whether `env` sets `name` ("NAME=..."). */
static inline int ui_env_has(char *const *env, int n, const char *name) {
    size_t l = strlen(name);
    for (int i = 0; i < n; i++) if (!strncmp(env[i], name, l) && env[i][l] == '=') return 1;
    return 0;
}

/* The daemon's process over its directory: its settings, then a wait for its
 * word that it serves, or its end. */
static inline int ui_daemon_launch(ui_daemon *d) {
    char bin[1024];
    if (!oc_test_tree_path(UI_DAEMON_BIN, bin, sizeof bin) || access(bin, X_OK) != 0) {
        fprintf(stderr, "ui: no %s (make build builds it)\n", UI_DAEMON_BIN);
        return -1;
    }
    char data[400], notify[400], log[400], port_s[16], hport_s[16], wall_s[32], seed[32];
    snprintf(data, sizeof data, "%s/data", d->dir);
    snprintf(notify, sizeof notify, "%s/notify", d->dir);
    snprintf(log, sizeof log, "%s/daemon.log", d->dir);
    mkdir(data, 0700);
    unlink(notify);
    if (!d->port) d->port = oc_test_free_port();
    if (!d->hport) d->hport = oc_test_free_port();
    snprintf(port_s, sizeof port_s, "%d", d->port);
    snprintf(hport_s, sizeof hport_s, "%d", d->hport);
    snprintf(wall_s, sizeof wall_s, "%llu", (unsigned long long)d->wall_ms);
    snprintf(seed, sizeof seed, "daemon %d", ++oc_test_starts);   /* each start its own: nothing stored is drawn again */
    int nfd = ui_notify_socket(notify);
    if (nfd < 0) return -1;
    d->served = 0;
    d->code = -1;
    d->pid = fork();
    if (d->pid == 0) {
        if (d->own_env) {
            /* As an operator starts it: their settings alone, in an
             * environment of their own; the driver's only where they are
             * the run's (where it keeps its data, its readiness word, the
             * held clock). */
            clearenv();
            setenv("PATH", "/usr/bin:/bin", 1);
            setenv("NOTIFY_SOCKET", notify, 1);
            if (!ui_env_has(d->env, d->nenv, "OPENCHIME_DATA_DIR")) setenv("OPENCHIME_DATA_DIR", data, 1);
            if (!ui_env_has(d->env, d->nenv, "OPENCHIME_HARNESS_WALL_MS")) setenv("OPENCHIME_HARNESS_WALL_MS", wall_s, 1);
            setenv("OPENCHIME_HARNESS_SEED", seed, 1);
        } else {
            setenv("NOTIFY_SOCKET", notify, 1);
            setenv("OPENCHIME_DATA_DIR", data, 1);
            setenv("OPENCHIME_PORT", port_s, 1);
            setenv("OPENCHIME_HEALTH_PORT", hport_s, 1);
            setenv("OPENCHIME_MODE", "development", 1);
            setenv("OPENCHIME_DEV_LOOPBACK", "on", 1);
            if (d->users[0]) setenv("OPENCHIME_DEV_USERS", d->users, 1);
            setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);             /* SYNC and CLOCK_ADVANCE */
            setenv("OPENCHIME_HARNESS_WALL_MS", wall_s, 1);
            setenv("OPENCHIME_HARNESS_SEED", seed, 1);
            setenv("OPENCHIME_HEAVY_MEMORY_MB", "4096", 1);          /* not a share of this machine's */
            /* Named, so the screen does not show the address the run meets on. */
            setenv("OPENCHIME_WORKSPACE_NAME", "Harness", 1);
        }
        for (int i = 0; i < d->nenv; i++) putenv(d->env[i]);
        if (!freopen(log, "a", stdout) || !freopen(log, "a", stderr)) _exit(126);
        char *argv[18] = { bin };
        for (int i = 0; i < d->nargv; i++) argv[i + 1] = d->argv[i];
        execv(bin, argv);
        _exit(127);
    }
    int ready = d->pid > 0 && ui_wait_ready(nfd, d->pid);
    close(nfd);
    if (!ready) {
        int st = 0;
        if (d->pid > 0 && waitpid(d->pid, &st, 0) == d->pid)
            d->code = WIFEXITED(st) ? WEXITSTATUS(st) : 256 + WTERMSIG(st);
        d->pid = 0;
        return 1;
    }
    d->served = 1;
    /* An operator's own ports, where the flow set them: they are the ones to meet. */
    for (int i = 0; i < d->nenv; i++) {
        if (!strncmp(d->env[i], "OPENCHIME_PORT=", 15)) d->port = atoi(d->env[i] + 15);
        if (!strncmp(d->env[i], "OPENCHIME_HEALTH_PORT=", 22)) d->hport = atoi(d->env[i] + 22);
    }
    if (ui_daemon_pin(d) != 0) memset(d->fp, 0, sizeof d->fp);
    return 0;
}

static inline void ui_daemon_set_env(ui_daemon *d, const char *const *env) {
    for (int i = 0; i < d->nenv; i++) free(d->env[i]);
    d->nenv = 0;
    for (int i = 0; env && env[i] && d->nenv < 63; i++) d->env[d->nenv++] = strdup(env[i]);
}

static inline ui_daemon *ui_daemon_start_env(const char *users, uint64_t wall_ms, const char *const *env) {
    ui_daemon *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->code = -1;
    if (oc_test_mkdtemp("ui-daemon", d->dir, sizeof d->dir) != 0) { free(d); return NULL; }
    snprintf(d->users, sizeof d->users, "%s", users ? users : "");
    d->wall_ms = wall_ms;
    ui_daemon_set_env(d, env);
    int rc = ui_daemon_launch(d);
    if (rc != 0) {
        /* What it said last: the reason, whether a refusal a flow meant or a fault. */
        char lp[600], line[512], last[2][512] = { "", "" };
        snprintf(lp, sizeof lp, "%s/daemon.log", d->dir);
        FILE *lf = fopen(lp, "r");
        while (lf && fgets(line, sizeof line, lf)) { memcpy(last[0], last[1], sizeof last[0]); snprintf(last[1], sizeof last[1], "%s", line); }
        if (lf) fclose(lf);
        fprintf(stderr, "ui: the daemon did not start: %s%s", last[0], last[1]);
        d->dir[0] = '\0';                      /* kept, for its log */
        ui_daemon_stop(d);
        return NULL;
    }
    if (d->fp[0] == 0 && d->fp[1] == 0 && d->fp[2] == 0) { fprintf(stderr, "ui: no certificate from the daemon\n"); }
    return d;
}

static inline ui_daemon *ui_daemon_start(const char *users, uint64_t wall_ms) {
    return ui_daemon_start_env(users, wall_ms, NULL);
}

static inline ui_daemon *ui_daemon_run(const char *const *env, const char *const *argv) {
    ui_daemon *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->code = -1;
    d->own_env = 1;
    d->wall_ms = UI_T0;
    if (oc_test_mkdtemp("ui-daemon", d->dir, sizeof d->dir) != 0) { free(d); return NULL; }
    ui_daemon_set_env(d, env);
    for (int i = 0; argv && argv[i] && d->nargv < 15; i++) d->argv[d->nargv++] = strdup(argv[i]);
    if (ui_daemon_launch(d) < 0) { ui_daemon_stop(d); return NULL; }
    return d;
}

static inline int ui_daemon_served(const ui_daemon *d) { return d && d->served; }
static inline int ui_daemon_exit_code(const ui_daemon *d) { return d ? d->code : -1; }

/* Until the daemon has ended by itself, however long it takes. */
static inline void ui_daemon_wait(ui_daemon *d) {
    if (!d || d->pid <= 0) return;
    int st = 0;
    while (waitpid(d->pid, &st, 0) < 0 && errno == EINTR) {}
    d->code = WIFEXITED(st) ? WEXITSTATUS(st) : 256 + WTERMSIG(st);
    d->pid = 0;
}

static inline int ui_daemon_end(ui_daemon *d) {
    if (!d) return -1;
    ui_daemon_clock_close(d);
    if (d->pid > 0) {
        int st = 0;
        kill(d->pid, SIGTERM);
        if (waitpid(d->pid, &st, 0) == d->pid) d->code = WIFEXITED(st) ? WEXITSTATUS(st) : 256 + WTERMSIG(st);
        d->pid = 0;
    }
    d->served = 0;
    return d->code;
}

static inline int ui_daemon_restart(ui_daemon *d, const char *const *env) {
    if (!d) return -1;
    ui_daemon_end(d);
    if (env) ui_daemon_set_env(d, env);
    return ui_daemon_launch(d) == 0 ? 0 : -1;
}

static inline int ui_daemon_port(const ui_daemon *d) { return d ? d->port : 0; }
static inline int ui_daemon_health_port(const ui_daemon *d) { return d ? d->hport : 0; }

static inline const char *ui_daemon_data(const ui_daemon *d) {
    static char path[400];
    snprintf(path, sizeof path, "%s/data", d ? d->dir : "");
    return path;
}

static inline char *read_file(const char *path, size_t *n);

static inline char *ui_daemon_log(const ui_daemon *d) {
    char path[400];
    size_t n = 0;
    snprintf(path, sizeof path, "%s/daemon.log", d ? d->dir : "");
    return read_file(path, &n);
}

static inline int ui_daemon_logged(const ui_daemon *d, const char *text) {
    char *l = ui_daemon_log(d);
    int has = l && strstr(l, text) != NULL;
    free(l);
    return has;
}

static inline int ui_daemon_until_logged(const ui_daemon *d, const char *text) {
    char path[400];
    snprintf(path, sizeof path, "%s/daemon.log", d ? d->dir : "");
    int in = inotify_init1(IN_CLOEXEC), has = 0;
    int pfd = d && d->pid > 0 ? (int)syscall(SYS_pidfd_open, d->pid, 0) : -1;
    if (in >= 0 && pfd >= 0 && inotify_add_watch(in, path, IN_MODIFY) >= 0)
        while (!(has = ui_daemon_logged(d, text))) {
            struct pollfd p[2] = { { in, POLLIN, 0 }, { pfd, POLLIN, 0 } };
            char ev[4096];
            if (poll(p, 2, -1) < 0) continue;                 /* a signal: look again */
            if (p[0].revents & POLLIN) { if (read(in, ev, sizeof ev) < 0) break; continue; }
            if (p[1].revents) { has = ui_daemon_logged(d, text); break; }
        }
    if (in >= 0) close(in);
    if (pfd >= 0) close(pfd);
    return has;
}

static inline void ui_daemon_stop(ui_daemon *d) {
    if (!d) return;
    ui_daemon_clock_close(d);
    if (d->pid > 0) { kill(d->pid, SIGTERM); waitpid(d->pid, NULL, 0); }
    if (d->dir[0]) oc_test_rmtree(d->dir);
    for (int i = 0; i < d->nenv; i++) free(d->env[i]);
    for (int i = 0; i < d->nargv; i++) free(d->argv[i]);
    free(d);
}

/* ---- what the daemon stored --------------------------------------------------- */

/* The daemon is writing: the reader steps aside and asks again, for as long as it takes. */
static inline int ui_db_busy(void *arg, int asked) { (void)arg; (void)asked; sched_yield(); return 1; }

static inline int ui_db(ui_daemon *d, const char *sql, char *out, size_t cap) {
    char path[400];
    snprintf(path, sizeof path, "%s/data/openchime.db", d ? d->dir : "");
    sqlite3 *db = NULL;
    if (cap) out[0] = '\0';
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (cap) snprintf(out, cap, "%s", db ? sqlite3_errmsg(db) : "cannot open");
        sqlite3_close(db);
        return -1;
    }
    sqlite3_busy_handler(db, ui_db_busy, NULL);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        if (cap) snprintf(out, cap, "%s", sqlite3_errmsg(db));
        sqlite3_close(db);
        return -1;
    }
    int rows = 0, rc;
    size_t o = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        int nc = sqlite3_column_count(st);
        for (int i = 0; i < nc; i++) {
            const unsigned char *t = sqlite3_column_text(st, i);
            int w = snprintf(out + o, cap > o ? cap - o : 0, "%s%s", i ? "|" : "", t ? (const char *)t : "");
            if (w > 0) o += (size_t)w;
        }
        int w = snprintf(out + o, cap > o ? cap - o : 0, "\n");
        if (w > 0) o += (size_t)w;
        rows++;
    }
    if (rc != SQLITE_DONE) { rows = -1; if (cap) snprintf(out, cap, "%s", sqlite3_errmsg(db)); }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return rows;
}

static inline long long ui_db_int(ui_daemon *d, const char *sql) {
    char out[64];
    if (ui_db(d, sql, out, sizeof out) < 1) return -1;
    return strtoll(out, NULL, 10);
}

static inline int ui_http(ui_daemon *d, const char *method, const char *path, const char *headers,
                          const char *ctype, const char *body, char *resp, size_t cap) {
    if (cap) resp[0] = '\0';
    int fd = d ? dial(ui_host(), d->port) : -1;
    if (fd < 0) return -1;
    ocn_tls_client cli; ocn_tls_conn conn;
    int rc = -1;
    static const char *HTTP_ALPN[] = { OCW_ALPN_HTTP11, NULL };
    if (ocn_tls_client_init_ex(&cli, d->fp, HTTP_ALPN) != 0) { close(fd); return -1; }
    if (ocn_tls_conn_init(&conn, &cli.conf, fd) != 0) { ocn_tls_client_free(&cli); close(fd); return -1; }
    ocn_tls_status st;
    do st = ocn_tls_handshake(&conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
    if (st == OCN_TLS_OK) {
        size_t bl = body ? strlen(body) : 0, rcap = bl + strlen(path) + 4096 + (headers ? strlen(headers) : 0);
        char *req = malloc(rcap), cb[160] = "";
        if (ctype) snprintf(cb, sizeof cb, "Content-Type: %s\r\n", ctype);
        /* A Content-Length among `headers` is sent as given, with no body: a
         * limit refused on the declared length, before any body is read. */
        int declared = headers && strstr(headers, "Content-Length:") != NULL;
        char cl[48] = "";
        if (!declared) snprintf(cl, sizeof cl, "Content-Length: %zu\r\n", bl);
        int own_host = headers && strstr(headers, "Host:") != NULL;   /* a Host among `headers` replaces web.test */
        int n = req ? snprintf(req, rcap, "%s %s HTTP/1.1\r\n%s%s%s%s"
                               "Connection: close\r\n\r\n%s", method, path, own_host ? "" : "Host: web.test\r\n", headers ? headers : "", cb, cl,
                               declared || !body ? "" : body) : -1;
        size_t sent = 0;
        int ok = n > 0 && (size_t)n < rcap;
        /* A server may answer -- and stop reading -- before the whole request
         * is sent (a head or body over its limit): the answer is still read,
         * as a browser reads it. */
        while (ok && sent < (size_t)n) {
            size_t w = 0;
            ocn_tls_status ws = ocn_tls_write(&conn, req + sent, (size_t)n - sent, &w);
            sent += w;
            if (ws == OCN_TLS_WANT_READ || ws == OCN_TLS_WANT_WRITE) continue;
            if (ws != OCN_TLS_OK) break;
        }
        free(req);
        size_t total = 0;
        while (ok && total + 1 < cap) {
            size_t k = 0;
            st = ocn_tls_read(&conn, (uint8_t *)resp + total, cap - 1 - total, &k);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (k == 0) break;
            total += k;
            if (st != OCN_TLS_OK) break;
        }
        if (cap) resp[total] = '\0';
        if (ok && strncmp(resp, "HTTP/1.1 ", 9) == 0) rc = atoi(resp + 9);
    }
    ocn_tls_conn_free(&conn);
    ocn_tls_client_free(&cli);
    close(fd);
    return rc;
}

/* A connection to the daemon and the bytes a flow puts on it: over TLS to its
 * port (ALPN http/1.1, its certificate pinned) when `tls`, else in plain text
 * to its health port. For what ui_http will not send: malformed heads,
 * smuggling attempts, a request left unfinished. */
typedef struct {
    int fd, tls;
    ocn_tls_client cli;
    ocn_tls_conn conn;
    char early[4096];       /* what ui_raw_answered took in, given back by ui_raw_read */
    size_t n_early;
} ui_raw_conn;

static inline void ui_raw_close(ui_raw_conn *h) {
    if (h->fd < 0) return;
    if (h->tls) { ocn_tls_conn_free(&h->conn); ocn_tls_client_free(&h->cli); }
    close(h->fd);
    h->fd = -1;
}

/* 0 once connected, the handshake done; -1. */
static inline int ui_raw_open(ui_raw_conn *h, ui_daemon *d, int tls) {
    static const char *HTTP_ALPN[] = { OCW_ALPN_HTTP11, NULL };
    memset(h, 0, sizeof *h);
    int port = d ? (tls ? d->port : d->hport) : 0;
    h->fd = port ? dial(ui_host(), port) : -1;
    if (h->fd < 0) return -1;
    if (!tls) return 0;
    if (ocn_tls_client_init_ex(&h->cli, d->fp, HTTP_ALPN) != 0) { close(h->fd); h->fd = -1; return -1; }
    if (ocn_tls_conn_init(&h->conn, &h->cli.conf, h->fd) != 0) { ocn_tls_client_free(&h->cli); close(h->fd); h->fd = -1; return -1; }
    h->tls = 1;
    ocn_tls_status st;
    do st = ocn_tls_handshake(&h->conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
    if (st == OCN_TLS_OK) return 0;
    ui_raw_close(h);
    return -1;
}

/* Exactly `len` bytes: 0, or -1 when the daemon closed on them. */
static inline int ui_raw_send(ui_raw_conn *h, const char *req, size_t len) {
    for (size_t sent = 0; sent < len;) {
        if (!h->tls) {
            ssize_t w = send(h->fd, req + sent, len - sent, MSG_NOSIGNAL);
            if (w <= 0) return -1;
            sent += (size_t)w;
            continue;
        }
        size_t w = 0;
        ocn_tls_status st = ocn_tls_write(&h->conn, req + sent, len - sent, &w);
        sent += w;
        if (st != OCN_TLS_OK && st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) return -1;
    }
    return 0;
}

/* Whether any of the answer is here now, without waiting for it. */
static inline int ui_raw_answered(ui_raw_conn *h) {
    if (h->n_early) return 1;
    int fl = fcntl(h->fd, F_GETFL);
    fcntl(h->fd, F_SETFL, fl | O_NONBLOCK);
    size_t k = 0;
    if (h->tls) (void)ocn_tls_read(&h->conn, (uint8_t *)h->early, sizeof h->early, &k);
    else { ssize_t r = recv(h->fd, h->early, sizeof h->early, 0); k = r > 0 ? (size_t)r : 0; }
    fcntl(h->fd, F_SETFL, fl);
    h->n_early = k;
    return k > 0;
}

/* The answer read until the daemon closes, into `resp`: the HTTP status, or 0
 * when it closed without one. */
static inline int ui_raw_read(ui_raw_conn *h, char *resp, size_t cap) {
    size_t total = h->n_early < cap - 1 ? h->n_early : cap - 1;
    memcpy(resp, h->early, total);
    while (total + 1 < cap) {
        size_t k = 0;
        ocn_tls_status st = OCN_TLS_OK;
        if (h->tls) st = ocn_tls_read(&h->conn, (uint8_t *)resp + total, cap - 1 - total, &k);
        else { ssize_t r = recv(h->fd, resp + total, cap - 1 - total, 0); k = r > 0 ? (size_t)r : 0; }
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        if (k == 0) break;
        total += k;
        if (st != OCN_TLS_OK) break;
    }
    resp[total] = '\0';
    return strncmp(resp, "HTTP/1.", 7) == 0 ? atoi(resp + 9) : 0;
}

/* The three at once: `len` bytes sent and the answer read into `resp`. The
 * HTTP status, 0 when it closed without one, -1 when it could not be reached. */
static inline int ui_raw(ui_daemon *d, int tls, const char *req, size_t len, char *resp, size_t cap) {
    ui_raw_conn h;
    resp[0] = '\0';
    if (ui_raw_open(&h, d, tls) != 0) return h.fd < 0 && !h.tls ? -1 : 0;
    ui_raw_send(&h, req, len);      /* refused half way, the daemon has answered */
    int st = ui_raw_read(&h, resp, cap);
    ui_raw_close(&h);
    return st;
}

/* ---- the person's browser ------------------------------------------------------- */

/* `url` split: TLS or not, host, port, and the path with its query. 0 or -1. */
static inline int ui_url_split(const char *url, int *tls, char *host, size_t hcap, int *port, char *path, size_t pcap) {
    const char *p = url;
    if (!strncmp(p, "https://", 8)) { *tls = 1; p += 8; *port = 443; }
    else if (!strncmp(p, "http://", 7)) { *tls = 0; p += 7; *port = 80; }
    else return -1;
    size_t hl = strcspn(p, ":/?");
    snprintf(host, hcap, "%.*s", (int)hl, p);
    p += hl;
    if (*p == ':') { *port = atoi(p + 1); p += strcspn(p, "/?"); }
    snprintf(path, pcap, "%s", *p ? p : "/");
    if (path[0] == '?') { memmove(path + 1, path, strlen(path) + 1); path[0] = '/'; }
    return 0;
}

/* The browser's own hosts file: a provider's real name (accounts.google.com)
 * answered on loopback at a stub's port. ui_browse dials nothing else off this
 * machine: a name neither mapped nor the run's own is refused. */
static struct { char host[128]; int port; } g_ui_hosts[16];
static inline void ui_browser_map(const char *host, int port) {
    for (int i = 0; i < 16; i++)
        if (!g_ui_hosts[i].host[0] || !strcmp(g_ui_hosts[i].host, host)) {
            snprintf(g_ui_hosts[i].host, sizeof g_ui_hosts[i].host, "%s", host);
            g_ui_hosts[i].port = port;
            return;
        }
}
static inline void ui_browser_unmap(void) { memset(g_ui_hosts, 0, sizeof g_ui_hosts); }

/* `ref` (a Location or a form's action) as a browser resolves it against the
 * page `base`: absolute as it is; "/path" on base's origin; anything else
 * beside base's path, "../" going up a level. */
static inline void ui_url_resolve(const char *base, const char *ref, char *out, size_t cap) {
    if (!strncmp(ref, "http://", 7) || !strncmp(ref, "https://", 8)) { snprintf(out, cap, "%s", ref); return; }
    const char *sch = strstr(base, "://");
    const char *host_end = sch ? strchr(sch + 3, '/') : NULL;
    size_t ol = host_end ? (size_t)(host_end - base) : strlen(base);
    if (ref[0] == '/') { snprintf(out, cap, "%.*s%s", (int)ol, base, ref); return; }
    char dir[4096];
    const char *path = base + ol;
    size_t pl = strcspn(path, "?#");
    snprintf(dir, sizeof dir, "%.*s", (int)pl, path);
    char *slash = strrchr(dir, '/');
    if (slash) slash[1] = '\0'; else snprintf(dir, sizeof dir, "/");
    while (!strncmp(ref, "../", 3)) {
        ref += 3;
        size_t dl = strlen(dir);
        if (dl > 1) { dir[dl - 1] = '\0'; char *up = strrchr(dir, '/'); if (up) up[1] = '\0'; }
    }
    if (!strncmp(ref, "./", 2)) ref += 2;
    snprintf(out, cap, "%.*s%s%s", (int)ol, base, dir, ref);
}

static inline int ui_browse(const char *method, const char *url, const char *origin, const char *ctype, const char *body,
                            char *resp, size_t cap) {
    int tls = 0, port = 0;
    char host[256], path[4096];
    if (cap) resp[0] = '\0';
    if (ui_url_split(url, &tls, host, sizeof host, &port, path, sizeof path) != 0) return -1;
    /* The machine's own names, and the run's (.test), are loopback: its hosts
     * file; a mapped name goes to its stub; nothing else is reached. */
    size_t hl = strlen(host);
    int local = !strcmp(host, "localhost") || !strcmp(host, "127.0.0.1") || (hl > 5 && !strcmp(host + hl - 5, ".test"));
    for (int i = 0; i < 16 && !local; i++)
        if (g_ui_hosts[i].host[0] && !strcmp(g_ui_hosts[i].host, host)) { local = 1; port = g_ui_hosts[i].port; }
    if (!local) { fprintf(stderr, "ui: the browser reaches nothing off this machine: %s\n", host); return -1; }
    int fd = dial("127.0.0.1", port);
    if (fd < 0) return -1;
    ocn_tls_client cli; ocn_tls_conn conn;
    int rc = -1, have = 0;
    static const char *HTTP_ALPN[] = { OCW_ALPN_HTTP11, NULL };
    if (tls) {
        if (ocn_tls_client_init_ex(&cli, NULL, HTTP_ALPN) != 0) { close(fd); return -1; }
        if (ocn_tls_conn_init(&conn, &cli.conf, fd) != 0) { ocn_tls_client_free(&cli); close(fd); return -1; }
        ocn_tls_status st;
        do st = ocn_tls_handshake(&conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
        if (st != OCN_TLS_OK) { ocn_tls_conn_free(&conn); ocn_tls_client_free(&cli); close(fd); return -1; }
        have = 1;
    }
    size_t bl = body ? strlen(body) : 0;
    size_t rcap = bl + strlen(path) + 1024;
    char *req = malloc(rcap), ob[400] = "", cb[160] = "";
    if (origin) snprintf(ob, sizeof ob, "Origin: %s\r\n", origin);
    if (ctype) snprintf(cb, sizeof cb, "Content-Type: %s\r\n", ctype);
    int n = req ? snprintf(req, rcap, "%s %s HTTP/1.1\r\nHost: %s:%d\r\n%s%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                           method, path, host, port, ob, cb, bl, body ? body : "") : -1;
    int ok = n > 0 && (size_t)n < rcap;
    for (size_t sent = 0; ok && sent < (size_t)n; ) {
        if (have) {
            size_t w = 0;
            if (ocn_tls_write(&conn, req + sent, (size_t)n - sent, &w) != OCN_TLS_OK) ok = 0;
            sent += w;
        } else {
            ssize_t w = send(fd, req + sent, (size_t)n - sent, MSG_NOSIGNAL);
            if (w <= 0) ok = 0; else sent += (size_t)w;
        }
    }
    free(req);
    size_t total = 0;
    while (ok && total + 1 < cap) {
        if (have) {
            size_t k = 0;
            ocn_tls_status st = ocn_tls_read(&conn, (uint8_t *)resp + total, cap - 1 - total, &k);
            if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
            if (k == 0) break;
            total += k;
            if (st != OCN_TLS_OK) break;
        } else {
            ssize_t k = recv(fd, resp + total, cap - 1 - total, 0);
            if (k <= 0) break;
            total += (size_t)k;
        }
    }
    if (cap) resp[total] = '\0';
    if (ok && !strncmp(resp, "HTTP/1.", 7)) rc = atoi(resp + 9);
    if (have) { ocn_tls_conn_free(&conn); ocn_tls_client_free(&cli); }
    close(fd);
    return rc;
}

static inline int ui_browser_link(ui_client *c, char *url, size_t cap) {
    char *pl = ui_platform(c);
    const char *last = NULL;
    for (const char *p = pl; p && (p = strstr(p, "\"what\":\"browser\",\"url\":\"")); p++) last = p + 24;
    int found = 0;
    if (last) {
        size_t o = 0;
        for (const char *q = last; *q && *q != '"' && o + 1 < cap; q++) {
            if (*q == '\\' && q[1]) q++;
            url[o++] = *q;
        }
        url[o] = '\0';
        found = 1;
    }
    free(pl);
    return found;
}

/* `name`'s value in a URL's query (or a Location), percent-encoded as sent. */
static inline int ui_query_raw(const char *url, const char *name, char *out, size_t cap) {
    const char *q = strchr(url, '?');
    size_t nl = strlen(name);
    while (q && *q) {
        q++;
        if (!strncmp(q, name, nl) && q[nl] == '=') {
            snprintf(out, cap, "%.*s", (int)strcspn(q + nl + 1, "&#\r\n \""), q + nl + 1);
            return 1;
        }
        q = strchr(q, '&');
    }
    return 0;
}

/* The header `name`'s value in a whole response. */
static inline int ui_resp_header(const char *resp, const char *name, char *out, size_t cap) {
    char k[96];
    snprintf(k, sizeof k, "\r\n%s: ", name);
    const char *p = strstr(resp, k);
    if (!p) return 0;
    p += strlen(k);
    snprintf(out, cap, "%.*s", (int)strcspn(p, "\r\n"), p);
    return 1;
}

static inline int ui_browser_signin(ui_client *c, const char *user, const char *pass, char *resp, size_t cap) {
    char url[4096], ru[2048] = "", nonce[256] = "", origin[512], form[6000], u[512], p[2048], loc[4096];
    if (!ui_browser_link(c, url, sizeof url)) { fprintf(stderr, "ui: browser sign-in: the app opened no link\n"); return -1; }
    int tls = 0, port = 0;
    char host[256], path[4096];
    if (ui_url_split(url, &tls, host, sizeof host, &port, path, sizeof path) != 0) {
        fprintf(stderr, "ui: browser sign-in: not a link: %.200s\n", url);
        return -1;
    }
    snprintf(origin, sizeof origin, "%s://%s:%d", tls ? "https" : "http", host, port);
    /* The page first, as a browser opens it; then its form. */
    int g = ui_browse("GET", url, NULL, NULL, NULL, resp, cap);
    if (g != 200) { fprintf(stderr, "ui: browser sign-in: GET %.120s answered %d\n", url, g); return -1; }
    ui_query_raw(url, "redirect_uri", ru, sizeof ru);
    ui_query_raw(url, "nonce", nonce, sizeof nonce);
    pct(user, u, sizeof u);
    pct(pass, p, sizeof p);
    snprintf(form, sizeof form, "redirect_uri=%s&nonce=%s&username=%s&password=%s", ru, nonce, u, p);
    /* Posted where the page's form says, or back to the page's own path: a
     * page reached through the app's tunnel lives under its secret prefix. */
    char post[4200], action[2048] = "";
    {
        const char *a = strstr(resp, "action=\"");
        if (a) snprintf(action, sizeof action, "%.*s", (int)strcspn(a + 8, "\""), a + 8);
    }
    if (action[0] == '/') snprintf(post, sizeof post, "%s%s", origin, action);
    else snprintf(post, sizeof post, "%s%.*s", origin, (int)strcspn(path, "?"), path);
    int st = ui_browse("POST", post, origin, FORM, form, resp, cap);
    if (st != 303 || !ui_resp_header(resp, "Location", loc, sizeof loc)) {
        fprintf(stderr, "ui: browser sign-in: POST %.120s answered %d\n", post, st);
        return st;
    }
    int back = ui_browse("GET", loc, NULL, NULL, NULL, resp, cap);
    if (back != 200) fprintf(stderr, "ui: browser sign-in: back to %.120s answered %d\n", loc, back);
    return back;
}

/* ---- the daemon's clock --------------------------------------------------------- */

/* A connection to the daemon's protocol port, as a client's starts: TLS with
 * the protocol's ALPN, the certificate pinned, HELLO answered by WELCOME. */
typedef struct {
    int            fd;
    ocn_tls_client cli;
    ocn_tls_conn   conn;
    int            have_cli, have_conn;
    uint8_t        buf[OCW_MAX_FRAME_SIZE];
    size_t         len;
    uint16_t       version;
} ui_wire;

static inline int ui_wire_write(ui_wire *w, const uint8_t *b, size_t n) {
    while (n) {
        size_t k = 0;
        ocn_tls_status st = ocn_tls_write(&w->conn, b, n, &k);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        if (st != OCN_TLS_OK) return -1;
        b += k; n -= k;
    }
    return 0;
}

/* The next whole frame into `frame` (its length), blocking; -1 when gone. */
static inline int ui_wire_frame(ui_wire *w, uint8_t *frame, size_t cap) {
    for (;;) {
        if (w->len >= 4) {
            uint32_t l = (uint32_t)w->buf[0] << 24 | (uint32_t)w->buf[1] << 16 | (uint32_t)w->buf[2] << 8 | w->buf[3];
            size_t total = 4u + l;
            if (total > sizeof w->buf || total > cap) return -1;
            if (w->len >= total) {
                memcpy(frame, w->buf, total);
                memmove(w->buf, w->buf + total, w->len - total);
                w->len -= total;
                return (int)total;
            }
        }
        size_t k = 0;
        ocn_tls_status st = ocn_tls_read(&w->conn, w->buf + w->len, sizeof w->buf - w->len, &k);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        if (st != OCN_TLS_OK || k == 0) return -1;
        w->len += k;
    }
}

static inline void ui_wire_close(ui_wire *w) {
    if (w->have_conn) ocn_tls_conn_free(&w->conn);
    if (w->have_cli) ocn_tls_client_free(&w->cli);
    if (w->fd >= 0) close(w->fd);
    w->fd = -1; w->have_conn = w->have_cli = 0;
}

/* The TLS connection alone, oc/1 by ALPN, before any frame: what a peer has
 * before its HELLO. `rcvbuf` > 0 sets the socket's receive buffer that small
 * (a peer that reads slowly fills it soon). 0 or -1. */
static inline int ui_wire_open_tls(ui_wire *w, const ui_daemon *d, int rcvbuf) {
    memset(w, 0, sizeof *w);
    w->fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (w->fd >= 0 && rcvbuf > 0) setsockopt(w->fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)d->port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (w->fd < 0 || connect(w->fd, (struct sockaddr *)&a, sizeof a) != 0) { ui_wire_close(w); return -1; }
    /* As the clients and the daemon set it: a frame leaves when it is written. */
    int one = 1;
    setsockopt(w->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    const char *alpn[] = { OCW_ALPN_PROTO, NULL };
    if (ocn_tls_client_init_ex(&w->cli, d->fp, alpn) != 0) { ui_wire_close(w); return -1; }
    w->have_cli = 1;
    if (ocn_tls_conn_init(&w->conn, &w->cli.conf, w->fd) != 0) { ui_wire_close(w); return -1; }
    w->have_conn = 1;
    ocn_tls_status st;
    do st = ocn_tls_handshake(&w->conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
    if (st != OCN_TLS_OK) { ui_wire_close(w); return -1; }
    return 0;
}

/* Connected and greeted: TLS, HELLO, WELCOME (`rcvbuf` as ui_wire_open_tls). */
static inline int ui_wire_open_ex(ui_wire *w, const ui_daemon *d, int rcvbuf) {
    if (ui_wire_open_tls(w, d, rcvbuf) != 0) return -1;
    uint8_t out[256];
    ocw_wbuf wb; ocw_wbuf_init(&wb, out, sizeof out);
    ocw_hello h = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("nightly-driver") };
    if (ocw_encode_hello(&wb, &h) != OCW_OK || ui_wire_write(w, out, wb.len) != 0) { ui_wire_close(w); return -1; }
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    int n = ui_wire_frame(w, frame, sizeof frame);
    ocw_header hdr; ocw_rbuf p;
    if (n < 0 || ocw_parse_frame(frame, (size_t)n, &hdr, &p) != OCW_OK || hdr.msg_type != OCW_MSG_WELCOME) {
        ui_wire_close(w);
        return -1;
    }
    w->version = OCW_PROTOCOL_VERSION;
    return 0;
}

static inline int ui_wire_open(ui_wire *w, const ui_daemon *d) { return ui_wire_open_ex(w, d, 0); }

/* ---- the protocol, as a client speaks it (for what the daemon sends) --------- */

/* Send one encoded frame. 0 or -1. */
static inline int ui_wire_send(ui_wire *w, const uint8_t *frame, size_t len) { return ui_wire_write(w, frame, len); }

/* The next frame whose type is `type` (0: any), skipping the others, into
 * `frame` with its header and payload; an ERROR (when `type` is not ERROR)
 * stops the read and is returned instead. Its type, or -1 when the connection
 * ended. */
static inline int ui_wire_until(ui_wire *w, uint16_t type, uint8_t *frame, size_t cap, ocw_header *hdr, ocw_rbuf *p) {
    for (;;) {
        int n = ui_wire_frame(w, frame, cap);
        if (n < 0 || ocw_parse_frame(frame, (size_t)n, hdr, p) != OCW_OK) return -1;
        if (!type || hdr->msg_type == type || hdr->msg_type == OCW_MSG_ERROR) return hdr->msg_type;
    }
}

/* AUTH with `method` and its credential and proof: the user, role, session
 * token and expiry it answered with (AUTH_OK: 0), or the error's code (> 0),
 * or -1 when the connection ended. A session token is binary: it comes back,
 * and is given for OCW_AUTH_SESSION, as lowercase hex. */
static inline int ui_wire_auth(ui_wire *w, uint8_t method, const char *source, const char *credential, const char *proof,
                               uint64_t *uid, uint8_t *role, char *session, size_t scap, uint64_t *expiry) {
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_slice cred = ocw_slice_str(credential ? credential : "");
    uint8_t raw[OCW_SESSION_TOKEN_LEN];
    if (method == OCW_AUTH_SESSION && credential && strlen(credential) == 2 * OCW_SESSION_TOKEN_LEN) {
        for (unsigned i = 0; i < OCW_SESSION_TOKEN_LEN; i++) {
            unsigned v = 0;
            sscanf(credential + 2 * i, "%2x", &v);
            raw[i] = (uint8_t)v;
        }
        cred = (ocw_slice){ raw, OCW_SESSION_TOKEN_LEN };
    }
    ocw_auth a = { method, ocw_slice_str(source ? source : ""), cred, ocw_slice_str(proof ? proof : ""), { NULL, 0 } };
    if (ocw_encode_auth(&wb, w->version, &a) != OCW_OK || ui_wire_write(w, buf, wb.len) != 0) return -1;
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    ocw_header hdr; ocw_rbuf p;
    for (;;) {
        int t = ui_wire_until(w, 0, frame, sizeof frame, &hdr, &p);
        if (t < 0) return -1;
        if (t == OCW_MSG_ERROR) { ocw_error e; return ocw_decode_error(&p, &e) == OCW_OK && e.code ? e.code : -1; }
        if (t != OCW_MSG_AUTH_OK) continue;
        ocw_auth_ok ok;
        if (ocw_decode_auth_ok(&p, &ok) != OCW_OK) return -1;
        if (uid) *uid = ok.user_id;
        if (role) *role = ok.role;
        if (expiry) *expiry = ok.session_expiry;
        if (session && scap) {
            session[0] = '\0';
            for (size_t i = 0; i < ok.session_token.len && 2 * i + 2 < scap; i++)
                snprintf(session + 2 * i, 3, "%02x", ((const uint8_t *)ok.session_token.ptr)[i]);
        }
        return 0;
    }
}

/* Connected and signed in as `user` the way a person is (the daemon's page,
 * then AUTH with its token): 0 with the session token, or the error. */
static inline int ui_wire_signin(ui_wire *w, ui_daemon *d, const char *user, const char *pass,
                                 uint64_t *uid, char *session, size_t scap) {
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
    if (ui_wire_open(w, d) != 0) return -1;
    if (oc_test_signin(ui_host(), d->port, d->fp, user, pass, tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) {
        fprintf(stderr, "ui: wire signin %s: %s\n", user, why);
        ui_wire_close(w);
        return -1;
    }
    return ui_wire_auth(w, OCW_AUTH_OIDC, OCW_SOURCE_ID_LOCAL, tok, ver, uid, NULL, session, scap, NULL);
}

/* SYNC, and every frame before SYNC_DONE: whether one of `type` came (1, its
 * last into `frame`, `hdr` and `p`), or not (0); -1 when the connection ended. */
static inline int ui_wire_sync(ui_wire *w, uint16_t type, uint8_t *frame, size_t cap, ocw_header *hdr, ocw_rbuf *p) {
    static uint64_t token = 1ull << 40;
    uint8_t buf[64]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_sync sy = { ++token };
    if (ocw_encode_sync(&wb, w->version, &sy) != OCW_OK || ui_wire_write(w, buf, wb.len) != 0) return -1;
    static uint8_t tmp[OCW_MAX_FRAME_SIZE];
    int seen = 0;
    for (;;) {
        ocw_header h; ocw_rbuf q;
        int n = ui_wire_frame(w, tmp, sizeof tmp);
        if (n < 0 || ocw_parse_frame(tmp, (size_t)n, &h, &q) != OCW_OK) return -1;
        if (h.msg_type == OCW_MSG_SYNC_DONE) {
            ocw_sync d; if (ocw_decode_sync(&q, &d) == OCW_OK && d.token == sy.token) return seen;
            continue;
        }
        if (type && h.msg_type == type && frame && (size_t)n <= cap) {
            memcpy(frame, tmp, (size_t)n);
            ocw_parse_frame(frame, (size_t)n, hdr, p);
            seen = 1;
        }
    }
}

static inline void ui_daemon_clock_close(ui_daemon *d) {
    if (!d->clock) return;
    ui_wire_close(d->clock);
    free(d->clock);
    d->clock = NULL;
}

static inline int ui_daemon_clock_step(ui_daemon *d, uint64_t ms) {
    static uint64_t token = 0;
    if (d && !d->clock) {
        ui_wire *n = malloc(sizeof *n);
        if (n && ui_wire_open(n, d) == 0) d->clock = n;
        else free(n);
    }
    if (!d || !d->clock) { fprintf(stderr, "ui: no connection for the clock\n"); return -1; }
    ui_wire *w = d->clock;
    uint8_t out[64];
    ocw_wbuf wb; ocw_wbuf_init(&wb, out, sizeof out);
    ocw_clock_advance_harness ca = { ++token, ms };
    int rc = -1;
    if (ocw_encode_clock_advance_harness(&wb, w->version, &ca) == OCW_OK && ui_wire_write(w, out, wb.len) == 0) {
        static uint8_t frame[OCW_MAX_FRAME_SIZE];
        for (;;) {
            int n = ui_wire_frame(w, frame, sizeof frame);
            ocw_header hdr; ocw_rbuf p;
            if (n < 0 || ocw_parse_frame(frame, (size_t)n, &hdr, &p) != OCW_OK) break;
            if (hdr.msg_type != OCW_MSG_CLOCK_ADVANCE_DONE) continue;
            ocw_sync done;
            if (ocw_decode_sync(&p, &done) == OCW_OK && done.token == ca.token) rc = 0;
            break;
        }
    }
    if (rc != 0) {
        ui_daemon_clock_close(d);
        fprintf(stderr, "ui: CLOCK_ADVANCE %llu ms was not answered\n", (unsigned long long)ms);
        /* Gone? Then how it ended, and what it said last. */
        int st = 0;
        if (d->pid > 0 && waitpid(d->pid, &st, WNOHANG) == d->pid) {
            d->code = WIFEXITED(st) ? WEXITSTATUS(st) : 256 + WTERMSIG(st);
            d->pid = 0;
            char lp[600], line[512], last[4][512] = { "", "", "", "" };
            snprintf(lp, sizeof lp, "%s/daemon.log", d->dir);
            FILE *lf = fopen(lp, "r");
            while (lf && fgets(line, sizeof line, lf)) { memmove(last[0], last[1], 3 * sizeof last[0]); snprintf(last[3], sizeof last[3], "%s", line); }
            if (lf) fclose(lf);
            fprintf(stderr, "ui: the daemon ended (%d%s): %s%s%s%s", d->code > 255 ? d->code - 256 : d->code,
                    d->code > 255 ? ", a signal" : "", last[0], last[1], last[2], last[3]);
        }
    }
    else d->wall_ms += ms;   /* a restart starts where the clock is now, as a real one would */
    return rc;
}

/* A step of 0 first: what anyone sent before this is done before it, and dated so. */
static inline int ui_daemon_clock(ui_daemon *d, uint64_t ms) {
    return ms && ui_daemon_clock_step(d, 0) != 0 ? -1 : ui_daemon_clock_step(d, ms);
}

/* ---- the client ------------------------------------------------------------- */

struct ui_client {
    pid_t    pid;
    int      pidfd, lfd, fd;
    char     rbuf[1 << 16];
    size_t   rlen;
    uint64_t frame;
    int      gone;
    char     home[256];
    char     token[40];
    char    *env[16];      /* the flow's settings for it, "NAME=VALUE" */
    int      nenv;
    uint64_t moved_ms;     /* how far its clock was moved since it started */
    const char *shot_of;   /* the window ui_shot is of, by its name in the tree; NULL the main one */
    ui_client *open_next;  /* the next of those running (ui_open) */
};

/* The clients running now. */
static ui_client *ui_open;

/* Settings the next client started takes (OPENCHIME_DEV_AUDIO=synthetic, ...):
 * "NAME=VALUE" strings, NULL-ended; taken by that one start and then cleared. */
static const char *const *ui_client_env_next;

static inline int send_all(int fd, const char *s, size_t n) {
    while (n) {
        ssize_t w = send(fd, s, n, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        s += w; n -= (size_t)w;
    }
    return 0;
}

/* The next line from the client, or -1 when it has gone. */
static inline int read_line(ui_client *c, char *out, size_t cap) {
    for (;;) {
        char *nl = memchr(c->rbuf, '\n', c->rlen);
        if (nl) {
            size_t n = (size_t)(nl - c->rbuf), k = n < cap - 1 ? n : cap - 1;
            memcpy(out, c->rbuf, k); out[k] = '\0';
            memmove(c->rbuf, nl + 1, c->rlen - n - 1);
            c->rlen -= n + 1;
            return (int)k;
        }
        if (c->rlen == sizeof c->rbuf) return -1;
        ssize_t r = recv(c->fd, c->rbuf + c->rlen, sizeof c->rbuf - c->rlen, 0);
        if (r <= 0) return -1;
        c->rlen += (size_t)r;
    }
}

static inline int read_bytes(ui_client *c, uint8_t *out, size_t n) {
    size_t have = c->rlen < n ? c->rlen : n;
    memcpy(out, c->rbuf, have);
    memmove(c->rbuf, c->rbuf + have, c->rlen - have);
    c->rlen -= have;
    while (have < n) {
        ssize_t r = recv(c->fd, out + have, n - have, 0);
        if (r <= 0) return -1;
        have += (size_t)r;
    }
    return 0;
}

static inline void client_reap(ui_client *c) {
    if (c->pid > 0) { int st; waitpid(c->pid, &st, 0); c->pid = 0; }
}

/* The client's process in `c->home` (made already), dialled back and given its
 * clock and settings. 0, 1 when it was refused or ended (c->gone), -1. */
static inline int ui_client_spawn(ui_client *c, const ui_settings *s, uint64_t wall_ms, const char *present, const char *expect) {
    c->fd = c->lfd = c->pidfd = -1;
    c->gone = 0;
    c->moved_ms = 0;
    c->rlen = 0;
    c->lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    if (inet_pton(AF_INET, ui_host(), &a.sin_addr) != 1) return -1;
    a.sin_port = oc_test_port_for(c->lfd);
    socklen_t al = sizeof a;
    if (c->lfd < 0 || bind(c->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(c->lfd, 1) != 0 ||
        getsockname(c->lfd, (struct sockaddr *)&a, &al) != 0) return -1;
    char port[16];
    snprintf(port, sizeof port, "%d", ntohs(a.sin_port));
    char bin[1024];
    if (!oc_test_tree_path(UI_CLIENT_BIN, bin, sizeof bin) || access(bin, X_OK) != 0) {
        fprintf(stderr, "ui: no %s (make build builds it)\n", UI_CLIENT_BIN);
        return -1;
    }
    char *argv[10] = { bin, "--harness", port, "--harness-token", (char *)present,
                       "--harness-host", (char *)ui_host(), "--harness-headless", NULL, NULL };
    char e_home[400], e_data[400], e_conf[400], e_cache[400], e_run[400];
    snprintf(e_home, sizeof e_home, "HOME=%s", c->home);
    snprintf(e_data, sizeof e_data, "XDG_DATA_HOME=%s/data", c->home);
    snprintf(e_conf, sizeof e_conf, "XDG_CONFIG_HOME=%s/config", c->home);
    snprintf(e_cache, sizeof e_cache, "XDG_CACHE_HOME=%s/cache", c->home);
    snprintf(e_run, sizeof e_run, "XDG_RUNTIME_DIR=%s", c->home);
    /* The flow's own settings for the client (OPENCHIME_DEV_AUDIO and the
     * like), beside the home's. */
    char *envp[32] = { e_home, e_data, e_conf, e_cache, e_run, "PATH=/usr/bin:/bin", "LANG=C.UTF-8" };
    int ne = 7;
    /* Its clock held at the run's time from its first instruction, before what
     * it does at start (a saved session's expiry) reads it. */
    char e_wall[64];
    snprintf(e_wall, sizeof e_wall, "OPENCHIME_DEV_HARNESS_WALL_MS=%llu", (unsigned long long)wall_ms);
    envp[ne++] = e_wall;
    /* Its time zone too, never the machine's own: what it says of itself on
     * connecting can be sent before the first `settings` arrives. */
    char e_tz[64];
    snprintf(e_tz, sizeof e_tz, "TZ=%s", s && s->tz ? s->tz : "UTC");
    envp[ne++] = e_tz;
    /* What it draws at random, and the port its browser sign-in listens on. */
    char e_seed[64], e_port[64];
    snprintf(e_seed, sizeof e_seed, "OPENCHIME_DEV_HARNESS_SEED=client %d", ++oc_test_starts);
    snprintf(e_port, sizeof e_port, "OPENCHIME_DEV_HARNESS_SIGNIN_PORT=%d", oc_test_free_port());
    envp[ne++] = e_seed;
    envp[ne++] = e_port;
    for (int i = 0; i < c->nenv && ne < 31; i++) envp[ne++] = c->env[i];
    envp[ne] = NULL;
    if (posix_spawn(&c->pid, argv[0], NULL, NULL, argv, envp) != 0) { c->pid = 0; return -1; }
    c->pidfd = (int)syscall(SYS_pidfd_open, c->pid, 0);
    /* The client's connection, or its end: whichever comes. */
    struct pollfd pf[2] = { { c->lfd, POLLIN, 0 }, { c->pidfd, POLLIN, 0 } };
    for (;;) {
        if (poll(pf, c->pidfd >= 0 ? 2 : 1, -1) < 0) { if (errno == EINTR) continue; break; }
        if (pf[1].revents) {
            int st = 0;
            waitpid(c->pid, &st, 0);
            c->pid = 0;
            fprintf(stderr, "ui: the client ended before it connected (%s %d)\n",
                    WIFEXITED(st) ? "exit" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
            c->gone = 1;
            return 1;
        }
        if (pf[0].revents & POLLIN) { c->fd = accept4(c->lfd, NULL, NULL, SOCK_CLOEXEC); break; }
    }
    if (c->fd < 0) return -1;
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    char hello[320], want[320];
    snprintf(want, sizeof want, "hello %s", expect);
    if (read_line(c, hello, sizeof hello) < 0 || strcmp(hello, want) != 0) {
        if (strcmp(present, expect) == 0) fprintf(stderr, "ui: the client said \"%s\", not its token\n", hello);
        /* Refused: the connection goes, and with it the client. */
        close(c->fd); c->fd = -1;
        struct pollfd p1 = { c->pidfd, POLLIN, 0 };
        if (c->pidfd >= 0) while (poll(&p1, 1, -1) < 0 && errno == EINTR) {}
        c->gone = 1;
        client_reap(c);
        return 1;
    }
    char cmd[64];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"clock\",\"set_ms\":%llu}", (unsigned long long)wall_ms);
    if (ui_cmd(c, cmd, NULL, 0) != 0 || ui_settings_apply(c, s ? s : &UI_DEFAULT) != 0) return -1;
    c->open_next = ui_open;
    ui_open = c;
    return 0;
}

static inline ui_client *ui_client_start_tokens(const ui_settings *s, uint64_t wall_ms, const char *present, const char *expect) {
    ui_client *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fd = c->lfd = c->pidfd = -1;
    /* A home of its own, so two clients share nothing of a desktop's: no data
     * directory, no configuration, no runtime directory. */
    if (oc_test_mkdtemp("ui-client", c->home, sizeof c->home) != 0) { ui_client_stop(c); return NULL; }
    for (const char *const *e = ui_client_env_next; e && *e && c->nenv < 16; e++) c->env[c->nenv++] = strdup(*e);
    ui_client_env_next = NULL;
    snprintf(c->token, sizeof c->token, "%s", present);
    int rc = ui_client_spawn(c, s, wall_ms, present, expect);
    if (rc < 0) { ui_client_stop(c); return NULL; }
    return c;
}

/* Ended and started again in the same home, keeping what it stored. */
static inline void ui_client_end(ui_client *c) {
    for (ui_client **pp = &ui_open; *pp; pp = &(*pp)->open_next)
        if (*pp == c) { *pp = c->open_next; break; }
    if (c->fd >= 0) { send_all(c->fd, "{\"cmd\":\"quit\"}\n", 15); close(c->fd); c->fd = -1; }
    if (c->pidfd >= 0) {
        struct pollfd p1 = { c->pidfd, POLLIN, 0 };
        while (poll(&p1, 1, -1) < 0 && errno == EINTR) {}
        close(c->pidfd);
        c->pidfd = -1;
    }
    client_reap(c);
    if (c->lfd >= 0) { close(c->lfd); c->lfd = -1; }
}

static inline int ui_client_restart(ui_client *c, const ui_settings *s, uint64_t wall_ms) {
    if (!c) return -1;
    ui_client_end(c);
    char tok[40];
    snprintf(tok, sizeof tok, "t%08x%08x", (unsigned)getpid(), (unsigned)random());
    return ui_client_spawn(c, s, wall_ms, tok, tok) == 0 ? 0 : -1;
}

static inline const char *ui_client_home(const ui_client *c) { return c ? c->home : ""; }

static inline void ui_client_setenv(ui_client *c, const char *kv) {
    size_t nl = strcspn(kv, "=");
    for (int i = 0; i < c->nenv; i++)
        if (!strncmp(c->env[i], kv, nl) && c->env[i][nl] == '=') { free(c->env[i]); c->env[i] = strdup(kv); return; }
    if (c->nenv < 16) c->env[c->nenv++] = strdup(kv);
}

static inline ui_client *ui_client_start(const ui_settings *s, uint64_t wall_ms) {
    char tok[40];
    snprintf(tok, sizeof tok, "t%08x%08x", (unsigned)getpid(), (unsigned)random());
    ui_client *c = ui_client_start_tokens(s, wall_ms, tok, tok);
    if (c && c->gone) { ui_client_stop(c); return NULL; }
    return c;
}

/* Until the client's process has ended by itself, however long it takes. */
static inline void ui_client_wait(ui_client *c) {
    struct pollfd p1 = { c ? c->pidfd : -1, POLLIN, 0 };
    if (!c || c->pidfd < 0) return;
    while (poll(&p1, 1, -1) < 0 && errno == EINTR) {}
    c->gone = 1;
}

static inline int ui_client_gone(ui_client *c) { return c && c->gone; }

static inline void ui_client_stop(ui_client *c) {
    if (!c) return;
    ui_client_end(c);
    if (c->home[0]) oc_test_rmtree(c->home);
    for (int i = 0; i < c->nenv; i++) free(c->env[i]);
    free(c);
}

static inline int ui_cmd(ui_client *c, const char *json, char *reply, size_t cap) {
    if (!c || c->fd < 0) return -1;
    if (oc_ui_trace) fprintf(oc_ui_trace, "ui> %s\n", json);
    if (send_all(c->fd, json, strlen(json)) != 0 || send_all(c->fd, "\n", 1) != 0) return -1;
    char line[4096];
    if (read_line(c, line, sizeof line) < 0) return -1;
    if (oc_ui_trace) fprintf(oc_ui_trace, "ui< %s\n", line);
    if (reply && cap) snprintf(reply, cap, "%s", line);
    const char *f = strstr(line, "\"frame\":");
    if (f) c->frame = strtoull(f + 8, NULL, 10);
    if (!strstr(line, "\"ok\":true")) { fprintf(stderr, "ui: %s -> %s\n", json, line); return -1; }
    return 0;
}

static inline uint64_t ui_frame(const ui_client *c) { return c ? c->frame : 0; }

static inline int ui_settings_apply(ui_client *c, const ui_settings *s) {
    char cmd[320];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"settings\",\"dpi\":%d,\"w\":%d,\"h\":%d,\"tz\":\"%s\",\"theme\":\"%s\",\"textsize\":%d,\"motion\":\"%s\",\"density\":%d}",
             s->dpi, s->w, s->h, s->tz, s->theme, s->textsize, s->motion ? s->motion : "on", s->density);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_signin(ui_client *c, ui_daemon *d, const char *user, const char *pass) {
    char tok[OC_TEST_TOKEN_CAP], ver[OC_TEST_VERIFIER_CAP], why[256];
    if (oc_test_signin(ui_host(), d->port, d->fp, user, pass, tok, sizeof tok, ver, sizeof ver, why, sizeof why) != 0) {
        fprintf(stderr, "ui: signin %s: %s\n", user, why);
        return -1;
    }
    char fp[2 * OCN_TLS_FINGERPRINT_LEN + 1];
    for (int i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++) snprintf(fp + 2 * i, 3, "%02x", d->fp[i]);
    char *cmd = malloc(sizeof tok + 640);
    if (!cmd) return -1;
    /* The workspace is named for the port alone, so the screen is the same
     * whatever address the run meets on. */
    snprintf(cmd, sizeof tok + 640,
             "{\"cmd\":\"signin\",\"ws\":\"ui:%d\",\"host\":\"%s\",\"port\":%d,\"fp\":\"%s\","
             "\"source\":\"local\",\"verifier\":\"%s\",\"token\":\"%s\"}", d->port, ui_host(), d->port, fp, ver, tok);
    int rc = ui_cmd(c, cmd, NULL, 0);
    free(cmd);
    return rc;
}

static inline int ui_sync(ui_client *c) { return ui_cmd(c, "{\"cmd\":\"sync\"}", NULL, 0); }

/* The view at x, y turned `dy` at a time until control `id` is on the screen,
 * to that way's end and then the other's: 1, or 0 when it is not in the view. */
static inline int ui_reveal(ui_client *c, int x, int y, int dy, const char *id) {
    char cmd[240];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"reveal\",\"id\":\"%s\",\"x\":%d,\"y\":%d,\"dy\":%d}", id, x, y, dy);
    return ui_cmd(c, cmd, NULL, 0) == 0;
}

/* ui_reveal, for a control whose name holds `text` (written as JSON has it). */
static inline int ui_reveal_text(ui_client *c, int x, int y, int dy, const char *text) {
    char cmd[640];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"reveal\",\"text\":\"%s\",\"x\":%d,\"y\":%d,\"dy\":%d}", text, x, y, dy);
    return ui_cmd(c, cmd, NULL, 0) == 0;
}

/* Every upload of `c`'s stopped once `bytes` of it are sent and answered, a
 * `sync` answering with it stopped there; -1 lets it go. */
static inline int ui_upload_hold(ui_client *c, long long bytes) {
    char v[32] = "";
    if (bytes >= 0) snprintf(v, sizeof v, "%lld", bytes);
    return ui_platform_set(c, "upload_hold", v);
}

static inline int ui_clock_advance(ui_client *c, uint64_t ms) {
    char cmd[64];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"clock\",\"advance_ms\":%llu}", (unsigned long long)ms);
    if (c) c->moved_ms += ms;
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_clock_upto(ui_client *c, uint64_t ms) {
    if (c->moved_ms > ms) { fprintf(stderr, "ui: the clock is at %llu ms already, past %llu\n", (unsigned long long)c->moved_ms, (unsigned long long)ms); return -1; }
    while (c->moved_ms < ms) {
        uint64_t left = ms - c->moved_ms;
        if (ui_clock_advance(c, left < 5000 ? left : 5000) != 0 || ui_sync(c) != 0) return -1;
    }
    return 0;
}

static inline int ui_click_id(ui_client *c, const char *id) {
    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\"}", id);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_click_at(ui_client *c, const char *id, double fx, double fy) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\",\"fx\":%.4f,\"fy\":%.4f}", id, fx, fy);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_key(ui_client *c, const char *key, int ctrl, int shift) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"key\",\"key\":\"%s\",\"ctrl\":%d,\"shift\":%d}", key, ctrl, shift);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline void ui_json_esc(const char *s, char *out, size_t cap);
static inline int ui_text(ui_client *c, const char *s) {
    /* Every control character escaped: one raw line break would end the
     * command's line and leave the rest to be read as the next command. */
    char cmd[1024], esc[900];
    ui_json_esc(s, esc, sizeof esc);
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"text\",\"s\":\"%s\"}", esc);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline char *ui_tree(ui_client *c) {
    if (!c || c->fd < 0 || send_all(c->fd, "{\"cmd\":\"tree\"}\n", 15) != 0) return NULL;
    size_t cap = 1 << 22;
    char *line = malloc(cap);
    if (!line) return NULL;
    /* A tree line can be long: read it whole. */
    size_t n = 0;
    for (;;) {
        char *nl = memchr(c->rbuf, '\n', c->rlen);
        size_t take = nl ? (size_t)(nl - c->rbuf) : c->rlen;
        if (n + take >= cap) { free(line); return NULL; }
        memcpy(line + n, c->rbuf, take); n += take;
        size_t drop = nl ? take + 1 : take;
        memmove(c->rbuf, c->rbuf + drop, c->rlen - drop);
        c->rlen -= drop;
        if (nl) break;
        ssize_t r = recv(c->fd, c->rbuf, sizeof c->rbuf, 0);
        if (r <= 0) { free(line); return NULL; }
        c->rlen = (size_t)r;
    }
    line[n] = '\0';
    /* The frame number is the run's, not the screen's: left out. */
    char *f = strstr(line, "\"frame\":");
    if (f) {
        char *e = f + 8;
        while (*e >= '0' && *e <= '9') e++;
        if (*e == ',') e++;
        memmove(f, e, strlen(e) + 1);
    }
    return line;
}

static inline int ui_tree_has(ui_client *c, const char *id, char *name, size_t cap) {
    char *t = ui_tree(c);
    if (!t) return 0;
    char key[160];
    snprintf(key, sizeof key, "\"id\":\"%s\",\"name\":\"", id);
    char *p = strstr(t, key);
    if (p && name && cap) {
        p += strlen(key);
        size_t k = 0;
        while (p[k] && p[k] != '"' && k + 1 < cap) { name[k] = p[k]; k++; }
        name[k] = '\0';
    }
    free(t);
    return p != NULL;
}

static inline int ui_shows(ui_client *c, const char *text) {
    char *t = ui_tree(c);
    int has = t && strstr(t, text) != NULL;
    free(t);
    return has;
}

static inline int ui_say(ui_client *from, ui_client *to, const char *text) {
    return ui_click_id(from, "composer") == 0 && ui_text(from, text) == 0 && ui_key(from, "Return", 0, 0) == 0 &&
           ui_sync(from) == 0 && (!to || ui_sync(to) == 0);
}

/* A command whose answer is one long line (platform's): heap, or NULL. */
static inline char *ui_cmd_long(ui_client *c, const char *json) {
    if (!c || c->fd < 0 || send_all(c->fd, json, strlen(json)) != 0 || send_all(c->fd, "\n", 1) != 0) return NULL;
    size_t cap = 1 << 22, n = 0;
    char *line = malloc(cap);
    if (!line) return NULL;
    for (;;) {
        char *nl = memchr(c->rbuf, '\n', c->rlen);
        size_t take = nl ? (size_t)(nl - c->rbuf) : c->rlen;
        if (n + take >= cap) { free(line); return NULL; }
        memcpy(line + n, c->rbuf, take); n += take;
        size_t drop = nl ? take + 1 : take;
        memmove(c->rbuf, c->rbuf + drop, c->rlen - drop);
        c->rlen -= drop;
        if (nl) break;
        ssize_t r = recv(c->fd, c->rbuf, sizeof c->rbuf, 0);
        if (r <= 0) { free(line); return NULL; }
        c->rlen = (size_t)r;
    }
    line[n] = '\0';
    if (!strstr(line, "\"ok\":true")) { fprintf(stderr, "ui: %s -> %.300s\n", json, line); free(line); return NULL; }
    return line;
}

static inline char *ui_platform(ui_client *c) { return ui_cmd_long(c, "{\"cmd\":\"platform\"}"); }
static inline char *ui_platform_clear(ui_client *c) { return ui_cmd_long(c, "{\"cmd\":\"platform\",\"clear\":1}"); }

/* `s` as the inside of a JSON string. */
static inline void ui_json_esc(const char *s, char *out, size_t cap) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p && o + 7 < cap; p++) {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = '\0';
}

static inline int ui_platform_set(ui_client *c, const char *key, const char *value) {
    size_t cap = 2 * strlen(value ? value : "") + 256;
    char *esc = malloc(cap), *cmd = malloc(cap + 128), k[64];
    int rc = -1;
    if (esc && cmd) {
        ui_json_esc(value, esc, cap);
        ui_json_esc(key, k, sizeof k);
        snprintf(cmd, cap + 128, "{\"cmd\":\"platform_set\",\"key\":\"%s\",\"value\":\"%s\"}", k, esc);
        rc = ui_cmd(c, cmd, NULL, 0);
    }
    free(esc); free(cmd);
    return rc;
}

static inline int write_file(const char *path, const void *b, size_t n);

static inline int ui_files(ui_client *c, const char *const *names, const void *const *bodies, const size_t *lens, int n) {
    char list[8192];
    size_t o = 0;
    list[0] = '\0';
    for (int i = 0; i < n; i++) {
        char path[600];
        snprintf(path, sizeof path, "%s/files/%s", c->home, names[i]);
        if (write_file(path, bodies[i], lens[i]) != 0) return -1;
        int w = snprintf(list + o, sizeof list - o, "%s%s", i ? "\n" : "", path);
        if (w < 0 || (size_t)w >= sizeof list - o) return -1;
        o += (size_t)w;
    }
    return ui_platform_set(c, "pick_files", list);
}

/* One round: what the clients sent handed on by the daemon, then taken in and drawn by each. */
static inline int ui_round(ui_daemon *d, ui_client *const *cs, int n) {
    if (d && ui_daemon_clock(d, 0) != 0) return -1;
    for (int i = 0; i < n; i++)
        if (cs[i] && ui_clock_advance(cs[i], 0) != 0) return -1;
    return 0;
}

static inline int ui_advance(ui_daemon *d, ui_client *const *cs, int n, uint64_t ms, uint64_t step) {
    if (!step || step > ms) step = ms;
    for (uint64_t done = 0; done < ms; ) {
        uint64_t k = ms - done < step ? ms - done : step;
        if (d && ui_daemon_clock(d, k) != 0) return -1;
        for (int i = 0; i < n; i++)
            if (cs[i] && ui_clock_advance(cs[i], k) != 0) return -1;
        done += k;
    }
    /* What the last step sent, from one client through the daemon to another, taken in and drawn. */
    if (n > 1 && (ui_round(d, cs, n) != 0 || ui_round(d, cs, n) != 0)) return -1;
    return 0;
}

static inline uint8_t *ui_shot(ui_client *c, int *w, int *h) {
    char cmd[80];
    snprintf(cmd, sizeof cmd, c && c->shot_of ? "{\"cmd\":\"shot\",\"of\":\"%s\"}\n" : "{\"cmd\":\"shot\"}\n", c && c->shot_of ? c->shot_of : "");
    if (!c || c->fd < 0 || send_all(c->fd, cmd, strlen(cmd)) != 0) return NULL;
    char line[256];
    if (read_line(c, line, sizeof line) < 0) return NULL;
    const char *pw = strstr(line, "\"w\":"), *ph = strstr(line, "\"h\":"), *pb = strstr(line, "\"bytes\":");
    if (!pw || !ph || !pb) return NULL;
    *w = atoi(pw + 4); *h = atoi(ph + 4);
    size_t n = strtoull(pb + 8, NULL, 10);
    if (!n || n != (size_t)*w * (size_t)*h * 4u) return NULL;
    uint8_t *px = malloc(n);
    if (!px || read_bytes(c, px, n) != 0) { free(px); return NULL; }
    return px;
}

/* ---- files and frames ----------------------------------------------------- */

static inline void mkdirs(const char *path) {
    char p[600];
    snprintf(p, sizeof p, "%s", path);
    for (char *q = p + 1; *q; q++)
        if (*q == '/') { *q = '\0'; mkdir(p, 0755); *q = '/'; }
}

static inline int write_file(const char *path, const void *b, size_t n) {
    mkdirs(path);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = fwrite(b, 1, n, f);
    return fclose(f) == 0 && w == n ? 0 : -1;
}

static inline char *read_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)sz + 1);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    if (b) { b[sz] = '\0'; *n = (size_t)sz; }
    return b;
}

static inline int png_write(const char *path, const uint8_t *px, int w, int h) {
    spng_ctx *ctx = spng_ctx_new(SPNG_CTX_ENCODER);
    struct spng_ihdr ihdr = { 0 };
    ihdr.width = (uint32_t)w; ihdr.height = (uint32_t)h; ihdr.bit_depth = 8;
    ihdr.color_type = SPNG_COLOR_TYPE_TRUECOLOR_ALPHA;
    size_t len = 0; int err = 0;
    uint8_t *out = NULL;
    if (ctx && spng_set_option(ctx, SPNG_ENCODE_TO_BUFFER, 1) == 0 && spng_set_ihdr(ctx, &ihdr) == 0 &&
        spng_encode_image(ctx, px, (size_t)w * (size_t)h * 4u, SPNG_FMT_PNG, SPNG_ENCODE_FINALIZE) == 0)
        out = spng_get_png_buffer(ctx, &len, &err);
    spng_ctx_free(ctx);
    int rc = (out && !err) ? write_file(path, out, len) : -1;
    free(out);
    return rc;
}

static inline uint8_t *png_read(const char *path, int *w, int *h) {
    size_t n = 0;
    char *buf = read_file(path, &n);
    if (!buf) return NULL;
    spng_ctx *ctx = spng_ctx_new(0);
    struct spng_ihdr ihdr;
    uint8_t *px = NULL;
    size_t size = 0;
    if (ctx && !spng_set_png_buffer(ctx, buf, n) && !spng_get_ihdr(ctx, &ihdr) &&
        !spng_decoded_image_size(ctx, SPNG_FMT_RGBA8, &size) && (px = malloc(size)) != NULL &&
        spng_decode_image(ctx, px, size, SPNG_FMT_RGBA8, 0) == 0) {
        *w = (int)ihdr.width; *h = (int)ihdr.height;
    } else { free(px); px = NULL; }
    spng_ctx_free(ctx);
    free(buf);
    return px;
}

/* ---- baseline ----------------------------------------------------------------- */

static inline int ui_baseline(void) { return oc_ui_baseline ? 1 : 0; }

static inline void ref_path(char *out, size_t cap, const char *root, const char *test, const char *step,
                     const ui_settings *s, const char *ext) {
    int moved = s->motion && strcmp(s->motion, "on") != 0;
    int n = snprintf(out, cap, "%s/", root);
    if (n < 0 || (size_t)n >= cap) return;
    snprintf(out + n, cap - (size_t)n, "%s/%s_%ddpi_%dx%d_%s_%s_t%d%s%s%s.%s", test, step, s->dpi, s->w, s->h,
             s->theme, s->tz, s->textsize, moved ? "_motion_" : "", moved ? s->motion : "",
             s->density ? "" : "_compact", ext);
    /* The name below the root as the tree names files (STRUCTURE.md §5):
     * lowercase, `_` for a step's or a zone's hyphen. */
    for (char *q = out + n; *q; q++) {
        if (*q == '-') *q = '_';
        else if (*q >= 'A' && *q <= 'Z') *q = (char)(*q - 'A' + 'a');
    }
}

/* A file's SHA-256, as 64 hex digits. 0, or -1 when it cannot be read. */
static inline int ui_sha256_file(const char *path, char hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    unsigned char buf[65536], sum[32];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) mbedtls_sha256_update(&ctx, buf, n);
    int bad = ferror(f);
    fclose(f);
    mbedtls_sha256_finish(&ctx, sum);
    mbedtls_sha256_free(&ctx);
    if (bad) return -1;
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", sum[i]);
    return 0;
}

/* Every file under `root`, as paths below it, sorted: how many, into `out`. */
static inline int ui_list_files(const char *root, const char *rel, char (*out)[256], int cap, int n) {
    char dir[600];
    snprintf(dir, sizeof dir, "%s%s%s", root, rel[0] ? "/" : "", rel);
    DIR *dp = opendir(dir);
    if (!dp) return n;
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char sub[256], full[900];
        snprintf(sub, sizeof sub, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        snprintf(full, sizeof full, "%s/%s", root, sub);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) n = ui_list_files(root, sub, out, cap, n);
        else if (n < cap) snprintf(out[n++], 256, "%s", sub);
    }
    closedir(dp);
    return n;
}

static inline int ui_cmp_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static inline void ui_baseline_refuse(const char *why) {
    fprintf(stderr,
            "ui: the baseline cannot be used: %s.\n"
            "ui: a new baseline must be captured: start the test-baseline workflow\n"
            "ui: (.github/workflows/test-baseline.yml) on staging for its tip; make test-rc\n"
            "ui: fetches its manifest, %s, and its frames, %s/, from the bucket.\n",
            why, UI_MANIFEST, UI_BASELINE);
}

static inline int ui_baseline_ready(void) {
    if (ui_baseline()) return 0;
    size_t n = 0;
    char *man = read_file(UI_MANIFEST, &n);
    if (!man) { ui_baseline_refuse("no manifest, " UI_MANIFEST); return -1; }
    static char have[UI_MAX_BASELINE][256];
    int nh = ui_list_files(UI_BASELINE, "", have, UI_MAX_BASELINE, 0);
    qsort(have, (size_t)nh, sizeof have[0], ui_cmp_name);
    int listed = 0, rc = 0;
    char why[1400];
    for (char *line = strtok(man, "\n"); line && !rc; line = strtok(NULL, "\n")) {
        char want[65], name[256];
        if (line[0] == '#' || !line[0]) continue;
        if (sscanf(line, "%64s %255s", want, name) != 2) { snprintf(why, sizeof why, "a manifest line is not \"<sha256> <name>\": %.80s", line); rc = -1; break; }
        listed++;
        char path[600], got[65];
        snprintf(path, sizeof path, "%s/%s", UI_BASELINE, name);
        if (ui_sha256_file(path, got) != 0) { snprintf(why, sizeof why, "%s is missing", path); rc = -1; }
        else if (strcmp(got, want) != 0) { snprintf(why, sizeof why, "%s is not the baseline frame the manifest names", path); rc = -1; }
    }
    if (!rc && listed == 0) { snprintf(why, sizeof why, "the manifest names no baseline frame"); rc = -1; }
    if (!rc && nh != listed) { snprintf(why, sizeof why, "%s holds %d files and the manifest names %d", UI_BASELINE, nh, listed); rc = -1; }
    free(man);
    if (rc) ui_baseline_refuse(why);
    return rc;
}

static inline void ui_baseline_print_manifest(void) {
    static char have[UI_MAX_BASELINE][256];
    int nh = ui_list_files(UI_BASELINE, "", have, UI_MAX_BASELINE, 0);
    qsort(have, (size_t)nh, sizeof have[0], ui_cmp_name);
    FILE *man = fopen(UI_MANIFEST, "w");
    if (!man) fprintf(stderr, "ui: cannot write %s\n", UI_MANIFEST);
    printf("ui: the baseline's manifest, written to %s:\n", UI_MANIFEST);
    for (int i = 0; i < nh; i++) {
        char path[600], hex[65];
        snprintf(path, sizeof path, "%s/%s", UI_BASELINE, have[i]);
        if (ui_sha256_file(path, hex) != 0) continue;
        printf("%s %s\n", hex, have[i]);
        if (man) fprintf(man, "%s %s\n", hex, have[i]);
    }
    if (man && fclose(man) != 0) fprintf(stderr, "ui: cannot write %s\n", UI_MANIFEST);
}

/* The run's lists, one for every suite (tests/nightly/main.c): the screenshots new (0)
 * and changed (1) in a baseline run, and every one taken (2), each a name below
 * the baseline frames' root on a line of its own. */
extern char  *oc_ui_list[3];
extern size_t oc_ui_list_len[3], oc_ui_list_cap[3];

static inline void ui_report_add(int which, const char *name) {
    size_t n = strlen(name) + 1;
    if (oc_ui_list_len[which] + n + 1 > oc_ui_list_cap[which]) {
        size_t cap = oc_ui_list_cap[which] ? 2 * oc_ui_list_cap[which] : 4096;
        while (cap < oc_ui_list_len[which] + n + 1) cap *= 2;
        char *p = realloc(oc_ui_list[which], cap);
        if (!p) return;
        oc_ui_list[which] = p; oc_ui_list_cap[which] = cap;
    }
    memcpy(oc_ui_list[which] + oc_ui_list_len[which], name, n - 1);
    oc_ui_list_len[which] += n;
    oc_ui_list[which][oc_ui_list_len[which] - 1] = '\n';
    oc_ui_list[which][oc_ui_list_len[which]] = '\0';
}

static inline int ui_baseline_report(void) {
    int n = 0;
    for (int which = 0; which < 2; which++) {
        printf("ui: %s screenshots:%s\n", which ? "changed" : "new", oc_ui_list_len[which] ? "" : " none");
        for (char *p = oc_ui_list[which]; p && *p; ) {
            char *nl = strchr(p, '\n');
            printf("  %.*s%s\n", (int)(nl ? nl - p : (long)strlen(p)), p,
                   which ? "  (before and after under " UI_CHANGED "/)" : "");
            n++;
            p = nl ? nl + 1 : p + strlen(p);
        }
    }
    return n;
}

/* Whether this run took a screenshot by this name already: two under one name
 * cannot both match their baseline. */
static inline int ui_name_taken(const char *name) {
    size_t n = strlen(name);
    for (const char *p = oc_ui_list[2]; p && *p; p = strchr(p, '\n') + 1)
        if (!strncmp(p, name, n) && p[n] == '\n') return 1;
    return 0;
}

/* Where several clients run, what each is still sending -- that it has read a
 * message, say -- reaches the others before a frame of any: every one settled,
 * again for what that brought them to send, and `c` last. */
static inline void ui_settle_all(ui_client *c) {
    if (!ui_open || !ui_open->open_next) return;
    for (int round = 0; round < 2; round++)
        for (ui_client *o = ui_open; o; o = o->open_next) (void)ui_cmd(o, "{\"cmd\":\"settle\"}", NULL, 0);
    (void)ui_cmd(c, "{\"cmd\":\"settle\"}", NULL, 0);
}

static inline int ui_check_end(ui_client *c, const char *test, const char *step, const ui_settings *s) {
    return ui_sync(c) == 0 ? ui_check(c, test, step, s) : -1;
}

static inline int ui_check(ui_client *c, const char *test, const char *step, const ui_settings *s) {
    int record = ui_baseline() == 1;
    char name[600];
    ref_path(name, sizeof name, "", test, step, s, "png");
    if (ui_name_taken(name + 1)) { fprintf(stderr, "ui: %s/%s: a screenshot of this name was taken already\n", test, step); return -1; }
    ui_report_add(2, name + 1);
    ui_settle_all(c);
    char *tree = ui_tree(c);
    int w = 0, h = 0;
    uint8_t *px = ui_shot(c, &w, &h);
    if (!tree || !px) { free(tree); free(px); fprintf(stderr, "ui: %s/%s: no tree or frame\n", test, step); return -1; }
    char rt[600], rp[600], ot[600], op[600];
    ref_path(rt, sizeof rt, UI_BASELINE, test, step, s, "tree.json");
    ref_path(rp, sizeof rp, UI_BASELINE, test, step, s, "png");
    ref_path(ot, sizeof ot, "build/ui-out", test, step, s, "tree.json");
    ref_path(op, sizeof op, "build/ui-out", test, step, s, "png");
    int rc = 0;
    if (record) {
        /* What was saved before, if anything: unchanged, nothing to say; new,
         * or different, reported, a changed one's before and after kept. */
        size_t on = 0;
        char *old_tree = read_file(rt, &on);
        int ow = 0, oh = 0;
        uint8_t *old_px = png_read(rp, &ow, &oh);
        char rel[600];
        ref_path(rel, sizeof rel, "", test, step, s, "png");
        if (!old_tree || !old_px) ui_report_add(0, rel + 1);
        else if (strcmp(old_tree, tree) != 0 || ow != w || oh != h || memcmp(old_px, px, (size_t)w * (size_t)h * 4u) != 0) {
            char bt[700], bp[700], at[700], ap[700];
            snprintf(bt, sizeof bt, "%s/%s.before.tree.json", UI_CHANGED, rel + 1);
            snprintf(bp, sizeof bp, "%s/%s.before.png", UI_CHANGED, rel + 1);
            snprintf(at, sizeof at, "%s/%s.after.tree.json", UI_CHANGED, rel + 1);
            snprintf(ap, sizeof ap, "%s/%s.after.png", UI_CHANGED, rel + 1);
            write_file(bt, old_tree, strlen(old_tree));
            png_write(bp, old_px, ow, oh);
            write_file(at, tree, strlen(tree));
            png_write(ap, px, w, h);
            ui_report_add(1, rel + 1);
        }
        free(old_tree); free(old_px);
        rc = write_file(rt, tree, strlen(tree)) || png_write(rp, px, w, h) ? -1 : 0;
    } else {
        size_t n = 0;
        char *want = read_file(rt, &n);
        int rw = 0, rh = 0;
        uint8_t *rpx = png_read(rp, &rw, &rh);
        if (!want || !rpx) { fprintf(stderr, "ui: %s/%s: no baseline frame %s\n", test, step, !want ? rt : rp); rc = -1; }
        else {
            if (strcmp(want, tree) != 0) { fprintf(stderr, "ui: %s/%s: the tree differs from %s\n", test, step, rt); rc = -1; }
            if (rw != w || rh != h || memcmp(rpx, px, (size_t)w * (size_t)h * 4u) != 0) {
                fprintf(stderr, "ui: %s/%s: the frame differs from %s\n", test, step, rp); rc = -1;
            }
        }
        if (rc) {
            write_file(ot, tree, strlen(tree)); png_write(op, px, w, h);
            /* And beside the baseline it differs from, as a capture keeps them,
             * for the run's artifact (docs/details/TESTING.md §2.2c). */
            if (want && rpx) {
                char rel[600], bt[700], bp[700], at[700], ap[700];
                ref_path(rel, sizeof rel, "", test, step, s, "png");
                snprintf(bt, sizeof bt, "%s/%s.before.tree.json", UI_CHANGED, rel + 1);
                snprintf(bp, sizeof bp, "%s/%s.before.png", UI_CHANGED, rel + 1);
                snprintf(at, sizeof at, "%s/%s.after.tree.json", UI_CHANGED, rel + 1);
                snprintf(ap, sizeof ap, "%s/%s.after.png", UI_CHANGED, rel + 1);
                write_file(bt, want, strlen(want)); png_write(bp, rpx, rw, rh);
                write_file(at, tree, strlen(tree)); png_write(ap, px, w, h);
            }
        }
        free(want); free(rpx);
    }
    free(tree); free(px);
    return rc;
}

static inline int ui_move(ui_client *c, int x, int y) {
    char cmd[96];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"move\",\"x\":%d,\"y\":%d}", x, y);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_drag(ui_client *c, int x, int y, int x2, int y2) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"drag\",\"x\":%d,\"y\":%d,\"x2\":%d,\"y2\":%d}", x, y, x2, y2);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_compose(ui_client *c, const char *s, int start) {
    char esc[512], cmd[640];
    size_t o = 0;
    for (const char *p = s; *p && o + 3 < sizeof esc; p++) {
        if (*p == '"' || *p == '\\') esc[o++] = '\\';
        esc[o++] = *p;
    }
    esc[o] = 0;
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"compose\",\"s\":\"%s\",\"start\":%d}", esc, start);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_wheel_ex(ui_client *c, int x, int y, int dx, int dy, int shift) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"wheel\",\"x\":%d,\"y\":%d,\"dx\":%d,\"dy\":%d,\"shift\":%d}", x, y, dx, dy, shift);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_wheel(ui_client *c, int x, int y, int dy) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"wheel\",\"x\":%d,\"y\":%d,\"dy\":%d}", x, y, dy);
    return ui_cmd(c, cmd, NULL, 0);
}

/* A link handed to the running app, as the system hands one to another launch. */
static inline int ui_open_url(ui_client *c, const char *url) {
    char cmd[1200], e[1000];
    size_t o = 0;
    for (const char *p = url; *p && o + 2 < sizeof e; p++) { if (*p == '"' || *p == '\\') e[o++] = '\\'; e[o++] = *p; }
    e[o] = 0;
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"open_url\",\"url\":\"%s\"}", e);
    return ui_cmd(c, cmd, NULL, 0);
}

/* Whether the message box holds `text`. */
static inline int ui_composer_has(ui_client *c, const char *text) {
    char *t = ui_tree(c);
    const char *k = t ? strstr(t, "\"composer\":\"") : NULL;
    int yes = k && strstr(k, text) != NULL;
    free(t);
    return yes;
}

#endif
