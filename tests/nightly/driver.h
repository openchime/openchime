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
 * Key frames are compared with goldens (`ui_check`): build/nightly-store/goldens/,
 * restored from the nightly's artifact, each checked first against
 * tests/nightly/data/goldens.manifest (`ui_goldens_ready`).
 */
#ifndef OC_TEST_UI_DRIVER_H
#define OC_TEST_UI_DRIVER_H

#include <stddef.h>
#include <stdint.h>

#define UI_DAEMON_BIN "build/harness/openchimed"
#define UI_CLIENT_BIN "build/harness/openchime-gui"
#define UI_GOLDENS    "build/nightly-store/goldens"
#define UI_MANIFEST   "tests/nightly/data/goldens.manifest"

/* The daemon: development mode, its users from `users` (name:password:role,
 * ...), its wall clock held at `wall_ms`, its data in a directory of its own.
 * NULL when it did not say it was serving. */
typedef struct ui_daemon ui_daemon;
static inline ui_daemon *ui_daemon_start(const char *users, uint64_t wall_ms);
static inline int        ui_daemon_port(const ui_daemon *d);
static inline void       ui_daemon_stop(ui_daemon *d);

/* The settings a run chooses; a golden belongs to them. */
typedef struct { int dpi, w, h; const char *tz; const char *theme; int textsize; const char *motion; int density; } ui_settings;
/* UI_DEFAULT, below: 96 DPI, 1120x820, UTC, dark, text size 1, motion "on" (as designed; "reduced", "system"), density 1 (cozy; 0 compact). */

/* A client: the harness build of the Linux graphical client, headless unless
 * OC_UI_VISIBLE=1 (which only a person sets), its clock held at `wall_ms`, its
 * home a directory of its own. NULL when it did not start or did not present
 * its token. */
typedef struct ui_client ui_client;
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
static inline int ui_click_id(ui_client *c, const char *id);
static inline int ui_click_xy(ui_client *c, int x, int y);
static inline int ui_key(ui_client *c, const char *key, int ctrl, int shift);
static inline int ui_text(ui_client *c, const char *s);
/* The accessibility tree as JSON (heap; the frame number left out), and the
 * last frame's pixels (heap RGBA). */
static inline char    *ui_tree(ui_client *c);
static inline uint8_t *ui_shot(ui_client *c, int *w, int *h);
/* Whether the tree names `id`, and its name in `name`. */
static inline int ui_tree_has(ui_client *c, const char *id, char *name, size_t cap);

/* Whether the goldens are there to compare with: every file the manifest
 * names, with its hash, and nothing else. 0 ready; -1 not, saying why and
 * that new goldens must be captured. In a baseline run, always 0: there is
 * nothing yet to check. An OC_MODE that is neither mode, always -1. */
static inline int ui_goldens_ready(void);
/* The run's mode, from OC_MODE: `normal` (or unset) compares with the goldens;
 * `baseline` writes them instead. 1 for a baseline run, 0 for a normal one,
 * -1 for anything else, which is refused. */
static inline int ui_baseline(void);
/* Compare the tree and the frame with the goldens <test>/<step>, exactly.
 * In a baseline run, they are written instead. 0 equal (or written); -1 different,
 * saying which on stderr and leaving what was seen under build/ui-out/. */
static inline int ui_check(ui_client *c, const char *test, const char *step, const ui_settings *s);
/* A baseline run: print the manifest of the goldens written, for a person to look
 * over and commit as tests/nightly/data/goldens.manifest. */
static inline void ui_goldens_print_manifest(void);


/* ---- the implementation, inlined: a test folder holds no helper .c ---- */
#include "ocw/protocol.h"
#include "ocn/tls.h"
#include "testenv.h"
#include "testsignin.h"
#include "spng.h"
#include <mbedtls/sha256.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    int     port;
    uint8_t fp[OCN_TLS_FINGERPRINT_LEN];
    char    dir[256];
};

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
    int fd = socket(AF_INET, SOCK_STREAM, 0);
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

