/* The nightly suites' shared steps (docs/details/TESTING.md §2.2c): a flow's
 * daemon and clients, the card a person signs in through, the daemon's pages
 * and the wire, the harness keyring, and checks that say what the screen
 * showed when they fail. Header-only; a suite includes it after driver.h. */
#ifndef OC_NIGHTLY_FLOWKIT_H
#define OC_NIGHTLY_FLOWKIT_H

#include <pthread.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "driver.h"
#include "ocn/tls.h"
#include "ocw/protocol.h"
#include "ocw/framebuf.h"
#include "ocd/tts_data.h"
#include "ocd/tts_render.h"

static inline int screen_signin(ui_client *c, const char *user, const char *pass);

#define OCA_HEX_CAP 8192   /* a keyring entry, hex */

/* What `c` shows as text and as named controls, one per line: what a failed
 * check prints, so the failure says what was there. */
static inline void screen_say(ui_client *c) {
    char *t = ui_tree(c);
    printf("    the screen:\n");
    for (const char *p = t; p && (p = strstr(p, "\"name\":\"")); p++) {
        const char *idp = NULL;
        for (const char *q = p; q > t && *q != '{'; q--) if (!strncmp(q, "\"id\":\"", 6)) idp = q;
        int l = (int)strcspn(p + 8, "\"");
        if (idp && idp[6] != '"') printf("      [%.*s] %.*s\n", (int)strcspn(idp + 6, "\""), idp + 6, l, p + 8);
        else printf("      %.*s\n", l, p + 8);
    }
    free(t);
}

/* CHECK, and on failure what `c` showed, so the failure says what was there. */
#define CHECK_SCREEN(c, expr)                                                   \
    do {                                                                        \
        int ok_ = !!(expr);                                                     \
        if (!ok_) screen_say(c);                                                \
        CHECK(ok_);                                                             \
    } while (0)

#define DAY_MS  86400000ull

#define HOUR_MS 3600000ull

/* Whether the database answers `sql` with exactly `want` (rows joined by '\n'). */
static inline int db_is(ui_daemon *d, const char *sql, const char *want) {
    char out[4096];
    if (ui_db(d, sql, out, sizeof out) < 0) { fprintf(stderr, "signin: %s: %s\n", sql, out); return 0; }
    size_t n = strlen(out);
    if (n && out[n - 1] == '\n') out[n - 1] = '\0';
    if (strcmp(out, want)) fprintf(stderr, "signin: %s -> \"%s\", not \"%s\"\n", sql, out, want);
    return !strcmp(out, want);
}

/* How many audit rows of `action` whose detail holds `detail` (NULL: any). */
static inline long long audited(ui_daemon *d, const char *action, const char *detail) {
    char sql[512];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM audit_log WHERE action='%s'%s%s%s", action,
             detail ? " AND detail LIKE '%" : "", detail ? detail : "", detail ? "%'" : "");
    return ui_db_int(d, sql);
}

/* A page sign-in's token and the verifier it is bound to. 0 or -1. */
static inline int page_signin(ui_daemon *d, const char *user, const char *pass, char *tok, size_t tcap, char *ver) {
    char why[256];
    return oc_test_signin("127.0.0.1", ui_daemon_port(d), d->fp, user, pass, tok, tcap, ver, OC_TEST_VERIFIER_CAP,
                          why, sizeof why);
}

/* LOGOUT of this session or all of them, and its result applied: a SYNC on
 * the same connection is answered after the writer's result, or the
 * connection the logout ended closes first. 0 or -1. */
static inline int wire_logout(ui_wire *w, uint8_t scope) {
    uint8_t buf[128];
    ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_logout lo = { scope, { NULL, 0 } };
    if (ocw_encode_logout(&wb, w->version, &lo) != OCW_OK || ui_wire_send(w, buf, wb.len) != 0) return -1;
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    ocw_header h; ocw_rbuf p;
    ui_wire_sync(w, 0, frame, sizeof frame, &h, &p);
    return 0;
}

/* Whether the connection has been closed by the daemon: a read that ends. */
static inline int wire_closed(ui_wire *w) {
    /* A SYNC sent now is answered only by a connection still open: whatever
     * was to close it happened before the step that asked for this returned. */
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    ocw_header h; ocw_rbuf p;
    return ui_wire_sync(w, 0, frame, sizeof frame, &h, &p) < 0;
}

/* The session list as the daemon sends it: how many entries, and the first
 * marked current (its index), into `cur`. -1 when none came. */
static inline int wire_sessions(ui_wire *w, ocw_session_entry *e, uint16_t cap, int *cur) {
    uint8_t buf[64];
    ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    if (ocw_encode_list_sessions(&wb, w->version) != OCW_OK || ui_wire_send(w, buf, wb.len) != 0) return -1;
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    ocw_header hdr; ocw_rbuf p;
    if (ui_wire_until(w, OCW_MSG_SESSION_LIST, frame, sizeof frame, &hdr, &p) != OCW_MSG_SESSION_LIST) return -1;
    uint16_t n = 0;
    if (ocw_decode_session_list(&p, e, cap, &n) != OCW_OK) return -1;
    if (cur) { *cur = -1; for (int i = 0; i < n; i++) if (e[i].current && *cur < 0) *cur = i; }
    return n;
}