static inline ui_daemon *ui_daemon_start(const char *users, uint64_t wall_ms) {
    char bin[1024];
    if (!oc_test_tree_path(UI_DAEMON_BIN, bin, sizeof bin) || access(bin, X_OK) != 0) {
        fprintf(stderr, "ui: no %s (make build builds it)\n", UI_DAEMON_BIN);
        return NULL;
    }
    ui_daemon *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    if (oc_test_mkdtemp("ui-daemon", d->dir, sizeof d->dir) != 0) { free(d); return NULL; }
    char data[400], notify[400], log[400], port_s[16], hport_s[16], wall_s[32];
    snprintf(data, sizeof data, "%s/data", d->dir);
    snprintf(notify, sizeof notify, "%s/notify", d->dir);
    snprintf(log, sizeof log, "%s/daemon.log", d->dir);
    mkdir(data, 0700);
    d->port = oc_test_free_port();
    snprintf(port_s, sizeof port_s, "%d", d->port);
    snprintf(hport_s, sizeof hport_s, "%d", oc_test_free_port());
    snprintf(wall_s, sizeof wall_s, "%llu", (unsigned long long)wall_ms);
    int nfd = ui_notify_socket(notify);
    if (nfd < 0) { ui_daemon_stop(d); return NULL; }
    d->pid = fork();
    if (d->pid == 0) {
        setenv("NOTIFY_SOCKET", notify, 1);
        setenv("OPENCHIME_DATA_DIR", data, 1);
        setenv("OPENCHIME_PORT", port_s, 1);
        setenv("OPENCHIME_HEALTH_PORT", hport_s, 1);
        setenv("OPENCHIME_MODE", "development", 1);
        setenv("OPENCHIME_DEV_LOOPBACK", "on", 1);
        setenv("OPENCHIME_DEV_USERS", users, 1);
        setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);             /* the SYNC barrier */
        setenv("OPENCHIME_HARNESS_WALL_MS", wall_s, 1);
        /* Named, so the screen does not show the address the run meets on. */
        setenv("OPENCHIME_WORKSPACE_NAME", "Harness", 1);
        if (!freopen(log, "w", stdout) || !freopen(log, "a", stderr)) _exit(126);
        execl(bin, bin, (char *)NULL);
        _exit(127);
    }
    int ready = d->pid > 0 && ui_wait_ready(nfd, d->pid);
    close(nfd);
    if (!ready) {
        fprintf(stderr, "ui: the daemon did not start; its log: %s\n", log);
        if (d->pid > 0 && waitpid(d->pid, NULL, WNOHANG) == d->pid) d->pid = 0;
        d->dir[0] = '\0';                      /* kept, for its log */
        ui_daemon_stop(d);
        return NULL;
    }
    if (ui_daemon_pin(d) != 0) { fprintf(stderr, "ui: no certificate from the daemon\n"); ui_daemon_stop(d); return NULL; }
    return d;
}

static inline int ui_daemon_port(const ui_daemon *d) { return d ? d->port : 0; }

static inline void ui_daemon_stop(ui_daemon *d) {
    if (!d) return;
    if (d->pid > 0) { kill(d->pid, SIGTERM); waitpid(d->pid, NULL, 0); }
    if (d->dir[0]) oc_test_rmtree(d->dir);
    free(d);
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
};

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

static inline ui_client *ui_client_start_tokens(const ui_settings *s, uint64_t wall_ms, const char *present, const char *expect) {
    ui_client *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fd = c->lfd = c->pidfd = -1;
    c->lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    if (inet_pton(AF_INET, ui_host(), &a.sin_addr) != 1) { ui_client_stop(c); return NULL; }
    socklen_t al = sizeof a;
    if (c->lfd < 0 || bind(c->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(c->lfd, 1) != 0 ||
        getsockname(c->lfd, (struct sockaddr *)&a, &al) != 0) { ui_client_stop(c); return NULL; }
    char port[16];
    snprintf(port, sizeof port, "%d", ntohs(a.sin_port));
    const char *vis = getenv("OC_UI_VISIBLE");
    int visible = vis && !strcmp(vis, "1");
    char bin[1024];
    if (!oc_test_tree_path(UI_CLIENT_BIN, bin, sizeof bin) || access(bin, X_OK) != 0) {
        fprintf(stderr, "ui: no %s (make build builds it)\n", UI_CLIENT_BIN);
        ui_client_stop(c);
        return NULL;
    }
    char *argv[10] = { bin, "--harness", port, "--harness-token", (char *)present,
                       "--harness-host", (char *)ui_host(), NULL, NULL, NULL };
    if (!visible) argv[7] = "--harness-headless";
    /* A home of its own, so two clients share nothing of a desktop's: no data
     * directory, no configuration, no runtime directory. */
    if (oc_test_mkdtemp("ui-client", c->home, sizeof c->home) != 0) { ui_client_stop(c); return NULL; }
    char e_home[400], e_data[400], e_conf[400], e_cache[400], e_run[400];
    snprintf(e_home, sizeof e_home, "HOME=%s", c->home);
    snprintf(e_data, sizeof e_data, "XDG_DATA_HOME=%s/data", c->home);
    snprintf(e_conf, sizeof e_conf, "XDG_CONFIG_HOME=%s/config", c->home);
    snprintf(e_cache, sizeof e_cache, "XDG_CACHE_HOME=%s/cache", c->home);
    snprintf(e_run, sizeof e_run, "XDG_RUNTIME_DIR=%s", c->home);
    char *envp[] = { e_home, e_data, e_conf, e_cache, e_run, "PATH=/usr/bin:/bin", "LANG=C.UTF-8", NULL };
    /* Shown to a person (OC_UI_VISIBLE=1, theirs alone to set), it needs their display. */
    if (posix_spawn(&c->pid, argv[0], NULL, NULL, argv, visible ? environ : envp) != 0) { c->pid = 0; ui_client_stop(c); return NULL; }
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
            return c;
        }
        if (pf[0].revents & POLLIN) { c->fd = accept(c->lfd, NULL, NULL); break; }
    }
    if (c->fd < 0) { ui_client_stop(c); return NULL; }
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
        return c;
    }
    char cmd[64];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"clock\",\"set_ms\":%llu}", (unsigned long long)wall_ms);
    if (ui_cmd(c, cmd, NULL, 0) != 0 || ui_settings_apply(c, s ? s : &UI_DEFAULT) != 0) { ui_client_stop(c); return NULL; }
    return c;
}

static inline ui_client *ui_client_start(const ui_settings *s, uint64_t wall_ms) {
    char tok[40];
    snprintf(tok, sizeof tok, "t%08x%08x", (unsigned)getpid(), (unsigned)random());
    ui_client *c = ui_client_start_tokens(s, wall_ms, tok, tok);
    if (c && c->gone) { ui_client_stop(c); return NULL; }
    return c;
}

static inline int ui_client_gone(ui_client *c) { return c && c->gone; }

static inline void ui_client_stop(ui_client *c) {
    if (!c) return;
    if (c->fd >= 0) { send_all(c->fd, "{\"cmd\":\"quit\"}\n", 15); close(c->fd); }
    if (c->pidfd >= 0) {
        struct pollfd p1 = { c->pidfd, POLLIN, 0 };
        while (poll(&p1, 1, -1) < 0 && errno == EINTR) {}
        close(c->pidfd);
    }
    client_reap(c);
    if (c->lfd >= 0) close(c->lfd);
    if (c->home[0]) oc_test_rmtree(c->home);
    free(c);
}

static inline int ui_cmd(ui_client *c, const char *json, char *reply, size_t cap) {
    if (!c || c->fd < 0) return -1;
    const char *tr = getenv("OC_UI_TRACE");
    int trace = tr && !strcmp(tr, "1");
    if (trace) fprintf(stderr, "ui> %s\n", json);
    if (send_all(c->fd, json, strlen(json)) != 0 || send_all(c->fd, "\n", 1) != 0) return -1;
    char line[4096];
    if (read_line(c, line, sizeof line) < 0) return -1;
    if (trace) fprintf(stderr, "ui< %s\n", line);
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

static inline int ui_clock_advance(ui_client *c, uint64_t ms) {
    char cmd[64];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"clock\",\"advance_ms\":%llu}", (unsigned long long)ms);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_click_id(ui_client *c, const char *id) {
    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"id\":\"%s\"}", id);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_click_xy(ui_client *c, int x, int y) {
    char cmd[96];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"click\",\"x\":%d,\"y\":%d}", x, y);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_key(ui_client *c, const char *key, int ctrl, int shift) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"key\",\"key\":\"%s\",\"ctrl\":%d,\"shift\":%d}", key, ctrl, shift);
    return ui_cmd(c, cmd, NULL, 0);
}