/* Every writer job submitted before now done: `w`'s session list goes through
 * the daemon's writer, which takes jobs in order. */
static inline void settle(ui_wire *w) {
    ocw_session_entry e[1];
    wire_sessions(w, e, 1, NULL);
}

/* A started daemon and an alice client signed in through the harness's own
 * shortcut, both at UI_T0; every flow's start. */
typedef struct { ui_daemon *d; ui_client *c[4]; int n; uint64_t now; } flow;

static inline int flow_start(flow *f, const char *const *env) {
    memset(f, 0, sizeof *f);
    f->now = UI_T0;
    f->d = ui_daemon_start_env(UI_USERS, UI_T0, env);
    return f->d ? 0 : -1;
}

static inline ui_client *flow_client(flow *f, const char *user) {
    ui_client *c = ui_client_start(&UI_DEFAULT, UI_T0);
    char pw[64];
    snprintf(pw, sizeof pw, "pw-%s-harness", user);
    if (c && (ui_signin(c, f->d, user, pw) != 0 || ui_sync(c) != 0)) { ui_client_stop(c); c = NULL; }
    if (c && f->n < 4) f->c[f->n++] = c;
    return c;
}

static inline void flow_end(flow *f) {
    for (int i = 0; i < f->n; i++) ui_client_stop(f->c[i]);
    ui_daemon_stop(f->d);
    memset(f, 0, sizeof *f);
}

/* One of the flow's clients ended, as a person quits the app. */
static inline void flow_end_client(flow *f, ui_client *c) {
    for (int i = 0; i < f->n; i++)
        if (f->c[i] == c) {
            ui_client_stop(c);
            f->c[i] = f->c[--f->n];
            return;
        }
}

/* The workspace's name, as people type it: harness.example.test, which a
 * client started by named_client reaches at the daemon (its resolver's
 * `driver:` entry), its certificate judged as a server's out there. */
#define WS_NAME "harness.example.test"

/* A client whose resolver names the flow's daemon WS_NAME. */
static inline ui_client *named_client(flow *f, uint64_t wall_ms) {
    static char env0[200];
    static const char *env[16];
    snprintf(env0, sizeof env0, "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=" WS_NAME "=driver:127.0.0.1:%d", ui_daemon_port(f->d));
    int n = 0;
    env[n++] = env0;
    /* ...beside whatever the flow set for this client (its devices, say). */
    for (const char *const *e = ui_client_env_next; e && *e && n < 15; e++) env[n++] = *e;
    env[n] = NULL;
    ui_client_env_next = env;
    ui_client *c = ui_client_start(&UI_DEFAULT, wall_ms);
    if (c && f->n < 4) f->c[f->n++] = c;
    return c;
}

/* What a person types for the workspace: its name when `c` knows it, else
 * its address. */
static inline void ws_typed(ui_client *c, ui_daemon *d, char *ws, size_t cap) {
    int named = 0;
    for (int i = 0; c && i < c->nenv; i++) named |= !strncmp(c->env[i], "OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE=", 37);
    if (named) snprintf(ws, cap, WS_NAME);
    else snprintf(ws, cap, "127.0.0.1:%d", ui_daemon_port(d));
}

/* Both clocks and every client of the flow moved by `ms`, `step` at a time. */
static inline int flow_advance(flow *f, uint64_t ms, uint64_t step) { f->now += ms; return ui_advance(f->d, f->c, f->n, ms, step); }

/* The daemon's clock alone moved by `ms`. */
static inline int flow_clock(flow *f, uint64_t ms) { f->now += ms; return ui_daemon_clock(f->d, ms); }

/* The flags byte of what the client stored for its workspace in the
 * harness's keyring (secret.h; oca's store: 1 token, 2 trusted
 * certificate, 16 call key, 32 private-DM peers), or -1 when it holds none. */
/* Whether a keyring line's account (`line` up to `tab`) is a workspace's: a
 * name and a port, as every workspace a flow signs in to has. */
static inline int keyring_ws_account(const char *line, const char *tab) {
    /* Every entry the app keeps is a workspace's, under its name or address. */
    return tab > line;
}

static inline int keyring_flags(ui_client *c) {
    char path[512];
    snprintf(path, sizeof path, "%s/harness-keyring", ui_client_home(c));
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[16384];
    int flags = -1;
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (!tab || !keyring_ws_account(line, tab)) continue;
        char hx[3] = { tab[3], tab[4], 0 };
        flags = (int)strtol(hx, NULL, 16);
    }
    fclose(f);
    return flags;
}

/* How many entries the harness's keyring holds for workspaces. */
static inline int keyring_entries(ui_client *c) {
    char path[512];
    snprintf(path, sizeof path, "%s/harness-keyring", ui_client_home(c));
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[16384];
    int n = 0;
    while (fgets(line, sizeof line, f)) { char *tab = strchr(line, '\t'); n += tab && keyring_ws_account(line, tab); }
    fclose(f);
    return n;
}

/* The keyring once the app's own work on it is done (it writes off the frame,
 * after a sign-in or a sign-out): its entries. */
static inline int keyring_synced(ui_client *c) {
    ui_sync(c);
    return keyring_entries(c);
}