static inline int ui_text(ui_client *c, const char *s) {
    char cmd[1024], esc[900];
    size_t o = 0;
    for (const char *p = s; *p && o + 3 < sizeof esc; p++) {
        if (*p == '"' || *p == '\\') esc[o++] = '\\';
        esc[o++] = *p;
    }
    esc[o] = '\0';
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

static inline uint8_t *ui_shot(ui_client *c, int *w, int *h) {
    if (!c || c->fd < 0 || send_all(c->fd, "{\"cmd\":\"shot\"}\n", 15) != 0) return NULL;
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

/* ---- goldens ------------------------------------------------------------------ */

static inline int ui_baseline(void) {
    const char *m = getenv("OC_MODE");
    if (!m || !*m || !strcmp(m, "normal")) return 0;
    if (!strcmp(m, "baseline")) return 1;
    return -1;
}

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

static inline void ui_goldens_refuse(const char *why) {
    fprintf(stderr,
            "ui: the goldens cannot be used: %s.\n"
            "ui: new goldens must be captured: OC_MODE=baseline make nightly, look over the frames it\n"
            "ui: writes under %s/, and commit the manifest it prints as %s.\n",
            why, UI_GOLDENS, UI_MANIFEST);
}

static inline int ui_goldens_ready(void) {
    int mode = ui_baseline();
    if (mode < 0) { fprintf(stderr, "ui: OC_MODE is \"%s\": it is normal (compare with the goldens) or baseline (write them)\n", getenv("OC_MODE")); return -1; }
    if (mode) return 0;
    size_t n = 0;
    char *man = read_file(UI_MANIFEST, &n);
    if (!man) { ui_goldens_refuse("no manifest, " UI_MANIFEST); return -1; }
    static char have[512][256];
    int nh = ui_list_files(UI_GOLDENS, "", have, 512, 0);
    qsort(have, (size_t)nh, sizeof have[0], ui_cmp_name);
    int listed = 0, rc = 0;
    char why[1400];
    for (char *line = strtok(man, "\n"); line && !rc; line = strtok(NULL, "\n")) {
        char want[65], name[256];
        if (line[0] == '#' || !line[0]) continue;
        if (sscanf(line, "%64s %255s", want, name) != 2) { snprintf(why, sizeof why, "a manifest line is not \"<sha256> <name>\": %.80s", line); rc = -1; break; }
        listed++;
        char path[600], got[65];
        snprintf(path, sizeof path, "%s/%s", UI_GOLDENS, name);
        if (ui_sha256_file(path, got) != 0) { snprintf(why, sizeof why, "%s is missing", path); rc = -1; }
        else if (strcmp(got, want) != 0) { snprintf(why, sizeof why, "%s is not the golden the manifest names", path); rc = -1; }
    }
    if (!rc && listed == 0) { snprintf(why, sizeof why, "the manifest names no golden"); rc = -1; }
    if (!rc && nh != listed) { snprintf(why, sizeof why, "%s holds %d files and the manifest names %d", UI_GOLDENS, nh, listed); rc = -1; }
    free(man);
    if (rc) ui_goldens_refuse(why);
    return rc;
}

static inline void ui_goldens_print_manifest(void) {
    static char have[512][256];
    int nh = ui_list_files(UI_GOLDENS, "", have, 512, 0);
    qsort(have, (size_t)nh, sizeof have[0], ui_cmp_name);
    printf("ui: the goldens' manifest, for %s:\n", UI_MANIFEST);
    for (int i = 0; i < nh; i++) {
        char path[600], hex[65];
        snprintf(path, sizeof path, "%s/%s", UI_GOLDENS, have[i]);
        if (ui_sha256_file(path, hex) == 0) printf("%s %s\n", hex, have[i]);
    }
}

static inline int ui_check(ui_client *c, const char *test, const char *step, const ui_settings *s) {
    int record = ui_baseline() == 1;
    char *tree = ui_tree(c);
    int w = 0, h = 0;
    uint8_t *px = ui_shot(c, &w, &h);
    if (!tree || !px) { free(tree); free(px); fprintf(stderr, "ui: %s/%s: no tree or frame\n", test, step); return -1; }
    char rt[600], rp[600], ot[600], op[600];
    ref_path(rt, sizeof rt, UI_GOLDENS, test, step, s, "tree.json");
    ref_path(rp, sizeof rp, UI_GOLDENS, test, step, s, "png");
    ref_path(ot, sizeof ot, "build/ui-out", test, step, s, "tree.json");
    ref_path(op, sizeof op, "build/ui-out", test, step, s, "png");
    int rc = 0;
    if (record) {
        rc = write_file(rt, tree, strlen(tree)) || png_write(rp, px, w, h) ? -1 : 0;
    } else {
        size_t n = 0;
        char *want = read_file(rt, &n);
        int rw = 0, rh = 0;
        uint8_t *rpx = png_read(rp, &rw, &rh);
        if (!want || !rpx) { fprintf(stderr, "ui: %s/%s: no golden %s\n", test, step, !want ? rt : rp); rc = -1; }
        else {
            if (strcmp(want, tree) != 0) { fprintf(stderr, "ui: %s/%s: the tree differs from %s\n", test, step, rt); rc = -1; }
            if (rw != w || rh != h || memcmp(rpx, px, (size_t)w * (size_t)h * 4u) != 0) {
                fprintf(stderr, "ui: %s/%s: the frame differs from %s\n", test, step, rp); rc = -1;
            }
        }
        if (rc) { write_file(ot, tree, strlen(tree)); png_write(op, px, w, h); }
        free(want); free(rpx);
    }
    free(tree); free(px);
    return rc;
}

#endif