/* The client's profile card, then its Active sessions. 1 when it opened. */
static inline int open_sessions(ui_client *c) {
    return ui_click_id(c, "rail.you") == 0 && ui_click_id(c, "menu.65") == 0 && ui_sync(c) == 0 &&
           ui_click_id(c, "selfcard.54") == 0 && ui_sync(c) == 0 && ui_shows(c, "Active sessions");
}

/* A form body for the sign-in page with `user` and `pass`, bound to a fresh challenge. */
static inline void signin_form(char *body, size_t cap, const char *user, const char *pass) {
    char ver[OC_TEST_VERIFIER_CAP], ch[OC_TEST_VERIFIER_CAP], u[2048], pw[4096];
    oc_test_pkce(ver, ch);
    pct(user, u, sizeof u);
    pct(pass, pw, sizeof pw);
    snprintf(body, cap, "redirect_uri=%s&nonce=%s&username=%s&password=%s", REDIRECT, ch, u, pw);
}

/* POST /signin as a browser does, the whole answer in `resp`: its status. */
static inline int signin_post(ui_daemon *d, const char *user, const char *pass, char *resp, size_t cap) {
    char body[16384];
    signin_form(body, sizeof body, user, pass);
    return ui_http(d, "POST", "/signin", "Origin: " ORIGIN "\r\n", FORM, body, resp, cap);
}

/* The card's step 1 with `ws` typed (Advanced options first, for an address). */
static inline int card_workspace(ui_client *c, const char *ws, int advanced) {
    if (advanced && ui_click_id(c, "signin.advanced") != 0) return -1;
    if (ui_click_id(c, "signin.workspace") != 0) return -1;
    ui_key(c, "a", 1, 0);
    ui_key(c, "Backspace", 0, 0);
    return ui_text(c, ws) == 0 && ui_click_id(c, "signin.submit") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* A whole sign-in as a person makes it: the workspace's name, its
 * certificate trusted, Sign in, the browser's page with `user` and `pass`,
 * and back. 0 when the client is signed in. */
static inline int card_signin(ui_client *c, ui_daemon *d, const char *user, const char *pass) {
    char ws[64];
    ws_typed(c, d, ws, sizeof ws);
    if (card_workspace(c, ws, 1) != 0) return -1;
    /* On through the certificate, as often as it is asked (with no keyring it
     * is asked again when the sign-in connects), to the browser and back. */
    return screen_signin(c, user, pass);
}

/* "Trust and connect" pressed, if the app asks it: 0, or -1 when the press failed. */
static inline int trust_asked(ui_client *c) {
    if (!ui_tree_has(c, "modal.button.trust and connect", NULL, 0)) return 0;
    return ui_click_id(c, "modal.button.trust and connect") == 0 && ui_sync(c) == 0 ? 0 : -1;
}

/* Signed in again from the sign-in screen the app shows for its workspace:
 * on through its steps (the workspace, a certificate to trust) until the
 * browser is opened, the browser's page, and back. 0 when signed in. */
static inline int screen_signin(ui_client *c, const char *user, const char *pass) {
    static char resp[65536];
    char url[4096];
    CHECK(ui_platform_clear(c) != NULL);
    ui_sync(c);                                   /* the workspace, if it is still being looked up */
    /* Asked to trust its certificate; then the workspace's screen; and, reached
     * only now, the certificate, and that screen again. */
    if (trust_asked(c) != 0) return -1;
    if (!ui_browser_link(c, url, sizeof url) && (ui_click_id(c, "signin.submit") != 0 || ui_sync(c) != 0 || trust_asked(c) != 0)) return -1;
    if (!ui_browser_link(c, url, sizeof url) && (ui_click_id(c, "signin.submit") != 0 || ui_sync(c) != 0)) return -1;
    if (ui_browser_signin(c, user, pass, resp, sizeof resp) != 200) return -1;
    return ui_sync(c) == 0 && ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0) ? 0 : -1;
}

/* A server of another protocol version: TLS, the client's HELLO read, and a
 * REJECT saying the version is too new; one connection, on a thread of its own. */
typedef struct { int lfd, port; ocn_tls_server srv; pthread_t th; char dir[256]; int mode, accepted, asked;
                 int held[32], n_held; pthread_mutex_t mu; pthread_cond_t cv; } other_version;   /* held: the connections OV_SILENT/OV_HOLD keep open; asked: the sign-ins OV_HOLD has read */

/* What the stand-in does with a HELLO: refuse it as too old (the app is),
 * refuse it as too new (the workspace is older), answer WELCOME with a
 * version the app did not offer, or welcome it and then end the connection
 * with a VERSION_MISMATCH error, as a server whose version changed does. */
enum { OV_APP_TOO_OLD = 0, OV_APP_TOO_NEW, OV_UNOFFERED, OV_CHANGED,
       OV_SILENT,     /* takes the connection and says nothing, not even TLS */
       OV_HOLD };     /* greets, asks how to sign in, then says nothing more */

static inline void other_version_count(other_version *o, int *what) {
    pthread_mutex_lock(&o->mu);
    __atomic_add_fetch(what, 1, __ATOMIC_ACQ_REL);
    pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->mu);
}

/* Until `what` of `o` (its `accepted` or its `asked`) is `n` or more. */
static inline void other_version_until(other_version *o, const int *what, int n) {
    pthread_mutex_lock(&o->mu);
    while (__atomic_load_n(what, __ATOMIC_ACQUIRE) < n) pthread_cond_wait(&o->cv, &o->mu);
    pthread_mutex_unlock(&o->mu);
}

static inline void other_version_keep(other_version *o, int fd) {
    pthread_mutex_lock(&o->mu);
    if (o->n_held < 32) o->held[o->n_held++] = fd;
    pthread_mutex_unlock(&o->mu);
}

static inline void *other_version_main(void *arg) {
    other_version *o = arg;
    for (;;) {                                        /* each connection the app makes, until stopped */
        int fd = accept4(o->lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) return NULL;
        if (o->mode == OV_SILENT) other_version_keep(o, fd);
        other_version_count(o, &o->accepted);
        if (o->mode == OV_SILENT) continue;   /* held open, unanswered */
        ocn_tls_conn conn;
        if (ocn_tls_conn_init(&conn, &o->srv.conf, fd) == 0) {
            ocn_tls_status st;
            do st = ocn_tls_handshake(&conn); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
            uint8_t in[4096];
            size_t k = 0;
            if (st == OCN_TLS_OK) while (ocn_tls_read(&conn, in, sizeof in, &k) == OCN_TLS_WANT_READ) {}
            uint8_t out[512]; ocw_wbuf w; ocw_wbuf_init(&w, out, sizeof out);
            int ok = st == OCN_TLS_OK;
            if (o->mode == OV_APP_TOO_OLD || o->mode == OV_APP_TOO_NEW) {
                ocw_reject rj = { o->mode == OV_APP_TOO_OLD ? OCW_ERR_VERSION_TOO_OLD : OCW_ERR_VERSION_TOO_NEW,
                                  ocw_slice_str("unsupported protocol version") };
                ok = ok && ocw_encode_reject(&w, &rj) == OCW_OK;
            } else {
                ocw_welcome wel = { (uint16_t)(o->mode == OV_UNOFFERED ? OCW_PROTOCOL_VERSION + 1 : OCW_PROTOCOL_VERSION), 0 };
                ok = ok && ocw_encode_welcome(&w, &wel) == OCW_OK;
                if (ok && (o->mode == OV_CHANGED || o->mode == OV_HOLD)) {
                    ocw_auth_challenge ch;
                    memset(&ch, 0, sizeof ch);
                    ch.n_sources = 1;
                    ch.sources[0] = (ocw_auth_source){ ocw_slice_str(OCW_SOURCE_ID_LOCAL), OCW_SOURCE_LOCAL, ocw_slice_str("Password") };
                    ocw_error e = { OCW_ERR_VERSION_MISMATCH, 1, ocw_slice_str("frame"), ocw_slice_str("frame version is not the negotiated one") };
                    ok = ocw_encode_auth_challenge(&w, OCW_PROTOCOL_VERSION, &ch) == OCW_OK &&
                         (o->mode == OV_HOLD || ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK);
                }
            }
            size_t sent = 0;
            while (ok && sent < w.len) { size_t n = 0; if (ocn_tls_write(&conn, out + sent, w.len - sent, &n) != OCN_TLS_OK) break; sent += n; }
            if (o->mode == OV_HOLD) {                 /* the sign-in read, and never answered */
                other_version_keep(o, fd);
                ocn_tls_status got;
                while ((got = ocn_tls_read(&conn, in, sizeof in, &k)) == OCN_TLS_WANT_READ) {}
                if (ok && got == OCN_TLS_OK && k > 0) other_version_count(o, &o->asked);
                continue;
            }
            ocn_tls_conn_free(&conn);
        }
        close(fd);
    }
}

/* The stand-in on loopback `port` (0: one the system picks), its mode `mode`,
 * presenting the certificate in `certdir` (cert.pem, key.pem: a workspace's
 * own, so the app's trust in it holds) or one made for it (NULL). */
static inline int other_version_start_at(other_version *o, int port, int mode, const char *certdir);
static inline int other_version_start(other_version *o) { return other_version_start_at(o, 0, OV_APP_TOO_OLD, NULL); }

static inline int other_version_start_at(other_version *o, int port, int mode, const char *certdir) {
    memset(o, 0, sizeof *o);
    o->mode = mode;
    pthread_mutex_init(&o->mu, NULL);
    pthread_cond_init(&o->cv, NULL);
    char cert[400], key[400];
    if (oc_test_mkdtemp("ui-other", o->dir, sizeof o->dir) != 0) return -1;
    snprintf(cert, sizeof cert, "%s/cert.pem", certdir ? certdir : o->dir);
    snprintf(key, sizeof key, "%s/key.pem", certdir ? certdir : o->dir);
    if (ocn_tls_server_init(&o->srv, cert, key) != 0) return -1;     /* self-signed, made here */
    o->lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    setsockopt(o->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = port ? htons((uint16_t)port) : oc_test_port_for(o->lfd);
    socklen_t al = sizeof a;
    if (bind(o->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(o->lfd, 4) != 0 ||
        getsockname(o->lfd, (struct sockaddr *)&a, &al) != 0) return -1;
    o->port = ntohs(a.sin_port);
    return pthread_create(&o->th, NULL, other_version_main, o) == 0 ? 0 : -1;
}

static inline void other_version_stop(other_version *o) {
    shutdown(o->lfd, SHUT_RDWR);
    close(o->lfd);
    pthread_mutex_lock(&o->mu);
    for (int i = 0; i < o->n_held; i++) shutdown(o->held[i], SHUT_RDWR);   /* as a server that stops */
    pthread_mutex_unlock(&o->mu);
    pthread_join(o->th, NULL);
    for (int i = 0; i < o->n_held; i++) { shutdown(o->held[i], SHUT_RDWR); close(o->held[i]); }
    pthread_mutex_destroy(&o->mu);
    pthread_cond_destroy(&o->cv);
    ocn_tls_server_free(&o->srv);
    oc_test_rmtree(o->dir);
}

/* Whether the screen shows an item named exactly `a` and, next, one named
 * exactly `b`: a label and its value, as a dialog's rows are drawn. */
static inline int ui_shows_row(ui_client *c, const char *a, const char *b) {
    char *t = ui_tree(c);
    char ka[300], kb[300];
    snprintf(ka, sizeof ka, "\"name\":\"%s\"", a);
    snprintf(kb, sizeof kb, "\"name\":\"%s\"", b);
    int found = 0;
    for (const char *p = t; p && !found && (p = strstr(p, ka)); p++) {
        const char *next = strstr(p + strlen(ka), "\"name\":\"");
        found = next && !strncmp(next, kb, strlen(kb));
    }
    free(t);
    return found;
}

/* The id of the open menu's row whose name holds `needle`. 1 when found. */
static inline int menu_id_named(ui_client *c, const char *needle, char *id, size_t cap) {
    char *t = ui_tree(c);
    int found = 0;
    for (const char *p = t; p && !found && (p = strstr(p, "\"id\":\"menu.")); p++) {
        const char *nm = strstr(p, "\"name\":\"");
        const char *end = strchr(p + 1, '}');
        if (nm && end && nm < end && strstr(nm, needle) && strstr(nm, needle) < end) {
            snprintf(id, cap, "%.*s", (int)strcspn(p + 6, "\""), p + 6);
            found = 1;
        }
    }
    free(t);
    return found;
}

/* An invitation minted by `w` (an owner or admin): its token into `tok`. 0 or -1. */
static inline int wire_invite(ui_wire *w, uint8_t role, uint16_t uses, char *tok, size_t cap) {
    uint8_t buf[256]; ocw_wbuf wb; ocw_wbuf_init(&wb, buf, sizeof buf);
    ocw_invite_user iu = { role, { NULL, 0 }, uses };
    if (ocw_encode_invite_user(&wb, w->version, &iu) != OCW_OK || ui_wire_send(w, buf, wb.len) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_invite_created ic;
    if (ui_wire_until(w, OCW_MSG_INVITE_CREATED, fr, sizeof fr, &h, &p) != OCW_MSG_INVITE_CREATED ||
        ocw_decode_invite_created(&p, &ic) != OCW_OK) return -1;
    snprintf(tok, cap, "%.*s", (int)ic.token.len, (const char *)ic.token.ptr);
    return 0;
}

/* The sources the daemon offers a connection before sign-in (AUTH_CHALLENGE). */
static inline int wire_sources(ui_daemon *d, ocw_auth_source *out, int cap, char labels[][96]) {
    ui_wire w;
    if (ui_wire_open(&w, d) != 0) return -1;
    static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p; ocw_auth_challenge ch;
    int n = -1;
    if (ui_wire_until(&w, OCW_MSG_AUTH_CHALLENGE, fr, sizeof fr, &h, &p) == OCW_MSG_AUTH_CHALLENGE &&
        ocw_decode_auth_challenge(&p, &ch) == OCW_OK) {
        n = ch.n_sources < cap ? ch.n_sources : cap;
        for (int i = 0; i < n; i++) {
            out[i] = ch.sources[i];
            if (labels) snprintf(labels[i], 96, "%.*s", (int)ch.sources[i].label.len, (const char *)ch.sources[i].label.ptr);
        }
    }
    ui_wire_close(&w);
    return n;
}

/* The value of the input named `name` in a page, into `out`. 1 when there is one. */
static inline int page_input(const char *page, const char *name, char *out, size_t cap) {
    char k[96];
    snprintf(k, sizeof k, "name=\"%s\" value=\"", name);
    const char *p = page ? strstr(page, k) : NULL;
    if (!p) return 0;
    p += strlen(k);
    snprintf(out, cap, "%.*s", (int)strcspn(p, "\""), p);
    return 1;
}

/* The text between `open` and `close` in a page. */
static inline int page_between(const char *page, const char *open, const char *close, char *out, size_t cap) {
    const char *p = page ? strstr(page, open) : NULL;
    if (!p) return 0;
    p += strlen(open);
    const char *e = strstr(p, close);
    if (!e) return 0;
    snprintf(out, cap, "%.*s", (int)(e - p), p);
    return 1;
}

static inline int page_post(ui_daemon *d, const char *path, const char *body, char *resp, size_t cap) {
    return ui_http(d, "POST", path, "Origin: " ORIGIN "\r\n", FORM, body, resp, cap);
}

/* The harness keyring's entry whose account names `needle`: its hex, or 0. */
static inline int keyring_hex(ui_client *c, const char *needle, char *hex, size_t cap) {
    char path[512];
    snprintf(path, sizeof path, "%s/harness-keyring", ui_client_home(c));
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    static char line[16384];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        if (!strstr(line, needle)) continue;
        snprintf(hex, cap, "%.*s", (int)strcspn(tab + 1, "\r\n"), tab + 1);
        found = 1;
    }
    fclose(f);
    return found;
}

/* The fixed speech engines' data (OPENCHIME_DEV_HARNESS_SPEECH_DATA): a folder
 * with voice.bin and model.bin and the manifest that vouches for them, as a
 * release ships its own. 0 or -1; the folder in `dir`. */
static inline int speech_data(char *dir, size_t cap) {
    if (oc_test_mkdtemp("ui-speech", dir, cap) != 0) return -1;
    static const char *const files[] = { "voice.bin", "model.bin", NULL };
    char p[600], err[200];
    for (int i = 0; files[i]; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, files[i]);
        FILE *f = fopen(p, "wb");
        if (!f) return -1;
        fprintf(f, "harness speech data %d", i);
        fclose(f);
    }
    return ocd_tts_data_write_manifest(dir, OCD_TTS_HARNESS_VERSION, files, err, sizeof err) == 0 ? 0 : -1;
}

/* Where the item `id` is drawn: its centre in x, y. 1 when it is in the tree. */
static inline int ui_center(ui_client *c, const char *id, int *x, int *y) {
    char *t = ui_tree(c), key[160];
    if (!t) return 0;
    snprintf(key, sizeof key, "\"id\":\"%s\"", id);
    const char *p = strstr(t, key);
    int l = 0, tp = 0, r = 0, b = 0, ok = 0;
    if (p) {
        const char *e = strchr(p, '}');
        const char *a = strstr(p, "\"l\":"), *tt = strstr(p, "\"t\":"), *rr = strstr(p, "\"r\":"), *bb = strstr(p, "\"b\":");
        if (a && tt && rr && bb && bb < e) {
            l = atoi(a + 4); tp = atoi(tt + 4); r = atoi(rr + 4); b = atoi(bb + 4);
            ok = 1;
        }
    }
    free(t);
    if (ok) { *x = (l + r) / 2; *y = (tp + b) / 2; }
    return ok;
}

/* `text` shown, the view turned mid-window until it is: 1, or 0 when the view does not have it. */
static inline int ui_shows_scrolled(ui_client *c, const char *text) { return ui_reveal_text(c, 640, 400, -3, text); }

/* A proxy between an app and the daemon, on loopback: TLS to each side (the
 * daemon's own certificate to the app), every frame passed on, and between
 * two of the daemon's frames whatever the flow injects -- an ERROR of its
 * choosing, or bytes that are no frame -- as a workspace that sent them would.
 * One connection at a time, counted. */
typedef struct {
    int lfd, port, accepted;
    ocn_tls_server srv;
    pthread_t th;
    const ui_daemon *d;
    pthread_mutex_t mu;
    uint8_t inject[4096];
    size_t inj_len;
    volatile int cut;                  /* end the current connection */
    int wake[2];                       /* a byte here: something to send, or cut */
    /* What the app asked, in order, across connections: each frame's type, and
     * for each BACKFILL_REQUEST its cursor count and smallest cursor. */
    uint16_t asked[2048];
    int n_asked;
    struct { int n; uint64_t min_after; int conn; } backfills[64];
    int n_backfills, conns;
    uint16_t heard[4096];              /* what the daemon sent, by type */
    int n_heard;
} wsproxy;

/* How often the daemon sent `type`. */
static inline int proxy_heard(wsproxy *x, uint16_t type) {
    pthread_mutex_lock(&x->mu);
    int n = 0;
    for (int i = 0; i < x->n_heard; i++) n += x->heard[i] == type;
    pthread_mutex_unlock(&x->mu);
    return n;
}

/* How often the app asked `type`, on connection `conn` (0: any; connections count from 1). */
static inline int proxy_asked(wsproxy *x, uint16_t type) {
    pthread_mutex_lock(&x->mu);
    int n = 0;
    for (int i = 0; i < x->n_asked; i++) n += x->asked[i] == type;
    pthread_mutex_unlock(&x->mu);
    return n;
}

static inline void proxy_note(wsproxy *x, const uint8_t *fr, size_t fl, int conn) {
    ocw_header h; ocw_rbuf p;
    if (ocw_parse_frame(fr, fl, &h, &p) != OCW_OK) return;
    pthread_mutex_lock(&x->mu);
    if (x->n_asked < 2048) x->asked[x->n_asked++] = h.msg_type;
    if (h.msg_type == OCW_MSG_BACKFILL_REQUEST && x->n_backfills < 64) {
        static ocw_cursor cur[4096];
        uint16_t n = 0;
        if (ocw_decode_backfill_request(&p, cur, 4096, &n) == OCW_OK) {
            uint64_t mn = 0;
            for (uint16_t i = 0; i < n && i < 4096; i++) if (!i || cur[i].after_message_id < mn) mn = cur[i].after_message_id;
            x->backfills[x->n_backfills].n = n;
            x->backfills[x->n_backfills].min_after = mn;
            x->backfills[x->n_backfills].conn = conn;
            x->n_backfills++;
        }
    }
    pthread_mutex_unlock(&x->mu);
}

static inline int proxy_write(ocn_tls_conn *c, const uint8_t *b, size_t n) {
    size_t o = 0;
    while (o < n) {
        size_t k = 0;
        ocn_tls_status st = ocn_tls_write(c, b + o, n - o, &k);
        if (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE) continue;
        if (st != OCN_TLS_OK) return -1;
        o += k;
    }
    return 0;
}

static inline void proxy_serve(wsproxy *x, int cfd) {
    ocn_tls_conn cc, dc;
    ocn_tls_client cli;
    if (ocn_tls_conn_init(&cc, &x->srv.conf, cfd) != 0) return;
    ocn_tls_status st;
    do st = ocn_tls_handshake(&cc); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
    int dfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)x->d->port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    /* The same protocol upstream as the app chose: the app's, or its browser
     * tunnel's pages (http/1.1), which are passed on as they are. */
    const char *sel = st == OCN_TLS_OK ? ocn_tls_alpn_selected(&cc) : NULL;
    int raw = sel && !strcmp(sel, OCW_ALPN_HTTP11);
    const char *alpn[] = { raw ? OCW_ALPN_HTTP11 : OCW_ALPN_PROTO, NULL };
    int ok = st == OCN_TLS_OK && dfd >= 0 && connect(dfd, (struct sockaddr *)&a, sizeof a) == 0 &&
             ocn_tls_client_init_ex(&cli, x->d->fp, alpn) == 0;
    int have_cli = ok;
    ok = ok && ocn_tls_conn_init(&dc, &cli.conf, dfd) == 0;
    int have_dc = ok;
    if (ok) {
        do st = ocn_tls_handshake(&dc); while (st == OCN_TLS_WANT_READ || st == OCN_TLS_WANT_WRITE);
        ok = st == OCN_TLS_OK;
    }
    ocw_framebuf fb, ub;
    ocw_framebuf_init(&fb);
    ocw_framebuf_init(&ub);
    pthread_mutex_lock(&x->mu);
    int conn = ++x->conns;
    pthread_mutex_unlock(&x->mu);
    while (ok && !x->cut) {
        struct pollfd pf[3] = { { cfd, POLLIN, 0 }, { dfd, POLLIN, 0 }, { x->wake[0], POLLIN, 0 } };
        int pend_c = ocn_tls_pending(&cc) > 0, pend_d = ocn_tls_pending(&dc) > 0;
        if (!pend_c && !pend_d && poll(pf, 3, -1) < 0) break;   /* traffic, or woken: no timeout */
        if (pf[2].revents & POLLIN) { char z[64]; if (read(x->wake[0], z, sizeof z) < 0) {} }
        uint8_t buf[4096];
        size_t k = 0;
        if (pend_c || (pf[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            st = ocn_tls_read(&cc, buf, sizeof buf, &k);
            if (st == OCN_TLS_OK && k) {
                if (proxy_write(&dc, buf, k) != 0) break;
                if (!raw && ocw_framebuf_push(&ub, buf, k) == 0) {
                    const uint8_t *fr; size_t fl;
                    while (ocw_framebuf_next(&ub, &fr, &fl) == 1) proxy_note(x, fr, fl, conn);
                }
            }
            else if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) break;
        }
        if (pend_d || (pf[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            st = ocn_tls_read(&dc, buf, sizeof buf, &k);
            if (st == OCN_TLS_OK && k && raw) { if (proxy_write(&cc, buf, k) != 0) break; }
            else if (st == OCN_TLS_OK && k) {
                if (ocw_framebuf_push(&fb, buf, k) != 0) break;
                const uint8_t *fr; size_t fl;
                while (ok && ocw_framebuf_next(&fb, &fr, &fl) == 1) {
                    ocw_header hh; ocw_rbuf pp;
                    if (ocw_parse_frame(fr, fl, &hh, &pp) == OCW_OK) {
                        pthread_mutex_lock(&x->mu);
                        if (x->n_heard < 4096) x->heard[x->n_heard++] = hh.msg_type;
                        pthread_mutex_unlock(&x->mu);
                    }
                    ok = proxy_write(&cc, fr, fl) == 0;
                }
            } else if (st != OCN_TLS_WANT_READ && st != OCN_TLS_WANT_WRITE) break;
        }
        /* Between frames: what the flow asked for. */
        pthread_mutex_lock(&x->mu);
        if (x->inj_len && !raw) { ok = proxy_write(&cc, x->inject, x->inj_len) == 0; x->inj_len = 0; }
        pthread_mutex_unlock(&x->mu);
    }
    ocw_framebuf_free(&fb);
    ocw_framebuf_free(&ub);
    if (have_dc) ocn_tls_conn_free(&dc);
    if (have_cli) ocn_tls_client_free(&cli);
    if (dfd >= 0) close(dfd);
    ocn_tls_conn_free(&cc);
}

static inline void *proxy_main(void *arg) {
    wsproxy *x = arg;
    for (;;) {
        int fd = accept4(x->lfd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) return NULL;
        __atomic_add_fetch(&x->accepted, 1, __ATOMIC_ACQ_REL);
        x->cut = 0;
        proxy_serve(x, fd);
        close(fd);
    }
}

/* The proxy before `d`, presenting its certificate, on [::1] when `v6`. 0 or -1. */
static inline int proxy_start_at(wsproxy *x, const ui_daemon *d, int v6);
static inline int proxy_start(wsproxy *x, const ui_daemon *d) { return proxy_start_at(x, d, 0); }
static inline int proxy_start_at(wsproxy *x, const ui_daemon *d, int v6) {
    memset(x, 0, sizeof *x);
    x->d = d;
    pthread_mutex_init(&x->mu, NULL);
    if (pipe2(x->wake, O_CLOEXEC | O_NONBLOCK) != 0) return -1;
    char cert[400], key[400];
    snprintf(cert, sizeof cert, "%s/cert.pem", ui_daemon_data(d));
    snprintf(key, sizeof key, "%s/key.pem", ui_daemon_data(d));
    if (ocn_tls_server_init(&x->srv, cert, key) != 0) return -1;
    if (v6) {
        x->lfd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
        struct sockaddr_in6 a6; memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6; a6.sin6_addr = in6addr_loopback; a6.sin6_port = oc_test_port_for(x->lfd);
        socklen_t al = sizeof a6;
        if (x->lfd < 0 || bind(x->lfd, (struct sockaddr *)&a6, sizeof a6) != 0 || listen(x->lfd, 4) != 0 ||
            getsockname(x->lfd, (struct sockaddr *)&a6, &al) != 0) return -1;
        x->port = ntohs(a6.sin6_port);
        return pthread_create(&x->th, NULL, proxy_main, x) == 0 ? 0 : -1;
    }
    x->lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = oc_test_port_for(x->lfd);
    socklen_t al = sizeof a;
    if (bind(x->lfd, (struct sockaddr *)&a, sizeof a) != 0 || listen(x->lfd, 4) != 0 ||
        getsockname(x->lfd, (struct sockaddr *)&a, &al) != 0) return -1;
    x->port = ntohs(a.sin_port);
    return pthread_create(&x->th, NULL, proxy_main, x) == 0 ? 0 : -1;
}

/* An ERROR of `code` (`fatal` or not) injected into the daemon's stream. */
static inline void proxy_error(wsproxy *x, uint16_t code, int fatal) {
    pthread_mutex_lock(&x->mu);
    ocw_wbuf w; ocw_wbuf_init(&w, x->inject + x->inj_len, sizeof x->inject - x->inj_len);
    ocw_error e = { code, (uint8_t)fatal, ocw_slice_str("nightly"), ocw_slice_str("injected") };
    if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) x->inj_len += w.len;
    pthread_mutex_unlock(&x->mu);
    if (write(x->wake[1], "e", 1) < 0) {}
}

/* Bytes that are no frame, injected. */
static inline void proxy_garbage(wsproxy *x) {
    pthread_mutex_lock(&x->mu);
    static const uint8_t junk[16] = { 0xff, 0xff, 0xff, 0xff, 0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4, 5, 6, 7, 8 };
    memcpy(x->inject + x->inj_len, junk, sizeof junk);
    x->inj_len += sizeof junk;
    pthread_mutex_unlock(&x->mu);
    if (write(x->wake[1], "g", 1) < 0) {}
}

static inline void proxy_stop(wsproxy *x) {
    x->cut = 1;
    if (write(x->wake[1], "c", 1) < 0) {}
    shutdown(x->lfd, SHUT_RDWR);
    close(x->lfd);
    pthread_join(x->th, NULL);
    close(x->wake[0]); close(x->wake[1]);
    ocn_tls_server_free(&x->srv);
}

/* A client of the flow started with `env`. */
static inline ui_client *env_client(flow *f, const char **env) {
    ui_client_env_next = env;
    ui_client *c = ui_client_start(&UI_DEFAULT, f->now);
    if (c && f->n < 4) f->c[f->n++] = c;
    return c;
}

/* `text` on `c`'s screen once everything under way is done. */
static inline int shows_synced(ui_client *c, const char *text) {
    return ui_sync(c) == 0 && ui_shows(c, text);
}

/* shows_synced for what `also` sends: its own work is done first. */
static inline int shows_synced_with(ui_client *c, ui_client *also, const char *text) {
    return ui_sync(also) == 0 && shows_synced(c, text);
}

/* `text` gone from `c`'s screen once everything under way is done. */
static inline int gone_synced(ui_client *c, const char *text) {
    return ui_sync(c) == 0 && !ui_shows(c, text);
}

/* `c` signed in and connected once everything under way is done. */
static inline int online_synced(ui_client *c) {
    return ui_sync(c) == 0 && ui_tree_has(c, "composer", NULL, 0) && !ui_tree_has(c, "banner.action", NULL, 0);
}

#endif /* OC_NIGHTLY_FLOWKIT_H */
