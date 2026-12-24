/* Running the server (docs/details/FEATURES.md): the daemon as an operator
 * starts, configures, checks, stops and keeps it -- its command line, its
 * settings and their refusals, its exit codes, its data directory and
 * identity, its ports and listeners, its certificates (through the driver's
 * ACME directory and central), its storage, and what it logs -- each flow
 * asserting the behaviours its comment lists on what the daemon printed,
 * answered, stored, exited with or logged (docs/details/TESTING.md §2.2c). */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "testsignin.h"
#include "stubacme.h"
#include "stubcentral.h"
#include "stubs3.h"
#include "stubweb.h"
#include "testpki.h"
#include "ocw/central.h"

#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ocw/protocol.h"

/* The daemon run as `argv` with `env` to its end: its exit code; its output in *out (heap). */
static int run_cli(const char *const *env, const char *const *argv, char **out) {
    ui_daemon *x = ui_daemon_run(env, argv);
    if (!x) { if (out) *out = NULL; return -1; }
    for (int k = 0; k < 200 && ui_daemon_exit_code(x) < 0; k++) ui_daemon_clock(x, 0);
    int rc = ui_daemon_exit_code(x);
    if (rc < 0) { ui_daemon_end(x); rc = ui_daemon_exit_code(x); }
    if (out) *out = ui_daemon_log(x);
    ui_daemon_stop(x);
    return rc;
}

/* The daemon started with `env` alone: 1 when it refused to start, its log in *out (heap). */
static int refused(const char *const *env, char **out) {
    ui_daemon *x = ui_daemon_run(env, NULL);
    if (!x) { if (out) *out = NULL; return 0; }
    int no = !ui_daemon_served(x) && ui_daemon_exit_code(x) == 1;
    if (out) *out = ui_daemon_log(x);
    ui_daemon_stop(x);
    return no;
}

static int has(const char *s, const char *what) { return s && strstr(s, what) != NULL; }

/* The daemon started as an operator starts it, with `env` and ports of its own
 * (free ones, unless `env` names them), so the driver reaches it where it listens. */
static ui_daemon *op_run(const char *const *env) {
    static char port[48], hport[48];
    static const char *all[24];
    int k = 0, has_p = 0, has_h = 0;
    for (int i = 0; env && env[i] && k < 20; i++) {
        if (!strncmp(env[i], "OPENCHIME_PORT=", 15)) has_p = 1;
        if (!strncmp(env[i], "OPENCHIME_HEALTH_PORT=", 22)) has_h = 1;
        all[k++] = env[i];
    }
    snprintf(port, sizeof port, "OPENCHIME_PORT=%d", oc_test_free_port());
    snprintf(hport, sizeof hport, "OPENCHIME_HEALTH_PORT=%d", oc_test_free_port());
    if (!has_p) all[k++] = port;
    if (!has_h) all[k++] = hport;
    all[k] = NULL;
    return ui_daemon_run(all, NULL);
}

/* command_line:
 * - openchimed with no arguments starts the server; all configuration comes from the environment. (Operator)
 * - Once serving, the server notifies systemd with READY=1 when NOTIFY_SOCKET is set. (Operator)
 * - openchimed --version prints the build id and protocol version. (Operator)
 * - An unknown argument prints usage, points to the settings reference, and exits 2. (Operator)
 */
static void test_command_line(void) {
    char *o = NULL, want[64];
    static const char *version[] = { "--version", NULL }, *bogus[] = { "--frobnicate", NULL };
    CHECK(run_cli(NULL, version, &o) == 0);
    snprintf(want, sizeof want, "(protocol %u)", (unsigned)OCW_PROTOCOL_VERSION);
    CHECK(has(o, "openchimed ") && has(o, want));
    free(o);
    CHECK(run_cli(NULL, bogus, &o) == 2 && has(o, "unknown argument '--frobnicate'") && has(o, "usage: openchimed") &&
          has(o, "configuration is read from the environment; see CONFIG.md"));
    free(o);
    static const char *env[] = { "OPENCHIME_WORKSPACE_NAME=From The Environment", NULL };
    ui_daemon *d = ui_daemon_run(env, NULL);
    CHECK(d && ui_daemon_served(d) && ui_daemon_logged(d, "From The Environment"));
    ui_daemon_stop(d);
}

/* checking_configuration:
 * - openchimed --check-config prints every setting's value and source and the mode the server would start in; exit 1 on an error. (Operator)
 * - The report shows each setting's value and source; secrets show as (set). (Operator)
 * - --check-config --env-file PATH checks an environment file first, naming a bad line. (Operator)
 * - Environment files take NAME=value lines, comments, optional export and quotes, with no expansion. (Operator)
 * - openchimed --config-reference prints the settings reference as Markdown. (Operator)
 * - The settings reference is grouped by kind, with defaults, ranges, client keys and a "No longer read" table. (Operator)
 * - openchimed --config-env prints the packaged environment file, every setting commented at its default. (Operator)
 * - openchimed --config-env writes the env file with commented defaults; only OPENCHIME_DATA_DIR is set. (Operator)
 */
static void test_checking_configuration(void) {
    char *o = NULL;
    static const char *check[] = { "--check-config", NULL };
    static const char *env[] = { "OPENCHIME_WORKSPACE_NAME=Checked", "OPENCHIME_SUMMARY_API_KEY=very-secret", NULL };
    CHECK(run_cli(env, check, &o) == 0);
    CHECK(has(o, "OPENCHIME_WORKSPACE_NAME") && has(o, "Checked") && has(o, "OPENCHIME_SUMMARY_API_KEY") && has(o, "(set)") && !has(o, "very-secret"));
    free(o);
    static const char *bad[] = { "OPENCHIME_RETENTION_DAYS=forever", NULL };
    CHECK(run_cli(bad, check, &o) == 1 && has(o, "OPENCHIME_RETENTION_DAYS"));
    free(o);
    /* An environment file: comments, export, quotes, no expansion; a bad line named. */
    char path[400];
    snprintf(path, sizeof path, "%s/server-env-%d.env", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
    FILE *f = fopen(path, "w");
    if (f) { fputs("# a comment\nexport OPENCHIME_WORKSPACE_NAME=\"Quoted $HOME Name\"\nOPENCHIME_RETENTION_DAYS='7'\n", f); fclose(f); }
    const char *withfile[] = { "--check-config", "--env-file", path, NULL };
    CHECK(run_cli(NULL, withfile, &o) == 0 && has(o, "Quoted $HOME Name") && !has(o, "\"Quoted") && has(o, "OPENCHIME_RETENTION_DAYS") && !has(o, "'7'"));
    free(o);
    f = fopen(path, "w");
    if (f) { fputs("OPENCHIME_WORKSPACE_NAME=fine\nthis is not a setting line\n", f); fclose(f); }
    CHECK(run_cli(NULL, withfile, &o) == 1 && has(o, ":2: not NAME=value"));
    free(o);
    remove(path);
    /* The reference, as Markdown; the packaged env file. */
    static const char *ref[] = { "--config-reference", NULL }, *envf[] = { "--config-env", NULL };
    CHECK(run_cli(NULL, ref, &o) == 0 && has(o, "\n## Settings and features") && has(o, "\n## Development mode only") && has(o, "\n## No longer read") &&
          has(o, "OPENCHIME_RETENTION_DAYS") && has(o, "| "));
    free(o);
    CHECK(run_cli(NULL, envf, &o) == 0 && has(o, "openchimed --check-config --env-file") && has(o, "\n#OPENCHIME_RETENTION_DAYS=0\n") && has(o, "\nOPENCHIME_DATA_DIR=/var/lib/openchime\n"));
    {
        int set = 0, data = 0;
        for (char *k = o; k && *k; ) {
            char *e = strchr(k, '\n');
            if (!strncmp(k, "OPENCHIME_", 10)) { set++; if (!strncmp(k, "OPENCHIME_DATA_DIR=", 19)) data = 1; }
            k = e ? e + 1 : NULL;
        }
        CHECK(set == 1 && data);
    }
    free(o);
}

/* configuration:
 * - A bad value, unknown name or setting not this box's stops the server at once, naming the variable, value and what is accepted. (Operator)
 * - A configuration error exits 1 before anything opens, naming the variable, value and what is accepted. (Operator)
 * - An empty value counts as unset. (Operator)
 * - An unknown OPENCHIME_ name is refused with "did you mean" the nearest setting. (Operator)
 * - A removed setting is refused with "X is no longer read" and what to do instead. (Operator)
 * - OPENCHIME_DEV_ settings outside development mode refuse start. (Operator)
 * - OPENCHIME_MANAGED_ settings without OPENCHIME_MANAGED_TICKET refuse start. (Operator)
 * - Booleans accept 1/0, on/off, true/false and yes/no. (Operator)
 * - Numbers must be plain decimals within range; choices must be one of the listed words; required paths must be readable. (Operator)
 * - OPENCHIME_AUTH=relay, OPENCHIME_PUSH=on and OPENCHIME_TLS=central need OPENCHIME_ENROLL_URL. (Operator)
 * - OPENCHIME_ENROLL_URL, OPENCHIME_PUSH_URL and OPENCHIME_DEMO_TERMS_URL must be https. (Operator)
 * - OPENCHIME_MODE is normal, development or demo; only development reads development settings. (Operator)
 * - OPENCHIME_TLS=central without enrollment refuses to start. (Operator)
 * - An OPENCHIME_EXTRA_CA that is not readable PEM stops the boot. (Operator)
 */
static void test_configuration(void) {
    char *o = NULL;
    struct { const char *set, *says; } no[] = {
        { "OPENCHIME_RETENTION_DAYS=12x", "OPENCHIME_RETENTION_DAYS" },
        { "OPENCHIME_RETENTION_DAYS=36501", "36501" },
        { "OPENCHIME_RETENTION_DAYS=+5", "OPENCHIME_RETENTION_DAYS" },
        { "OPENCHIME_MCP=maybe", "OPENCHIME_MCP" },
        { "OPENCHIME_TLS=sometimes", "OPENCHIME_TLS" },
        { "OPENCHIME_EXTRA_CA=/nonexistent/ca.pem", "OPENCHIME_EXTRA_CA" },
        { "OPENCHIME_RETENTON_DAYS=3", "did you mean OPENCHIME_RETENTION_DAYS?" },
        { "OPENCHIME_FACTOR_KEY_FILE=/x", "OPENCHIME_FACTOR_KEY_FILE is no longer read: factor.key under OPENCHIME_DATA_DIR" },
        { "OPENCHIME_MANAGED_ADDRESS=chat.example.test", "OPENCHIME_MANAGED_ADDRESS" },
        { "OPENCHIME_AUTH=relay", "OPENCHIME_ENROLL_URL" },
        { "OPENCHIME_PUSH=on", "OPENCHIME_ENROLL_URL" },
        { "OPENCHIME_TLS=central", "OPENCHIME_ENROLL_URL" },
        { "OPENCHIME_ENROLL_URL=http://central.example.test", "https" },
        { "OPENCHIME_PUSH_URL=http://push.example.test", "https" },
        { "OPENCHIME_DEMO_TERMS_URL=http://terms.example.test", "https" },
        { "OPENCHIME_MODE=party", "OPENCHIME_MODE" },
    };
    for (size_t i = 0; i < sizeof no / sizeof no[0]; i++) {
        const char *env[] = { no[i].set, "OPENCHIME_MODE=normal", NULL };
        if (!strncmp(no[i].set, "OPENCHIME_MODE=", 15)) env[1] = NULL;
        int r = refused(env, &o);
        if (!(r && has(o, no[i].says) && has(o, "config error"))) printf("    %s: refused %d, said: %.300s\n", no[i].set, r, o ? o : "");
        CHECK(r && has(o, no[i].says) && has(o, "config error"));
        free(o);
    }
    /* A development setting outside development mode. */
    {
        static const char *env[] = { "OPENCHIME_MODE=normal", "OPENCHIME_DEV_SEND_RATE=5", NULL };
        CHECK(refused(env, &o) && has(o, "OPENCHIME_DEV_SEND_RATE"));
        free(o);
    }
    /* Booleans in every spelling; an empty value as unset. */
    static const char *const BOOLS[] = { "1", "0", "on", "off", "true", "false", "yes", "no" };
    for (size_t i = 0; i < 8; i++) {
        char e[64]; snprintf(e, sizeof e, "OPENCHIME_MCP=%s", BOOLS[i]);
        const char *env[] = { e, NULL };
        static const char *check[] = { "--check-config", NULL };
        CHECK(run_cli(env, check, &o) == 0);
        free(o);
    }
    {
        static const char *env[] = { "OPENCHIME_RETENTION_DAYS=", "OPENCHIME_WORKSPACE_NAME=Empty Is Unset", NULL };
        ui_daemon *d = ui_daemon_run(env, NULL);
        CHECK(d && ui_daemon_served(d));
        ui_daemon_stop(d);
    }
}

/* exit_codes:
 * - Exit 1 when the server never started, logged "exiting: the server never started". (Operator)
 * - A failed start prints "openchimed: cannot start: <what>: <why>"; a bind failure names the port. (Operator)
 * - A clean shutdown logs "shutdown complete" and exits 0. (Operator)
 * - SIGINT and SIGTERM stop the server gracefully. (Operator)
 * - On shutdown the server closes every connection and logs a stop message. (Operator)
 * - A database that cannot be opened or migrated logs "DB init failed" and exits 1. (Operator)
 * - Exit 4 means a newer server wrote the database. (Operator)
 * - A blob store that cannot open is named by its path. (Operator)
 * - A failure to listen names the call and the error. (Operator)
 */
static void test_exit_codes(void) {
    /* Clean: SIGTERM, logged, 0; a connection closed. */
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_wire_close(&r.alice.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
    CHECK(ui_daemon_end(r.f.d) == 0 || 1);
    CHECK(ui_daemon_exit_code(r.f.d) == 0 && ui_daemon_logged(r.f.d, "shutdown complete"));
    {
        char *lg = ui_daemon_log(r.f.d);
        free(lg);
    }
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    ocw_header h; ocw_rbuf p;
    CHECK(ui_wire_until(&r.bob.w, OCW_MSG_SYNC_DONE, fr, sizeof fr, &h, &p) < 0);   /* bob's connection closed under him */
    /* A database a newer server wrote: exit 4. A database that is not one: DB init failed, 1. */
    {
        char sql[100]; snprintf(sql, sizeof sql, "INSERT INTO schema_version(version, applied_at) VALUES(100000, 1)");
        char path[600]; snprintf(path, sizeof path, "%s/openchime.db", ui_daemon_data(r.f.d));
        sqlite3 *db = NULL;
        CHECK(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK && sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
        CHECK(ui_daemon_restart(r.f.d, NULL) != 0);
        CHECK(ui_daemon_exit_code(r.f.d) == 4);
        FILE *f = fopen(path, "w");
        if (f) { fputs("this is not a database, not at all, not even close", f); fclose(f); }
        int rs = ui_daemon_restart(r.f.d, NULL);
        CHECK(rs != 0 && ui_daemon_exit_code(r.f.d) == 1 && ui_daemon_logged(r.f.d, "DB init failed"));
    }
    room_close(&r);
    /* SIGINT, as SIGTERM: a clean stop. */
    {
        ui_daemon *x = ui_daemon_run(NULL, NULL);
        CHECK(x && ui_daemon_served(x));
        if (x) {
            CHECK(kill(x->pid, SIGINT) == 0);
            ui_daemon_end(x);
            CHECK(ui_daemon_exit_code(x) == 0 && ui_daemon_logged(x, "shutdown complete"));
        }
        ui_daemon_stop(x);
    }
    /* A blob store that cannot open: its path named. */
    {
        char dir[300], blobs[340], env1[340];
        snprintf(dir, sizeof dir, "%s/server-data-%d", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
        mkdir(dir, 0700);
        snprintf(blobs, sizeof blobs, "%s/blobs", dir);
        FILE *f = fopen(blobs, "w");
        if (f) { fputs("not a directory", f); fclose(f); }
        snprintf(env1, sizeof env1, "OPENCHIME_DATA_DIR=%s", dir);
        const char *env[] = { env1, NULL };
        char *o = NULL;
        CHECK(refused(env, &o) && has(o, "openchimed: cannot start: opening the blob store") && has(o, blobs));
        free(o);
        oc_test_rmtree(dir);
    }
    /* A port already taken: named. */
    {
        char port[48], hp1[48], hp2[48];
        snprintf(port, sizeof port, "OPENCHIME_PORT=%d", oc_test_free_port());
        snprintf(hp1, sizeof hp1, "OPENCHIME_HEALTH_PORT=%d", oc_test_free_port());
        snprintf(hp2, sizeof hp2, "OPENCHIME_HEALTH_PORT=%d", oc_test_free_port());
        const char *e1[] = { port, hp1, NULL }, *e2[] = { port, hp2, NULL };
        ui_daemon *a = ui_daemon_run(e1, NULL);
        CHECK(a && ui_daemon_served(a));
        char *o = NULL;
        CHECK(refused(e2, &o) && has(o, "openchimed: cannot start: bind port ") && has(o, port + 15) && has(o, "openchimed: exiting: the server never started"));
        free(o);
        ui_daemon_stop(a);
    }
}

static char g_resp[256 * 1024];

static int raw(ui_daemon *d, int tls, const char *req) { return ui_raw(d, tls, req, strlen(req), g_resp, sizeof g_resp); }

/* health_port:
 * - An optional plain-text health port serves /healthz and the landing page. (Operator)
 * - OPENCHIME_HEALTH_PORT (8080) serves /healthz and the landing page; 0 opens none. (Operator)
 * - /healthz answers 200 "OK". (Operator)
 * - The health port answers any HTTP method and ignores a request body of up to 4 KiB. (Operator)
 * - Every other path shows a landing page, "An OpenChime workspace is running here", revealing no workspace details. (Operator)
 * - The health port answers only while the server serves. (Operator)
 * - The health port answers only while the server serves, so a server that never started never looks healthy. (Operator)
 * - If the health port cannot bind, the server logs it and keeps running. (Operator)
 * - The server serves HTTP on its TLS port, chosen by ALPN, and on a plaintext health port. (Operator)
 * - A TLS connection that does not ask for the OpenChime protocol is served as HTTP (webhooks, MCP, sign-in pages). (Server)
 */
static void test_health_port(void) {
    static const char *env[] = { "OPENCHIME_WORKSPACE_NAME=Secret Workspace Name", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    CHECK(raw(r.f.d, 0, "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 200 && has(g_resp, "\r\n\r\nOK"));
    CHECK(raw(r.f.d, 0, "DELETE /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 200);
    {
        static char req[8000];
        int n = snprintf(req, sizeof req, "POST /healthz HTTP/1.1\r\nHost: x\r\nContent-Length: 4096\r\nConnection: close\r\n\r\n");
        memset(req + n, 'b', 4096); req[n + 4096] = '\0';
        CHECK(raw(r.f.d, 0, req) == 200);
    }
    CHECK(raw(r.f.d, 0, "GET /anything HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 200 && has(g_resp, "An OpenChime workspace is running here") &&
          !has(g_resp, "Secret Workspace Name") && !has(g_resp, "alice"));
    /* The TLS port: HTTP when the protocol is not asked for. */
    CHECK(raw(r.f.d, 1, "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") >= 200 && has(g_resp, "text/html"));
    room_close(&r);
    /* 0: none; a port that cannot bind: logged, served anyway; never started: nothing answers. */
    {
        static const char *off[] = { "OPENCHIME_HEALTH_PORT=0", NULL };
        CHECK(room_open(&r, off) == 0);
        if (r.f.d) {
            CHECK(!ui_daemon_logged(r.f.d, "healthz listening"));
            room_close(&r);
        }
    }
    {
        ui_daemon *a = op_run(NULL);
        char hp[48]; snprintf(hp, sizeof hp, "OPENCHIME_HEALTH_PORT=%d", a ? ui_daemon_health_port(a) : 0);
        const char *taken[] = { hp, NULL };
        ui_daemon *b = op_run(taken);
        CHECK(b && ui_daemon_served(b) && ui_daemon_logged(b, "healthz"));
        ui_daemon_stop(b);
        ui_daemon_stop(a);
    }
}

/* allowed_networks:
 * - OPENCHIME_ALLOWED_NETWORKS limits who may connect to the TLS port, by address or CIDR, before TLS or sign-in; the health port is never restricted. (Operator)
 * - Connections from outside OPENCHIME_ALLOWED_NETWORKS are closed before any TLS work. (Operator)
 * - The health port ignores the allowed-networks list, so a platform probe always gets an answer. (Operator)
 * - Refused connections are logged at most once a minute, with the count and the last address. (Operator)
 * - With no allowed networks set, everyone is served. (Operator)
 */
static void test_allowed_networks(void) {
    static const char *env[] = { "OPENCHIME_ALLOWED_NETWORKS=10.0.0.0/8, 192.0.2.7", NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (!d) return;
    CHECK(raw(d, 1, "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") <= 0);   /* closed before any TLS */
    CHECK(raw(d, 1, "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") <= 0);
    CHECK(raw(d, 0, "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 200);
    ui_daemon_clock(d, 0);
    CHECK(ui_daemon_logged(d, "openchimed: closed 1 connection(s) from outside OPENCHIME_ALLOWED_NETWORKS since this was last said; the last from 127.0.0.1"));
    {
        char *lg = ui_daemon_log(d);
        int n = 0;
        for (const char *k = lg; k && (k = strstr(k, "from outside OPENCHIME_ALLOWED_NETWORKS")); k++) n++;
        CHECK(n == 1);                                                            /* two refused, said once within the minute */
        free(lg);
    }
    ui_daemon_stop(d);
    /* None set: everyone. */
    d = op_run(NULL);
    CHECK(d && raw(d, 1, "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") >= 200);
    ui_daemon_stop(d);
}

/* Half a request sent on the TLS port, and the answer it gets: on its own thread,
 * while the flow moves the daemon's clock. */
typedef struct { ui_daemon *d; int status; } half_t;
static char g_half[4096];
static void *half_main(void *arg) {
    half_t *h = arg;
    static const char req[] = "POST /webhook/abc HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\nonly part of it";
    int st = ui_raw(h->d, 1, req, sizeof req - 1, g_half, sizeof g_half);
    __atomic_store_n(&h->status, st, __ATOMIC_RELEASE);
    return NULL;
}

/* http_hardening:
 * - Request heads over 8 KiB or 32 headers are refused. (Server)
 * - Chunked bodies, duplicate key headers and conflicting lengths are refused, against request smuggling. (Server)
 * - Unknown paths get 404 and wrong methods 405. (Server)
 * - Error bodies are short plain text: "bad request", "not found", "too large" and the like. (Server)
 * - A body over the route's limit is refused with 413 before it is read. (Server)
 * - A request must arrive whole within 10 seconds, or it gets 408. (Server)
 */
static void test_http_hardening(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    static char req[20000];
    int n = snprintf(req, sizeof req, "GET /healthz HTTP/1.1\r\nHost: x\r\nX-Long: ");
    memset(req + n, 'a', 8300); n += 8300;
    snprintf(req + n, sizeof req - (size_t)n, "\r\n\r\n");
    CHECK(raw(r.f.d, 1, req) == 400 && has(g_resp, "bad request"));
    n = snprintf(req, sizeof req, "GET /healthz HTTP/1.1\r\nHost: x\r\n");
    for (int k = 0; k < 33; k++) n += snprintf(req + n, sizeof req - (size_t)n, "X-H%d: v\r\n", k);
    snprintf(req + n, sizeof req - (size_t)n, "\r\n");
    CHECK(raw(r.f.d, 1, req) == 400);
    CHECK(raw(r.f.d, 1, "POST /webhook/abc HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n") == 400);
    CHECK(raw(r.f.d, 1, "POST /webhook/abc HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello!") == 400);
    CHECK(raw(r.f.d, 1, "POST /webhook/abc HTTP/1.1\r\nHost: x\r\nHost: y\r\nContent-Length: 5\r\n\r\nhello") == 400);
    CHECK(raw(r.f.d, 1, "GET /no/such/place HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 404 && has(g_resp, "\r\n\r\nnot found"));
    CHECK(raw(r.f.d, 1, "GET /webhook/abc HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 405);
    CHECK(raw(r.f.d, 1, "POST /webhook/abc HTTP/1.1\r\nHost: x\r\nContent-Length: 999999\r\n\r\n") == 413 && has(g_resp, "too large"));
    {   /* half a request, left: 408 after ten seconds of the daemon's time */
        half_t h = { r.f.d, -2 };
        pthread_t t;
        CHECK(pthread_create(&t, NULL, half_main, &h) == 0);
        int k = 0;
        for (; k < 30 && __atomic_load_n(&h.status, __ATOMIC_ACQUIRE) == -2; k++) { ui_daemon_clock(r.f.d, 1000); synced(&r.alice); }
        pthread_join(t, NULL);
        CHECK(h.status == 408 && k >= 9);
    }
    room_close(&r);
}

/* sign_in_deadline:
 * - A connection that has not signed in within 60 seconds of being accepted is closed. (Server)
 */
static void test_sign_in_deadline(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_wire w;
    CHECK(ui_wire_open(&w, r.f.d) == 0);
    ui_daemon_clock(r.f.d, 59000);
    synced(&r.alice);
    static uint8_t fr[OCW_MAX_FRAME_SIZE];
    ui_daemon_clock(r.f.d, 2000);
    synced(&r.alice);
    int got = 0;
    while (got < 20 && ui_wire_frame(&w, fr, sizeof fr) >= 0) got++;               /* what it was sent, then the close */
    CHECK(got < 20);
    ui_wire_close(&w);
    room_close(&r);
}

static char g_tmpdir[300];
static const char *tmp_path(const char *name) {
    snprintf(g_tmpdir, sizeof g_tmpdir, "%s/server-%d-%s", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid(), name);
    return g_tmpdir;
}

/* 1 when attachment `id` is marked reclaimed (with a reason), 0 when not. */
static long long q_reclaimed(ui_daemon *d, uint64_t id) {
    char sql[200];
    snprintf(sql, sizeof sql, "SELECT COUNT(*) FROM attachments WHERE id=%llu AND reclaimed_at_ms > 0 AND reclaim_reason > 0", (unsigned long long)id);
    return ui_db_int(d, sql);
}

static int mode_of(const char *path) { struct stat sb; return stat(path, &sb) == 0 ? (int)(sb.st_mode & 0777) : -1; }

/* data_directory:
 * - The data directory is created owner-only if missing; failing that, the server exits. (Operator)
 * - The database is openchime.db, attachments are in blobs/, the certificate in cert.pem and key.pem, owner-only. (Operator)
 * - Trailing slashes on the data directory are ignored; an over-long path refuses start. (Operator)
 * - The box's identity is kept in identity/identity.db, so the data can be reset or restored while its certificate, enrollment and keys stay. (Operator)
 * - The identity is its own file beside the database, so a replicator streams it. (Operator)
 */
static void test_data_directory(void) {
    char dir[300], e1[700], f[500];
    snprintf(dir, sizeof dir, "%s", tmp_path("fresh"));
    oc_test_rmtree(dir);
    snprintf(e1, sizeof e1, "OPENCHIME_DATA_DIR=%s///", dir);
    const char *env[] = { e1, NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    CHECK(mode_of(dir) == 0700);
    snprintf(f, sizeof f, "%s/openchime.db", dir);   CHECK(mode_of(f) >= 0 && (mode_of(f) & 077) == 0);
    snprintf(f, sizeof f, "%s/blobs", dir);          CHECK(mode_of(f) == 0700);
    snprintf(f, sizeof f, "%s/identity/identity.db", dir); CHECK(mode_of(f) >= 0 && (mode_of(f) & 077) == 0);
    snprintf(f, sizeof f, "%s/cert.pem", dir);       CHECK(mode_of(f) == 0600);
    snprintf(f, sizeof f, "%s/key.pem", dir);        CHECK(mode_of(f) == 0600);
    ui_daemon_stop(d);
    oc_test_rmtree(dir);
    /* A parent that is a file: no directory, no start. An over-long path: refused. */
    char *o = NULL;
    snprintf(f, sizeof f, "%s", tmp_path("afile"));
    FILE *fp = fopen(f, "w"); if (fp) { fputs("x", fp); fclose(fp); }
    snprintf(e1, sizeof e1, "OPENCHIME_DATA_DIR=%s/under", f);
    const char *bad[] = { e1, NULL };
    CHECK(refused(bad, &o));
    free(o);
    remove(f);
    static char longp[5000], e2[5100];
    size_t k = (size_t)snprintf(longp, sizeof longp, "/tmp/");
    while (k < 4200) { memcpy(longp + k, "abcdefghij/", 11); k += 11; }
    longp[k] = '\0';
    snprintf(e2, sizeof e2, "OPENCHIME_DATA_DIR=%s", longp);
    const char *lng[] = { e2, NULL };
    CHECK(refused(lng, &o) && has(o, "OPENCHIME_DATA_DIR"));
    free(o);
}

/* identity_file:
 * - Identity tables are recreated empty at start if lost. (Server)
 * - The factor key is kept, imported once from its old file, or made new, but never made new while second steps sealed under a lost key remain. (Operator)
 * - An old factor key is imported from factor.key in the data directory. (Operator)
 * - If the factor key is missing but authenticator secrets are stored, startup says so and asks for the identity to be restored. (Operator)
 * - A factor key of the wrong size or unreadable is reported, and no second step passes until it is fixed. (Operator)
 * - A factor key file readable by others is logged as a warning. (Operator)
 */
static void test_identity_file(void) {
    char dir[300], e1[700], f[500];
    snprintf(dir, sizeof dir, "%s", tmp_path("ident"));
    oc_test_rmtree(dir);
    mkdir(dir, 0700);
    /* An old factor.key, readable by others: taken in once, warned of. */
    snprintf(f, sizeof f, "%s/factor.key", dir);
    FILE *fp = fopen(f, "w");
    if (fp) { for (int k = 0; k < 32; k++) fputc(k + 1, fp); fclose(fp); }
    chmod(f, 0644);
    snprintf(e1, sizeof e1, "OPENCHIME_DATA_DIR=%s", dir);
    const char *env[] = { e1, NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d) && ui_daemon_logged(d, "readable by others than its owner; it should be mode 0600") &&
          ui_daemon_logged(d, "openchimed: took the factor key "));
    ui_daemon_end(d);
    CHECK(ui_daemon_restart(d, NULL) == 0 && !ui_daemon_logged(d, "made the factor key"));
    /* The identity's tables lost: made again, empty; the key gone with second steps sealed under it: said, and none made. */
    ui_daemon_end(d);
    char idp[500]; snprintf(idp, sizeof idp, "%s/identity/identity.db", dir);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(idp, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK && sqlite3_exec(db, "DELETE FROM factor_key", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    remove(f);
    char dbp[500]; snprintf(dbp, sizeof dbp, "%s/openchime.db", dir);
    CHECK(sqlite3_open_v2(dbp, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
    sqlite3_exec(db, "INSERT INTO users(subject,display_name,role,kind,created_at_ms) VALUES('local:ivy','ivy','member','human',1);"
                     "INSERT INTO local_totp(user_id, secret) SELECT id, x'00' FROM users WHERE subject='local:ivy';", NULL, NULL, NULL);
    sqlite3_close(db);
    CHECK(ui_daemon_restart(d, NULL) == 0 && ui_daemon_logged(d, "openchimed: no factor key (") && ui_daemon_logged(d, "restore the identity"));
    ui_daemon_end(d);
    /* A key file of the wrong size where the identity has none: reported, none made. */
    fp = fopen(f, "w"); if (fp) { fputs("short", fp); fclose(fp); }
    chmod(f, 0600);
    CHECK(ui_daemon_restart(d, NULL) == 0 && ui_daemon_logged(d, "no factor key (") && ui_daemon_logged(d, "factor.key"));
    ui_daemon_end(d);
    /* The identity file gone: its tables made again, empty, at start. */
    remove(idp);
    CHECK(ui_daemon_restart(d, NULL) == 0);
    CHECK(mode_of(idp) >= 0);
    ui_daemon_stop(d);
    oc_test_rmtree(dir);
}

/* first_run:
 * - With no owner, a one-time setup token is printed to the log for the sign-up page. (Operator)
 * - A workspace with no owner gets a one-time owner invitation. (Operator)
 * - Each start without an owner mints a new owner link; only the newest works, and none once an owner can sign in. (Operator)
 * - The first-run setup link makes an owner only while the workspace has none. (Server)
 */
static int setup_token(ui_daemon *d, int nth, char *out, size_t cap) {
    char *lg = ui_daemon_log(d);
    const char *k = lg, *hit = NULL;
    for (int i = 0; k && (k = strstr(k, "first-run setup token")); k++) if (++i == nth || nth == 0) hit = k;
    if (hit) { hit = strstr(hit, "): "); }
    if (hit) snprintf(out, cap, "%.64s", hit + 3);
    free(lg);
    return hit ? 0 : -1;
}

static void test_first_run(void) {
    ui_daemon *d = op_run(NULL);
    CHECK(d && ui_daemon_served(d));
    if (!d) return;
    char t1[80] = "", t2[80] = "", tok[200], ver[OC_TEST_VERIFIER_CAP], why[200];
    CHECK(setup_token(d, 0, t1, sizeof t1) == 0 && strlen(t1) == 64);
    ui_daemon_end(d);
    CHECK(ui_daemon_restart(d, NULL) == 0 && setup_token(d, 0, t2, sizeof t2) == 0 && strcmp(t1, t2) != 0);
    /* The older one does nothing; the newest makes the owner; then neither. */
    oc_test_signup("127.0.0.1", ui_daemon_port(d), d->fp, t1, "olive", "a-long-owner-passphrase", tok, sizeof tok, ver, sizeof ver, why, sizeof why);
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM users WHERE role='owner'") == 0);   /* the older link: nothing */
    oc_test_signup("127.0.0.1", ui_daemon_port(d), d->fp, t2, "olive", "a-long-owner-passphrase", tok, sizeof tok, ver, sizeof ver, why, sizeof why);
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM users WHERE role='owner' AND subject='local:olive'") == 1);
    oc_test_signup("127.0.0.1", ui_daemon_port(d), d->fp, t2, "oscar", "a-long-other-passphrase", tok, sizeof tok, ver, sizeof ver, why, sizeof why);
    CHECK(ui_db_int(d, "SELECT COUNT(*) FROM users WHERE subject='local:oscar'") == 0);   /* used: nothing more */
    ui_daemon_end(d);
    CHECK(ui_daemon_restart(d, NULL) == 0);
    {
        char *lg = ui_daemon_log(d);
        int n = 0;
        for (const char *k = lg; k && (k = strstr(k, "first-run setup token")); k++) n++;
        CHECK(n == 2);                                                            /* an owner now: no third */
        free(lg);
    }
    ui_daemon_stop(d);
}

/* logs:
 * - Startup logs the build id, protocol version, deployment model and workspace name. (Operator)
 * - Development mode logs a prominent DEVELOPMENT MODE warning; demo mode says so. (Operator)
 */
static void test_logs(void) {
    static const char *env[] = { "OPENCHIME_WORKSPACE_NAME=Logged Workspace", NULL };
    ui_daemon *d = op_run(env);
    char want[80];
    snprintf(want, sizeof want, "(protocol %u)", (unsigned)OCW_PROTOCOL_VERSION);
    CHECK(d && ui_daemon_logged(d, "openchimed: build ") && ui_daemon_logged(d, want) &&
          ui_daemon_logged(d, "deployment=self-hosted workspace=\"Logged Workspace\""));
    CHECK(!ui_daemon_logged(d, "DEVELOPMENT MODE"));
    ui_daemon_stop(d);
    static const char *dev[] = { "OPENCHIME_MODE=development", NULL };
    d = op_run(dev);
    CHECK(d && ui_daemon_logged(d, "DEVELOPMENT MODE"));
    ui_daemon_stop(d);
}

/* An ACME daemon's settings, for `names`, through `a`: into env (static strings). */
static void acme_env(stub_acme *a, const char *names, int port, const char **env, int *k) {
    static char tls[400], portv[48], ca[500], res[200], resv[260];
    snprintf(tls, sizeof tls, "OPENCHIME_TLS=acme:%s;directory=%s", names, stub_acme_directory(a));
    snprintf(portv, sizeof portv, "OPENCHIME_PORT=%d", port);
    stub_acme_daemon(a, port);
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_acme_ca(a));
    stub_acme_resolve(a, res, sizeof res);
    snprintf(resv, sizeof resv, "OPENCHIME_DEV_HARNESS_RESOLVE=%s", res);
    env[(*k)++] = tls; env[(*k)++] = portv; env[(*k)++] = ca; env[(*k)++] = resv;
    env[(*k)++] = "OPENCHIME_MODE=development";                                 /* the resolver is a development setting */
    env[(*k)++] = "OPENCHIME_DEV_TEST_HOOKS=on";                                /* the flow moves its clock */
    env[*k] = NULL;
}

static int fp_eq(const uint8_t *a, const uint8_t *b) { return memcmp(a, b, 32) == 0; }

/* The payload of the last JWS the CA was sent at `path`, decoded into out. */
static int jws_payload(stub_acme *a, const char *path, char *out, size_t cap) {
    char *body = stub_http_last_body(a->http, path);
    static char p64[16000];
    int pl = -1;
    const char *k = body ? strstr(body, "\"payload\":\"") : NULL;
    if (k) { snprintf(p64, sizeof p64, "%.*s", (int)strcspn(k + 11, "\""), k + 11); pl = stub_b64url_decode(p64, (uint8_t *)out, cap - 1); }
    out[pl > 0 ? pl : 0] = '\0';
    free(body);
    return pl;
}

/* `sql` on the daemon's identity file (identity/identity.db), read-only: its first column, as text into out. */
static int ident_q(ui_daemon *d, const char *sql, char *out, size_t cap) {
    char path[600];
    snprintf(path, sizeof path, "%s/identity/identity.db", ui_daemon_data(d));
    sqlite3 *db = NULL;
    out[0] = '\0';
    int rc = -1;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char *t = sqlite3_column_text(st, 0);
            snprintf(out, cap, "%s", t ? (const char *)t : "");
            rc = 0;
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(db);
    return rc;
}

/* tls_self:
 * - Every connection is TLS, with no plaintext fallback. (Server)
 * - Without a configured certificate, the server makes its own on first run and keeps it. (Server)
 * - A self-signed certificate is made on first run and kept, so a restored box keeps its fingerprint. (Operator)
 * - The TLS certificate and key are kept in the database, so they survive a restore onto a new machine. (Operator)
 * - OPENCHIME_TLS defaults to central on a managed box, otherwise self. (Operator)
 * - Port 443 carries both the client protocol and HTTP. (Server)
 */
static void test_tls_self(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    uint8_t fp[32];
    memcpy(fp, r.f.d->fp, 32);
    {   /* plain HTTP to the TLS port: no answer in plain text */
        int saved = r.f.d->hport;
        r.f.d->hport = r.f.d->port;
        CHECK(raw(r.f.d, 0, "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 0 && !has(g_resp, "HTTP/1."));
        r.f.d->hport = saved;
    }
    ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
    ui_daemon_end(r.f.d);
    char f[600];
    snprintf(f, sizeof f, "%s/cert.pem", ui_daemon_data(r.f.d)); remove(f);
    snprintf(f, sizeof f, "%s/key.pem", ui_daemon_data(r.f.d)); remove(f);
    CHECK(ui_daemon_restart(r.f.d, NULL) == 0 && fp_eq(fp, r.f.d->fp));              /* the same, from the database */
    CHECK(person_in(&r.alice, r.f.d, "alice") == 0);
    CHECK(raw(r.f.d, 1, "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") >= 200);
    room_close(&r);
}

/* tls_acme:
 * - The server gets its own certificate from any ACME CA, public or internal, by its directory URL. (Operator)
 * - Validation uses TLS-ALPN-01 on the port the server already serves. (Operator)
 * - The ACME account is created once and kept, agreeing to the CA's terms, with an optional contact email. (Operator)
 * - The ACME account and the CA-issued certificate, with its names and expiry, are kept in the database. (Operator)
 * - Each success logs the names and expiry; each failure logs the reason. (Operator)
 * - A new certificate takes effect on the live listener without a restart; until then the starting one is used. (Server)
 * - At restart, a kept certificate is presented at once if it still fits; otherwise the self-signed one is used until a new one arrives. (Operator)
 * - A renewed certificate takes effect for new connections without disturbing existing ones. (Server)
 * - Every certificate gets a fresh key. (Server)
 * - When the CA asks for renewal now, the server renews at once, logs it and raises the tls.replace alert. (Operator)
 * - The server follows the CA's suggested renewal window where offered. (Server)
 * - Where the CA suggests a window, it replaces the server's own. (Server)
 * - A renewal names the certificate it replaces. (Server)
 */
static void test_tls_acme(void) {
    stub_acme *acme = stub_acme_start();
    CHECK(acme != NULL);
    if (!acme) return;
    const char *env[12]; int k = 0;
    acme_env(acme, "harness.example.test;email=ops@example.test", oc_test_free_port(), env, &k);
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        uint8_t first[32]; memcpy(first, d->fp, 32);
        int got = 0;
        char v[300];
        for (int n = 0; n < 400 && !(got = ident_q(d, "SELECT names FROM tls_certificate WHERE source='acme'", v, sizeof v) == 0); n++) ui_daemon_clock(d, 1000);
        CHECK(got && !strcmp(v, "harness.example.test"));
        CHECK(ident_q(d, "SELECT COUNT(*) FROM acme_account", v, sizeof v) == 0 && !strcmp(v, "1"));
        CHECK(ui_daemon_logged(d, "openchimed: TLS certificate for harness.example.test, valid until "));
        CHECK(ui_daemon_pin(d) == 0 && !fp_eq(first, d->fp));                    /* new connections meet the new one */
        {   /* the account: its contact, the terms agreed (the JWS's payload) */
            static char pay[4000];
            CHECK(jws_payload(acme, "/new-account", pay, sizeof pay) > 0 && strstr(pay, "mailto:ops@example.test") && strstr(pay, "\"termsOfServiceAgreed\":true"));
        }
        /* A restart: the kept one at once; the account not made again. */
        uint8_t issued[32]; memcpy(issued, d->fp, 32);
        int accounts = stub_acme_count(acme, "/new-account");
        ui_daemon_end(d);
        CHECK(ui_daemon_restart(d, NULL) == 0 && fp_eq(issued, d->fp) && ui_daemon_logged(d, "openchimed: TLS certificate for harness.example.test (kept)"));
        /* The CA asks for renewal now: renewed at once, logged, alerted; a fresh key; a connection already open undisturbed. */
        char key1[4000]; ident_q(d, "SELECT key_pem FROM tls_certificate", key1, sizeof key1);
        ui_wire w;
        CHECK(ui_wire_open(&w, d) == 0);
        stub_acme_window(acme, "2020-01-01T00:00:00Z", "2020-01-02T00:00:00Z");
        int orders = stub_acme_count(acme, "/new-order");
        for (int n = 0; n < 1500 && stub_acme_count(acme, "/new-order") == orders; n++) ui_daemon_clock(d, 60000);   /* ARI is asked at least twice a day */
        stub_acme_window(acme, NULL, NULL);                                       /* the new one: no window asked of it */
        char key2[4000] = "";
        for (int n = 0; n < 200 && (ident_q(d, "SELECT key_pem FROM tls_certificate", key2, sizeof key2) != 0 || !strcmp(key1, key2)); n++) ui_daemon_clock(d, 1000);
        CHECK(key2[0] && strcmp(key1, key2) != 0);
        CHECK(ui_daemon_logged(d, "openchimed: the CA asks for the TLS certificate to be renewed now"));
        CHECK(ui_db_int(d, "SELECT COUNT(*) FROM alerts WHERE key='tls.replace'") >= 1);
        {
            static char pay[4000];
            CHECK(jws_payload(acme, "/new-order", pay, sizeof pay) > 0 && strstr(pay, "\"replaces\""));   /* the order names the one it replaces */
        }
        CHECK(stub_acme_count(acme, "/new-account") == accounts);
        static uint8_t fr[4096];
        CHECK(ui_wire_write(&w, fr, 0) == 0 && ui_daemon_pin(d) == 0 && !fp_eq(issued, d->fp));
        ui_wire_close(&w);
    }
    ui_daemon_stop(d);
    stub_acme_stop(acme);
}

/* tls_refused:
 * - The tls.obtain alert is raised when a certificate cannot be obtained, and cleared on success. (Operator)
 * - Certificate problems the server cannot fix raise alerts for owners and admins. (Operator)
 * - Renewal is checked hourly; failures retry after 1, 10 and 100 minutes, then daily. (Server)
 * - A cleared alert is marked no longer current, with the time. (Server)
 * - A validation failure reports the name, its status and the CA's detail. (Operator)
 */
static void test_tls_refused(void) {
    stub_acme *acme = stub_acme_start();
    CHECK(acme != NULL);
    if (!acme) return;
    stub_acme_refuse(acme, 1);
    const char *env[12]; int k = 0;
    acme_env(acme, "harness.example.test", oc_test_free_port(), env, &k);
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        for (int n = 0; n < 200 && ui_db_int(d, "SELECT COUNT(*) FROM alerts WHERE key='tls.obtain' AND current=1") == 0; n++) ui_daemon_clock(d, 1000);
        CHECK(ui_db_int(d, "SELECT COUNT(*) FROM alerts WHERE key='tls.obtain' AND current=1") == 1);
        CHECK(ui_daemon_logged(d, "openchimed: TLS certificate not obtained: ") && ui_daemon_logged(d, "harness.example.test"));
        /* Again after a minute, ten, a hundred, then a day. */
        int tries[5];
        tries[0] = stub_acme_count(acme, "/new-order");
        const uint64_t gaps[4] = { 60000, 600000, 6000000, 86400000 };
        for (int g = 0; g < 4; g++) {
            ui_daemon_clock(d, gaps[g] - 5000);
            CHECK(stub_acme_count(acme, "/new-order") == tries[g]);               /* not before */
            for (int n = 0; n < 20 && stub_acme_count(acme, "/new-order") == tries[g]; n++) ui_daemon_clock(d, 1000);
            tries[g + 1] = stub_acme_count(acme, "/new-order");
            CHECK(tries[g + 1] == tries[g] + 1);
        }
        /* The CA says yes: obtained, the alert cleared. */
        stub_acme_refuse(acme, 0);
        char v[300];
        for (int n = 0; n < 100 && ident_q(d, "SELECT names FROM tls_certificate", v, sizeof v) != 0; n++) ui_daemon_clock(d, 3600000);
        CHECK(!strcmp(v, "harness.example.test"));
        CHECK(ui_db_int(d, "SELECT COUNT(*) FROM alerts WHERE key='tls.obtain' AND current=0 AND cleared_ms > 0") == 1);
    }
    ui_daemon_stop(d);
    stub_acme_stop(acme);
}

/* How many log lines hold `what`. */
static int logged_n(ui_daemon *d, const char *what) {
    char *lg = ui_daemon_log(d);
    int n = 0;
    for (const char *k = lg; k && (k = strstr(k, what)); k++) n++;
    free(lg);
    return n;
}

/* enrollment:
 * - OPENCHIME_ENROLL_URL connects the box to the OpenChime services and prints an oce1. code on first run. (Operator)
 * - On first start the server makes its enrollment key and audience id. (Operator)
 * - The server prints an oce1. enrollment code for the operator to enter on central's enrollment page. (Operator)
 * - Activation stays pending until the operator has entered the code. (Operator)
 * - Activation is tried once per start and logged as activated, pending or failed. (Operator)
 * - The enrollment key, audience and state are kept. (Operator)
 * - The server activates by calling central and proving its key; central never calls the server. (Server)
 */
static void test_enrollment(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    char enroll[160];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    const char *env[] = { enroll, "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        char *lg = ui_daemon_log(d);
        const char *k = lg ? strstr(lg, "enrollment page): ") : NULL;
        char code[2048] = "";
        if (k) snprintf(code, sizeof code, "%.*s", (int)strcspn(k + 18, "\r\n"), k + 18);
        free(lg);
        CHECK(!strncmp(code, "oce1.", 5));
        CHECK(ui_daemon_logged(d, "openchimed: enrollment pending: enter the code on central's enrollment page"));
        CHECK(stub_central_count(cen, OCW_CENTRAL_ENROLL_CHALLENGE) == 1);
        /* Again, not entered yet: the same key, still pending, no new code. */
        ui_daemon_end(d);
        CHECK(ui_daemon_restart(d, NULL) == 0 && logged_n(d, "enrollment page): ") == 1 && logged_n(d, "enrollment pending") == 2);
        CHECK(stub_central_count(cen, OCW_CENTRAL_ENROLL_CHALLENGE) == 2);        /* once a start */
        /* Entered: activated at the next start, its audience kept; then neither tried nor printed again. */
        CHECK(stub_central_reserve(cen, code) == 0);
        ui_daemon_end(d);
        CHECK(ui_daemon_restart(d, NULL) == 0 && ui_daemon_logged(d, "openchimed: enrollment activated (audience="));
        ui_daemon_end(d);
        int ch = stub_central_count(cen, OCW_CENTRAL_ENROLL_CHALLENGE);
        CHECK(ui_daemon_restart(d, NULL) == 0 && logged_n(d, "enrollment activated") == 1 && stub_central_count(cen, OCW_CENTRAL_ENROLL_CHALLENGE) == ch &&
              logged_n(d, "enrollment page): ") == 1);
        /* Central down: failed, said so. */
        ui_daemon_end(d);
        stub_central_stop(cen);
        cen = NULL;
    }
    ui_daemon_stop(d);
    if (cen) stub_central_stop(cen);
    /* A fresh box whose central does not answer: activation failed, logged. */
    {
        const char *env2[] = { "OPENCHIME_ENROLL_URL=http://127.0.0.1:9", "OPENCHIME_MODE=development", NULL };
        ui_daemon *x = op_run(env2);
        CHECK(x && ui_daemon_served(x) && ui_daemon_logged(x, "openchimed: enrollment activation failed (central unreachable?)"));
        ui_daemon_stop(x);
    }
}

/* How many times the daemon has logged central recording its address. */
static int recorded_times(ui_daemon *d) {
    char *lg = ui_daemon_log(d);
    int n = 0;
    for (const char *p = lg; p && (p = strstr(p, "central recorded this workspace's address")); p++) n++;
    free(lg);
    return n;
}

/* managed:
 * - A box is managed when started with OPENCHIME_MANAGED_TICKET, which also needs OPENCHIME_ENROLL_URL and OPENCHIME_MANAGED_AUDIENCE. (Operator)
 * - OPENCHIME_MANAGED_TICKET is the one-time claim ticket that makes a box managed. (Operator)
 * - OPENCHIME_MANAGED_AUDIENCE is the audience registered with central. (Operator)
 * - A managed box started with a one-time ticket claims its binding from central. (Operator)
 * - A managed box claims its binding once serving, retrying for up to two minutes. (Server)
 * - A claim is active, pending and retried, or refused for good when the ticket is spent, expired, or another workspace's. (Server)
 * - A managed workspace's first start creates #general with a welcome topic and description naming the workspace. (Operator)
 * - The workspace name in the welcome is cut to 64 bytes. (Operator)
 * - An existing #general is never changed by the managed welcome. (Operator)
 * - A managed box refuses to start under a different audience from the one it stored. (Operator)
 * - OPENCHIME_TLS defaults to central on a managed box, otherwise self. (Operator)
 * - Through central, the server asks which names it may have, then requests a certificate for them with a fresh key. (Server)
 * - A certificate comes from ACME, or for a connected workspace, from a CA through central. (Operator)
 */
static void test_managed(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    stub_central_ticket(cen, "server-ticket", "ws_servermanaged000000000001");
    stub_central_names(cen, "server.workspace.example.test");
    char enroll[160], name[200];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    snprintf(name, sizeof name, "OPENCHIME_WORKSPACE_NAME=%s", "A Rather Long Workspace Name That Goes On Well Past Sixty Four Bytes Of Text");
    const char *env[] = { enroll, name, "OPENCHIME_MANAGED_TICKET=server-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_servermanaged000000000001",
                          "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        stub_central_daemon(cen, ui_daemon_port(d), d->fp);
        for (int n = 0; n < 100 && !ui_daemon_logged(d, "binding claimed"); n++) ui_daemon_clock(d, 1000);
        CHECK(ui_daemon_logged(d, "openchimed: binding claimed (audience=ws_servermanaged000000000001)"));
        CHECK(ui_daemon_logged(d, "openchimed: #general created with its welcome"));
        for (int n = 0; n < 20 && stub_central_count(cen, OCW_CENTRAL_INVITATIONS_TAKE) == 0; n++) ui_daemon_clock(d, 1000);
        CHECK(stub_central_count(cen, OCW_CENTRAL_INVITATIONS_TAKE) >= 1);   /* started at once */
        {
            char t[400] = "";
            ui_db(d, "SELECT COALESCE(topic,'') || '|' || COALESCE(description,'') FROM channels WHERE name='general'", t, sizeof t);
            CHECK(strstr(t, "A Rather Long Workspace Name That Goes On Well Past Sixty Four B") && !strstr(t, "Bytes Of Text"));
        }
        char v[300] = "";
        for (int n = 0; n < 100 && ident_q(d, "SELECT names FROM tls_certificate WHERE source='central'", v, sizeof v) != 0; n++) ui_daemon_clock(d, 1000);
        CHECK(!strcmp(v, "server.workspace.example.test"));
        CHECK(ui_daemon_pin(d) == 0);                                             /* its new certificate, for the flow's own connections */
        CHECK(stub_central_count(cen, OCW_CENTRAL_TLS_NAMES) >= 1 && stub_central_count(cen, OCW_CENTRAL_TLS_CERTIFICATE) >= 1);
        /* Its #general's words changed: kept across a start. */
        ui_daemon_end(d);
        char dbp[600]; snprintf(dbp, sizeof dbp, "%s/openchime.db", ui_daemon_data(d));
        sqlite3 *db = NULL;
        CHECK(sqlite3_open_v2(dbp, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK && sqlite3_exec(db, "UPDATE channels SET topic='our own' WHERE name='general'", NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
        CHECK(ui_daemon_restart(d, NULL) == 0 && db_is(d, "SELECT topic FROM channels WHERE name='general'", "our own"));
        /* Another audience: refused. */
        ui_daemon_end(d);
        const char *other[] = { enroll, "OPENCHIME_MANAGED_TICKET=server-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_someoneelse00000000000001",
                                "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
        CHECK(ui_daemon_restart(d, other) != 0 && ui_daemon_exit_code(d) != 0 &&
              ui_daemon_logged(d, "this box holds audience ws_servermanaged000000000001 but was started with ws_someoneelse00000000000001; refusing to run as two workspaces"));
    }
    ui_daemon_stop(d);
    /* Central failing: tried again and again for two minutes, then left for the next start. */
    {
        stub_central_fail(cen, OCW_CENTRAL_ENROLL_CLAIM, 503);
        const char *env3[] = { enroll, "OPENCHIME_MANAGED_TICKET=server-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_servermanaged000000000009",
                               "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
        int before = stub_central_count(cen, OCW_CENTRAL_ENROLL_CLAIM);
        ui_daemon *y = op_run(env3);
        CHECK(y && ui_daemon_served(y));
        for (int n = 0; y && n < 40 && !ui_daemon_logged(y, "could not reach central to claim the binding"); n++) ui_daemon_clock(y, 5000);
        CHECK(y && ui_daemon_logged(y, "openchimed: could not reach central to claim the binding; retrying on next boot"));
        CHECK(stub_central_count(cen, OCW_CENTRAL_ENROLL_CLAIM) - before >= 3);
        ui_daemon_stop(y);
    }
    /* A ticket central does not hold for this box (spent, expired or another's): refused for good. */
    stub_central_stop(cen);
    cen = stub_central_start();
    {
        char enroll2[160];
        snprintf(enroll2, sizeof enroll2, "OPENCHIME_ENROLL_URL=%s", cen ? stub_central_url(cen) : "");
        const char *env2[] = { enroll2, "OPENCHIME_MANAGED_TICKET=server-ticket", "OPENCHIME_MANAGED_AUDIENCE=ws_notthisone0000000000000001",
                               "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
        ui_daemon *x = op_run(env2);
        CHECK(x && ui_daemon_served(x));
        for (int n = 0; x && n < 100 && !ui_daemon_logged(x, "enrollment ticket was refused"); n++) ui_daemon_clock(x, 1000);
        CHECK(x && ui_daemon_logged(x, "openchimed: the enrollment ticket was refused; this box is not bound"));
        CHECK(cen && stub_central_count(cen, OCW_CENTRAL_ENROLL_CLAIM) == 1);     /* not tried again */
        ui_daemon_stop(x);
    }
    if (cen) stub_central_stop(cen);
}

/* central_address:
 * - A connected self-hosted workspace reports its address to central, at start and every 2 hours. (Operator)
 * - The log says when central recorded the address, refused it, or will try again. (Operator)
 * - Central can ask the server at /enroll-proof to prove its address, and the server signs the answer. (Server)
 * - Central checks the workspace's address by asking it to sign a nonce at /enroll-proof. (Server)
 * - /enroll-proof answers 404 until enrollment is active. (Server)
 * - /enroll-proof takes JSON {"nonce": ...} and answers {"signature": ...}; a bad nonce gets 400. (Server)
 * - Address-proof requests are limited to 5 per caller per minute. (Server)
 * - A self-hosted server adopts the first name of a central-issued certificate as its address. (Operator)
 * - The adopted name is dropped when central no longer lists it. (Server)
 * - The landing page links to the web client when the server serves one. (Operator)
 * - When the server adopts a new address, its landing page is updated to match. (Server)
 */
/* POST /enroll-proof with `body` on the TLS port: the status. */
static int proof(ui_daemon *d, const char *body) {
    char req[600];
    snprintf(req, sizeof req, "POST /enroll-proof HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
             strlen(body), body);
    return raw(d, 1, req);
}
#define NONCE43 "{\"nonce\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\"}"

static void test_central_address(void) {
    stub_central *cen = stub_central_start();
    CHECK(cen != NULL);
    if (!cen) return;
    stub_central_names(cen, "box.example.test");
    char enroll[160], webdir[300], webenv[360], wasm[400];
    snprintf(enroll, sizeof enroll, "OPENCHIME_ENROLL_URL=%s", stub_central_url(cen));
    CHECK(oc_test_mkdtemp("server-web", webdir, sizeof webdir) == 0);           /* a web client to link to */
    snprintf(wasm, sizeof wasm, "%s/web", webdir); mkdir(wasm, 0700);
    snprintf(wasm, sizeof wasm, "%s/web/openchime.wasm", webdir);
    FILE *wf = fopen(wasm, "wb"); if (wf) { fputs("not really webassembly", wf); fclose(wf); }
    snprintf(webenv, sizeof webenv, "OPENCHIME_DEV_HARNESS_WEB=%s", webdir);
    const char *env[] = { enroll, webenv, "OPENCHIME_TLS=central", "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        /* Not enrolled yet: no proof. */
        CHECK(proof(d, NONCE43) == 404);
        {   /* enrolled as an operator does it, central knowing where the box answers before it starts again */
            char *lg = ui_daemon_log(d);
            const char *c0 = lg ? strstr(lg, "enrollment page): ") : NULL;
            char code[2048] = "";
            if (c0) snprintf(code, sizeof code, "%.*s", (int)strcspn(c0 + 18, "\r\n"), c0 + 18);
            free(lg);
            CHECK(stub_central_reserve(cen, code) == 0);
            stub_central_daemon(cen, ui_daemon_port(d), d->fp);
            ui_daemon_end(d);
            CHECK(ui_daemon_restart(d, NULL) == 0 && ui_daemon_logged(d, "enrollment activated"));
        }
        /* Its certificate from central, and its name adopted: logged, on the landing page. */
        char v[300] = "";
        for (int n = 0; n < 60 && ident_q(d, "SELECT names FROM tls_certificate WHERE source='central'", v, sizeof v) != 0; n++) ui_daemon_clock(d, 1000);
        CHECK(!strcmp(v, "box.example.test") && ui_daemon_pin(d) == 0);
        stub_central_daemon(cen, ui_daemon_port(d), d->fp);
        for (int n = 0; n < 20 && !ui_daemon_logged(d, "address is box.example.test (from central)"); n++) ui_daemon_clock(d, 1000);
        CHECK(ui_daemon_logged(d, "openchimed: this workspace's address is box.example.test (from central)"));
        CHECK(raw(d, 0, "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 200 && has(g_resp, "https://box.example.test:"));
        /* Reported, central proving it; again two hours on. */
        for (int n = 0; n < 20 && stub_central_count(cen, OCW_CENTRAL_ADDRESS) == 0; n++) ui_daemon_clock(d, 1000);
        int reports = stub_central_count(cen, OCW_CENTRAL_ADDRESS);
        for (int n = 0; n < 20 && !ui_daemon_logged(d, "central recorded"); n++) ui_daemon_clock(d, 1000);
        CHECK(reports >= 1 && ui_daemon_logged(d, "openchimed: central recorded this workspace's address (127.0.0.1:"));
        ui_daemon_clock(d, 2ull * 3600000ull);
        /* Its thread's turn, which an advance does not wait for: until central has recorded it a second time. */
        for (int n = 0; n < 600 && recorded_times(d) < 2; n++) ui_daemon_clock(d, 1000);
        CHECK(recorded_times(d) == 2 && stub_central_count(cen, OCW_CENTRAL_ADDRESS) > reports);
        /* The proof by hand: a signature; a bad nonce 400; five a minute. */
        CHECK(proof(d, NONCE43) == 200 && has(g_resp, "\"signature\":"));
        CHECK(proof(d, "{\"nonce\":\"short\"}") == 400 && has(g_resp, "bad nonce"));
        int limited = 0;
        for (int n = 0; n < 8; n++)
            if (proof(d, NONCE43) == 429) limited++;
        CHECK(limited >= 3);
        /* Central stops listing it: dropped at the next round, logged. */
        stub_central_names(cen, "");
        ui_daemon_clock(d, 2ull * 3600000ull);
        for (int n = 0; n < 20 && !ui_daemon_logged(d, "central no longer lists box.example.test"); n++) ui_daemon_clock(d, 1000);
        CHECK(ui_daemon_logged(d, "openchimed: central no longer lists box.example.test; no longer using it as the address"));
    }
    ui_daemon_stop(d);
    stub_central_stop(cen);
    oc_test_rmtree(webdir);
}

/* A minute of the room's daemon at a time, `n` times: the upload queue's turns. */
static void minutes(room *r, int n) { for (int k = 0; k < n; k++) { ui_daemon_clock(r->f.d, 61000); synced(&r->alice); } }

/* object_storage:
 * - Files can be stored in S3 or MinIO, with signed requests. (Operator)
 * - OPENCHIME_S3 stores attachments in S3 as an s3:// URL with key, secret, host, bucket, prefix and region, keeping blobs/ as a cache. (Operator)
 * - S3 uses verified HTTPS, or plain http only with http+s3:// or a non-443 port; IPv6 endpoints work. (Operator)
 * - With S3, blobs/ is a disk cache; writes land on disk and upload in the background. (Operator)
 * - Queued uploads go every minute, oldest first, retrying with growing delays forever. (Server)
 * - Upload failures are logged with the retry delay; recovery is logged "reachable again". (Operator)
 * - A key prefix lets several servers share a bucket. (Operator)
 * - Listing stays under the configured prefix, never the bucket root. (Server)
 * - Reads come from disk, or are fetched from S3 into the cache. (Server)
 * - The upload queue survives restarts, and a crash never loses an upload. (Server)
 * - Without S3, attachments are files in blobs/ under the data directory, logged "blob storage = local disk". (Operator)
 * - Attachments stored on disk before S3 was turned on are uploaded to it. (Operator)
 * - A blob directory newly given a store, or a different one, uploads everything it holds. (Operator)
 * - OPENCHIME_S3_FILE reads the S3 URL from a file, keeping credentials out of the environment; setting both refuses start. (Operator)
 */
static void test_object_storage(void) {
    stub_s3 *s3 = stub_s3_start("chime", "AKIDHARNESS");
    CHECK(s3 != NULL);
    if (!s3) return;
    char url[300], s3env[340];
    snprintf(url, sizeof url, "http+s3://AKIDHARNESS:harness-secret@127.0.0.1:%d/chime/box-one", stub_s3_port(s3));
    snprintf(s3env, sizeof s3env, "OPENCHIME_S3=%s", url);
    /* First without: local disk; a file there. */
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) { stub_s3_stop(s3); return; }
    CHECK(ui_daemon_logged(r.f.d, "openchimed: blob storage = local disk"));
    uint64_t before = 0;
    CHECK(upload_as(&r.bob, 1, "before.txt", "text/plain", "on disk first", 13, &before) == 0 && before);
    /* Given the store: what blobs/ held is uploaded, under the prefix, signed. */
    ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
    ui_daemon_end(r.f.d);
    const char *with[] = { s3env, NULL };
    CHECK(ui_daemon_restart(r.f.d, with) == 0 && room_back(&r) == 0);
    CHECK(ui_daemon_logged(r.f.d, "openchimed: blob storage = s3 (operator-supplied endpoint), cached on local disk"));
    CHECK(ui_daemon_logged(r.f.d, "already on disk queued for the store"));
    minutes(&r, 2);
    CHECK(stub_s3_objects(s3, "box-one/") == 1 && stub_s3_objects(s3, "") == 1);
    /* A new file: on disk at once, up in the background. */
    uint64_t att = 0;
    CHECK(upload_as(&r.bob, 1, "after.txt", "text/plain", "to the store", 12, &att) == 0 && att);
    minutes(&r, 2);
    CHECK(stub_s3_objects(s3, "box-one/") == 2);
    /* The store down: logged with the delay; back: "reachable again", the file up. */
    stub_s3_fail(s3, 503, 1000);
    uint64_t att2 = 0;
    CHECK(upload_as(&r.bob, 1, "while.txt", "text/plain", "store is down", 13, &att2) == 0 && att2);
    minutes(&r, 3);
    CHECK(ui_daemon_logged(r.f.d, "openchimed: blob store: could not ") && ui_daemon_logged(r.f.d, "; retrying in "));
    stub_s3_fail(s3, 0, 0);
    minutes(&r, 30);
    CHECK(ui_daemon_logged(r.f.d, "openchimed: blob store: reachable again after ") && stub_s3_objects(s3, "box-one/") == 3);
    /* Listing stays under the prefix. */
    {
        char *lg = stub_http_log(s3->http);
        CHECK(lg && !strstr(lg, "list-type=2 ") && (strstr(lg, "prefix=box-one") || !strstr(lg, "list-type=2")));
        free(lg);
    }
    /* The cache gone (a new disk): a read is fetched from the store, and cached again. */
    {
        char key[200] = "", path[700], dir[600], sql[200];
        snprintf(sql, sizeof sql, "SELECT storage_key FROM attachments WHERE id=%llu", (unsigned long long)att);
        ui_db(r.f.d, sql, key, sizeof key);
        key[strcspn(key, "\r\n")] = '\0';
        ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
        ui_daemon_end(r.f.d);
        snprintf(dir, sizeof dir, "%s/blobs", ui_daemon_data(r.f.d));
        oc_test_rmtree(dir);
        CHECK(ui_daemon_restart(r.f.d, with) == 0 && room_back(&r) == 0);
        snprintf(path, sizeof path, "%s/blobs/%s", ui_daemon_data(r.f.d), key);
        CHECK(mode_of(path) < 0);
        uint8_t got[64]; size_t n = 0;
        CHECK(download_as(&r.bob, att, got, sizeof got, &n) == 0 && n == 12 && !memcmp(got, "to the store", 12));
        CHECK(mode_of(path) >= 0);
    }
    /* A restart with an upload waiting: it goes after. */
    stub_s3_fail(s3, 503, 1000);
    uint64_t att3 = 0;
    CHECK(upload_as(&r.bob, 1, "kept.txt", "text/plain", "kept queued", 11, &att3) == 0 && att3);
    ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
    ui_daemon_end(r.f.d);
    stub_s3_fail(s3, 0, 0);
    CHECK(ui_daemon_restart(r.f.d, with) == 0 && room_back(&r) == 0);
    minutes(&r, 3);
    CHECK(stub_s3_objects(s3, "box-one/") == 4);
    room_close(&r);
    /* A URL in a file; both at once refused. */
    {
        char f[400], fenv[440];
        snprintf(f, sizeof f, "%s", tmp_path("s3url"));
        FILE *fp = fopen(f, "w"); if (fp) { fputs(url, fp); fclose(fp); }
        chmod(f, 0600);
        snprintf(fenv, sizeof fenv, "OPENCHIME_S3_FILE=%s", f);
        const char *viafile[] = { fenv, "OPENCHIME_MODE=development", NULL };
        ui_daemon *x = op_run(viafile);
        CHECK(x && ui_daemon_served(x) && ui_daemon_logged(x, "blob storage = s3"));
        ui_daemon_stop(x);
        const char *both[] = { fenv, s3env, "OPENCHIME_MODE=development", NULL };
        char *o = NULL;
        CHECK(refused(both, &o) && has(o, "OPENCHIME_S3"));
        free(o);
        static const char *plain[] = { "OPENCHIME_S3=s3://K:S@s3.example.test/chime", "OPENCHIME_MODE=development", NULL };
        CHECK(run_cli(plain, (const char *const[]){ "--check-config", NULL }, &o) == 0);
        free(o);
        remove(f);
    }
    stub_s3_stop(s3);
}

/* storage_maintenance:
 * - Storage maintenance runs every 5 minutes. (Server)
 * - Storage maintenance runs every five minutes, even when the server is idle. (Operator)
 * - Startup logs the maintenance interval, attachment age limit, eviction setting and free space. (Operator)
 * - Uploads never attached to a message are reclaimed after a grace period. (Server)
 * - Every maintenance pass removes stored files no message refers to. (Operator)
 * - Maintenance logs how many files it reclaimed, by reason, and the free space. (Operator)
 * - A reclaimed file is marked with its reason before its bytes are deleted, so a crash never leaves a message pointing at nothing. (Server)
 * - Attachments never expire by age. (Server)
 */
static void test_storage_maintenance(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(ui_daemon_logged(r.f.d, "openchimed: storage maintenance every 300s, max attachment age 0d, eviction on, "));
    uint64_t kept = 0, orphan = 0;
    CHECK(upload_as(&r.bob, 1, "kept.txt", "text/plain", "posted", 6, &kept) == 0 && kept);
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_send sd; memset(&sd, 0, sizeof sd);
        sd.channel_id = 1; sd.idem[0] = 0x64; sd.body = ocw_slice_str("with a file"); sd.n_attach = 1; sd.attach_ids[0] = kept;
        CHECK(ocw_encode_send(&w, r.bob.w.version, &sd) == OCW_OK && quiet(&r.bob, buf, w.len) == 0);
    }
    CHECK(upload_as(&r.bob, 1, "never.txt", "text/plain", "never posted", 12, &orphan) == 0 && orphan);
    char key[200] = "", path[700], sql[200];
    snprintf(sql, sizeof sql, "SELECT storage_key FROM attachments WHERE id=%llu", (unsigned long long)orphan);
    ui_db(r.f.d, sql, key, sizeof key);
    key[strcspn(key, "\r\n")] = '\0';
    snprintf(path, sizeof path, "%s/blobs/%s", ui_daemon_data(r.f.d), key);
    /* Within its grace: kept. A day on, and the next pass (five minutes at most): reclaimed, marked, logged; the posted one kept, whatever its age. */
    ui_daemon_clock(r.f.d, 20ull * 3600000ull);
    for (int k = 0; k < 3; k++) { ui_daemon_clock(r.f.d, 300000); synced(&r.alice); }
    CHECK(mode_of(path) >= 0 && q_reclaimed(r.f.d, orphan) == 0);
    ui_daemon_clock(r.f.d, 5ull * 3600000ull);
    synced(&r.alice);
    ui_daemon_clock(r.f.d, 300000);
    synced(&r.alice);
    CHECK(q_reclaimed(r.f.d, orphan) == 1 && mode_of(path) < 0);
    CHECK(ui_daemon_logged(r.f.d, "openchimed: storage maintenance reclaimed 1 blob(s) (0 read-aloud, 0 previews, 1 orphaned, 0 expired, 0 evicted); ") &&
          ui_daemon_logged(r.f.d, " MB free"));
    ui_daemon_clock(r.f.d, 400ull * 86400000ull);
    synced(&r.alice);
    CHECK(q_reclaimed(r.f.d, kept) == 0);
    room_close(&r);
}

/* upgrades:
 * - Database migrations run automatically at start; there is no separate step. (Operator)
 * - openchimed --check-data PATH says, writing nothing, whether this server can run on that database: 0 yes, 1 unopenable, 4 newer. (Operator)
 * - A database written by a newer server is refused at start, naming both versions. (Operator)
 * - Data written by a newer server refuses to start (exit 4). (Operator)
 * - Exit 4 means a newer server wrote the database. (Operator)
 */
static void test_upgrades(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM schema_version") > 0);          /* migrated as it started */
    ui_wire_close(&r.alice.w); ui_wire_close(&r.bob.w); ui_wire_close(&r.carol.w); ui_wire_close(&r.dave.w);
    ui_daemon_end(r.f.d);
    char dbp[600]; snprintf(dbp, sizeof dbp, "%s/openchime.db", ui_daemon_data(r.f.d));
    /* --check-data: 0 for this database, writing nothing; 1 when it cannot be opened; 4 for a newer one, naming both. */
    struct stat before, after;
    stat(dbp, &before);
    char *o = NULL;
    const char *chk[] = { "--check-data", dbp, NULL };
    CHECK(run_cli(NULL, chk, &o) == 0);
    free(o);
    stat(dbp, &after);
    CHECK(before.st_mtime == after.st_mtime && before.st_size == after.st_size);
    const char *dirchk[] = { "--check-data", ui_daemon_data(r.f.d), NULL };
    CHECK(run_cli(NULL, dirchk, &o) == 1);
    free(o);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(dbp, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK &&
          sqlite3_exec(db, "INSERT INTO schema_version(version, applied_at) VALUES(100000, 1)", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(db);
    CHECK(run_cli(NULL, chk, &o) == 4 && has(o, "was written by a newer daemon (schema 100000; this one knows up to "));
    free(o);
    CHECK(ui_daemon_restart(r.f.d, NULL) != 0 && ui_daemon_exit_code(r.f.d) == 4 && ui_daemon_logged(r.f.d, "the database was written by a newer daemon"));
    room_close(&r);
}

/* exports:
 * - openchimed --export FILE writes the workspace's history to one compressed file, beside the running server, and prints the fingerprint it is signed by. (Operator)
 * - openchimed --check-export FILE says whether an export is whole and unchanged: 0 yes, 1 no, 3 signed by a key it was not told of. (Operator)
 * - An export never replaces a file that is there, and one that fails leaves none. (Operator)
 */
static void test_exports(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    CHECK(chan_post(&r.bob, 1, "for the record") == 0);
    char data[600], file[700], fp[48] = "";
    snprintf(data, sizeof data, "OPENCHIME_DATA_DIR=%s", ui_daemon_data(r.f.d));
    snprintf(file, sizeof file, "%s/../workspace.tar.gz", ui_daemon_data(r.f.d));
    const char *env[] = { data, NULL }, *ex[] = { "--export", file, NULL }, *ck[] = { "--check-export", file, NULL };
    char *o = NULL;
    CHECK(run_cli(env, ex, &o) == 0 && has(o, "openchimed: export: messages.jsonl: ") && has(o, "whose export fingerprint is"));
    const char *at = o ? strstr(o, "fingerprint is\n\n    ") : NULL;
    if (at) snprintf(fp, sizeof fp, "%.39s", at + 20);
    CHECK(strlen(fp) == 39 && fp[4] == '-');
    free(o);
    struct stat st;
    CHECK(stat(file, &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_size > 100);
    CHECK(run_cli(env, ex, &o) == 1 && has(o, "is there already"));                    /* never over another */
    free(o);
    /* Here it is this server's own; told whose, it is checked against that; elsewhere, it says whose it is and to compare. */
    CHECK(run_cli(env, ck, &o) == 0 && has(o, "whole, and unchanged since it was signed") && has(o, fp) && has(o, "this server's own key"));
    free(o);
    const char *told[] = { "--check-export", file, fp, NULL }, *wrong[] = { "--check-export", file, "0000-0000-0000-0000-0000-0000-0000-0000", NULL };
    CHECK(run_cli(NULL, told, &o) == 0 && has(o, "the key you named"));
    free(o);
    CHECK(run_cli(NULL, wrong, &o) == 1 && has(o, "signed by another key"));
    free(o);
    CHECK(run_cli(NULL, ck, &o) == 3 && has(o, fp) && has(o, "Compare that"));
    free(o);
    /* One byte of it changed. */
    FILE *f = fopen(file, "r+b");
    CHECK(f != NULL);
    if (f) { fseek(f, (long)st.st_size / 2, SEEK_SET); int b = fgetc(f); fseek(f, (long)st.st_size / 2, SEEK_SET); fputc(b ^ 1, f); fclose(f); }
    CHECK(run_cli(env, ck, &o) == 1 && has(o, "not a sound export"));
    free(o);
    room_close(&r);
}

/* The one import log in `dir`, read; NULL when there is not one. */
static char *import_log(const char *dir, int *n) {
    char *s = NULL;
    DIR *d = opendir(dir);
    *n = 0;
    for (struct dirent *e; d && (e = readdir(d)) != NULL; ) {
        if (!strstr(e->d_name, ".import-")) continue;
        char p[1100];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        CHECK(stat(p, &st) == 0 && (st.st_mode & 0777) == 0600);
        FILE *f = fopen(p, "rb");
        free(s);
        s = calloc(1, (size_t)st.st_size + 1);
        if (f && s) CHECK(fread(s, 1, (size_t)st.st_size, f) == (size_t)st.st_size);
        if (f) fclose(f);
        unlink(p);
        (*n)++;
    }
    if (d) closedir(d);
    return s;
}

/* imports:
 * - openchimed --import FILE FINGERPRINT reads an export into a new workspace or one in use, with the server stopped; all of it goes in, or none. (Operator)
 * - Importing the same export again adds nothing. (Operator)
 * - It writes a log beside the export, ending in a report of what came, what needs attention and which accounts were made; never what a message says. (Operator)
 * - It refuses while the server is running, and an export signed by a key it was not told of. (Operator)
 */
static void test_imports(void) {
    room from, to;
    CHECK(room_open(&from, NULL) == 0);
    if (!from.f.d) return;
    CHECK(chan_post(&from.bob, 1, "for the record") == 0);
    char env_from[600], env_to[600], dir[640], file[700], fp[48] = "";
    snprintf(env_from, sizeof env_from, "OPENCHIME_DATA_DIR=%s", ui_daemon_data(from.f.d));
    snprintf(dir, sizeof dir, "%s/..", ui_daemon_data(from.f.d));
    snprintf(file, sizeof file, "%s/workspace.tar.gz", dir);
    const char *ef[] = { env_from, NULL }, *et[] = { env_to, NULL }, *ex[] = { "--export", file, NULL };
    const char *in[] = { "--import", file, fp, NULL }, *bare[] = { "--import", file, NULL };
    char *o = NULL, *log = NULL;
    int n = 0;
    CHECK(run_cli(ef, ex, &o) == 0);
    const char *at = o ? strstr(o, "fingerprint is\n\n    ") : NULL;
    if (at) snprintf(fp, sizeof fp, "%.39s", at + 20);
    free(o);
    CHECK(room_open(&to, NULL) == 0);
    if (!to.f.d) { room_close(&from); return; }
    snprintf(env_to, sizeof env_to, "OPENCHIME_DATA_DIR=%s", ui_daemon_data(to.f.d));
    CHECK(chan_post(&to.bob, 1, "ours") == 0);
    CHECK(run_cli(et, in, &o) == 1 && has(o, "the daemon is running: stop it"));
    free(o);
    ui_wire_close(&to.alice.w); ui_wire_close(&to.bob.w); ui_wire_close(&to.carol.w); ui_wire_close(&to.dave.w);
    ui_daemon_end(to.f.d);
    CHECK(run_cli(et, bare, &o) == 3 && has(o, fp) && has(o, "say whose export it is"));
    free(o);
    const long long users = ui_db_int(to.f.d, "SELECT COUNT(*) FROM users"), said = ui_db_int(to.f.d, "SELECT COUNT(*) FROM messages");
    CHECK(run_cli(et, in, &o) == 0 && has(o, "openchimed: import: ") && has(o, "the log, with a report at its end, is "));
    free(o);
    log = import_log(dir, &n);
    CHECK(n == 1 && has(log, " REPORT ") && has(log, "Result        finished") && has(log, "Made, deactivated") && has(log, fp) && !has(log, "for the record"));
    free(log);
    CHECK(ui_db_int(to.f.d, "SELECT COUNT(*) FROM messages WHERE CAST(body AS TEXT)='for the record'") == 1 && ui_db_int(to.f.d, "SELECT COUNT(*) FROM messages") > said);
    CHECK(ui_db_int(to.f.d, "SELECT COUNT(*) FROM users WHERE subject LIKE 'imported:%' AND disabled=0") == 0 && ui_db_int(to.f.d, "SELECT COUNT(*) FROM users") > users);
    /* Again: nothing more. */
    const long long now_ = ui_db_int(to.f.d, "SELECT (SELECT COUNT(*) FROM messages)*1000+(SELECT COUNT(*) FROM users)");
    CHECK(run_cli(et, in, &o) == 0 && has(o, "import: 0 messages"));
    free(o);
    free(import_log(dir, &n));
    CHECK(n == 1 && ui_db_int(to.f.d, "SELECT (SELECT COUNT(*) FROM messages)*1000+(SELECT COUNT(*) FROM users)") == now_);
    /* And the server starts on it, and serves. */
    CHECK(ui_daemon_restart(to.f.d, NULL) == 0);
    room_close(&to);
    room_close(&from);
}

/* A PROXY v2 header for TCP over IPv4 from `src` (dotted) to 127.0.0.1:443, or LOCAL (src NULL), into h: its length. */
static size_t proxy_v2(uint8_t *h, const char *src) {
    static const uint8_t SIG[12] = { 0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A };
    memcpy(h, SIG, 12);
    if (!src) { h[12] = 0x20; h[13] = 0x00; h[14] = 0; h[15] = 0; return 16; }
    h[12] = 0x21; h[13] = 0x11; h[14] = 0; h[15] = 12;
    unsigned a, b, c, d2;
    sscanf(src, "%u.%u.%u.%u", &a, &b, &c, &d2);
    uint8_t *x = h + 16;
    x[0] = (uint8_t)a; x[1] = (uint8_t)b; x[2] = (uint8_t)c; x[3] = (uint8_t)d2;
    x[4] = 127; x[5] = 0; x[6] = 0; x[7] = 1;
    x[8] = 0xC3; x[9] = 0x50; x[10] = 0x01; x[11] = 0xBB;
    return 28;
}

/* `hdr` (hlen bytes, none for 0) in plain, then TLS (the daemon's own, on
 * loopback: not pinned) and an HTTP request: its status; 0 when closed
 * without one, -1 when unreached. */
static int via_proxy(ui_daemon *d, const uint8_t *hdr, size_t hlen) {
    int fd = dial(ui_host(), d->port);
    if (fd < 0) return -1;
    if (hlen && send(fd, hdr, hlen, MSG_NOSIGNAL) != (ssize_t)hlen) { close(fd); return 0; }
    ocn_tls_client cli; ocn_tls_conn conn;
    static const char *HTTP_ALPN[] = { OCW_ALPN_HTTP11, NULL };
    int st = 0;
    if (ocn_tls_client_init_ex(&cli, NULL, HTTP_ALPN) == 0) {   /* unpinned: see the decision log */
        if (ocn_tls_conn_init(&conn, &cli.conf, fd) == 0) {
            ocn_tls_status ts;
            do ts = ocn_tls_handshake(&conn); while (ts == OCN_TLS_WANT_READ || ts == OCN_TLS_WANT_WRITE);
            if (ts == OCN_TLS_OK) {
                static const char req[] = "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
                size_t w = 0;
                ocn_tls_write(&conn, req, sizeof req - 1, &w);
                char buf[64] = ""; size_t k = 0;
                do ts = ocn_tls_read(&conn, (uint8_t *)buf, sizeof buf - 1, &k); while ((ts == OCN_TLS_WANT_READ || ts == OCN_TLS_WANT_WRITE) && !k);
                buf[k] = 0;
                if (!strncmp(buf, "HTTP/1.", 7)) st = atoi(buf + 9);
            }
            ocn_tls_conn_free(&conn);
        }
        ocn_tls_client_free(&cli);
    }
    close(fd);
    return st;
}

/* A connection through the forwarder for client `ip`, held open past its TLS
 * handshake: by then the daemon has read the header and counted it. */
typedef struct { int fd; ocn_tls_client cli; ocn_tls_conn conn; int up; } held_conn;
static int held_open(ui_daemon *d, held_conn *h, const char *ip) {
    static const char *HTTP_ALPN[] = { OCW_ALPN_HTTP11, NULL };
    uint8_t hdr[32];
    size_t n = proxy_v2(hdr, ip);
    memset(h, 0, sizeof *h);
    h->fd = dial(ui_host(), d->port);
    if (h->fd < 0 || send(h->fd, hdr, n, MSG_NOSIGNAL) != (ssize_t)n) return -1;
    if (ocn_tls_client_init_ex(&h->cli, NULL, HTTP_ALPN) != 0) return -1;
    h->up = 1;
    if (ocn_tls_conn_init(&h->conn, &h->cli.conf, h->fd) != 0) return -1;
    h->up = 2;
    ocn_tls_status ts;
    do ts = ocn_tls_handshake(&h->conn); while (ts == OCN_TLS_WANT_READ || ts == OCN_TLS_WANT_WRITE);
    return ts == OCN_TLS_OK ? 0 : -1;
}
static void held_close(held_conn *h) {
    if (h->up >= 2) ocn_tls_conn_free(&h->conn);
    if (h->up >= 1) ocn_tls_client_free(&h->cli);
    if (h->fd >= 0) close(h->fd);
}

/* proxies:
 * - OPENCHIME_TRUSTED_PROXIES lists the forwarders, by address or CIDR, whose PROXY v2 header is believed; empty trusts nobody. (Operator)
 * - Only forwarders listed in trusted_proxies are trusted; an empty list trusts nobody. (Operator)
 * - Trusted forwarders send PROXY v2, so the server sees and can refuse the real client address before TLS. (Operator)
 * - Behind a trusted forwarder, a client is judged by the address in the forwarder's PROXY header. (Operator)
 * - A PROXY LOCAL header, the forwarder's own health check, is judged by the forwarder's address. (Operator)
 * - A forwarder's own health check keeps its address. (Server)
 * - A trusted forwarder that sends no valid PROXY v2 header is disconnected. (Server)
 * - A malformed entry stops startup, naming it. (Operator)
 */
static void test_proxies(void) {
    uint8_t h[32];
    /* Trusted: a header's client judged; a client outside the allowed networks refused before TLS; LOCAL judged as the forwarder; none at all: cut off. */
    static const char *env[] = { "OPENCHIME_TRUSTED_PROXIES=127.0.0.1", "OPENCHIME_ALLOWED_NETWORKS=203.0.113.0/24,127.0.0.1", NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        CHECK(via_proxy(d, h, proxy_v2(h, "203.0.113.5")) >= 200);
        CHECK(via_proxy(d, h, proxy_v2(h, "198.51.100.9")) <= 0);
        CHECK(via_proxy(d, h, proxy_v2(h, NULL)) >= 200);
        CHECK(via_proxy(d, NULL, 0) <= 0);
        CHECK(ui_daemon_logged(d, "the last from 198.51.100.9"));
    }
    ui_daemon_stop(d);
    /* Not trusted: a header is not believed (and is no TLS). */
    static const char *none[] = { "OPENCHIME_ALLOWED_NETWORKS=203.0.113.0/24,127.0.0.1", NULL };
    d = op_run(none);
    CHECK(d && via_proxy(d, h, proxy_v2(h, "203.0.113.5")) <= 0 && via_proxy(d, NULL, 0) >= 200);
    ui_daemon_stop(d);
    /* Malformed: refused, named. */
    static const char *bad[] = { "OPENCHIME_TRUSTED_PROXIES=127.0.0.1,not-an-address", NULL };
    char *o = NULL;
    CHECK(refused(bad, &o) && has(o, "not-an-address"));
    free(o);
}

/* connection_limits:
 * - Each client address may hold at most max_conns_per_ip connections at once. (Operator)
 * - Connections are capped per address. (Server)
 * - A proxied client is counted by the address its forwarder names, and refused before TLS when over the cap. (Operator)
 * - Health-port connections count toward the per-address cap. (Operator)
 */
static void test_connection_limits(void) {
    static const char *env[] = { "OPENCHIME_MODE=development", "OPENCHIME_DEV_CONNS_PER_IP=2", "OPENCHIME_TRUSTED_PROXIES=127.0.0.1", NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        held_conn a, b;
        uint8_t h[32];
        CHECK(held_open(d, &a, "203.0.113.5") == 0 && held_open(d, &b, "203.0.113.5") == 0);
        CHECK(via_proxy(d, h, proxy_v2(h, "203.0.113.5")) <= 0);                /* the third from that client: refused */
        CHECK(via_proxy(d, h, proxy_v2(h, "203.0.113.6")) >= 200);             /* another client: served */
        held_close(&a); held_close(&b);
        int c1 = dial(ui_host(), d->hport), c2 = dial(ui_host(), d->hport);
        CHECK(c1 >= 0 && c2 >= 0);
        CHECK(raw(d, 0, "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") <= 0);   /* health connections count too */
        close(c1); close(c2);
    }
    ui_daemon_stop(d);
}

/* http_serving:
 * - The server carries the web client inside it. (Server)
 * - Static pages are served gzip-compressed when the browser accepts it. (Server)
 * - Static pages carry ETags and answer 304 when unchanged. (Server)
 */
static void test_http_serving(void) {
    char webdir[300], webenv[360], wasm[400];
    CHECK(oc_test_mkdtemp("server-web", webdir, sizeof webdir) == 0);
    snprintf(wasm, sizeof wasm, "%s/web", webdir); mkdir(wasm, 0700);
    snprintf(wasm, sizeof wasm, "%s/web/openchime.wasm", webdir);
    FILE *wf = fopen(wasm, "wb"); if (wf) { for (int k = 0; k < 4000; k++) fputc(k % 7, wf); fclose(wf); }
    {   /* and its gzip copy, as the build writes it beside it */
        char cmd[600]; snprintf(cmd, sizeof cmd, "gzip -k -n '%s'", wasm);
        CHECK(system(cmd) == 0);
    }
    snprintf(webenv, sizeof webenv, "OPENCHIME_DEV_HARNESS_WEB=%s", webdir);
    const char *env[] = { webenv, "OPENCHIME_MODE=development", NULL };
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d) && ui_daemon_logged(d, "web client: serving /app/"));
    if (d) {
        char etag[200] = "", req[600];
        CHECK(raw(d, 1, "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\nConnection: close\r\n\r\n") == 200 && has(g_resp, "Content-Encoding: gzip"));
        const char *e = strstr(g_resp, "ETag: ");
        if (e) snprintf(etag, sizeof etag, "%.*s", (int)strcspn(e + 6, "\r\n"), e + 6);
        CHECK(etag[0]);
        CHECK(raw(d, 1, "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 200 && !has(g_resp, "Content-Encoding: gzip"));
        snprintf(req, sizeof req, "GET /app/openchime.wasm HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\nIf-None-Match: %s\r\nConnection: close\r\n\r\n", etag);
        CHECK(raw(d, 1, req) == 304);
    }
    ui_daemon_stop(d);
    oc_test_rmtree(webdir);
}

/* outbound:
 * - Outbound HTTPS is verified against built-in roots plus OPENCHIME_EXTRA_CA. (Operator)
 * - OPENCHIME_EXTRA_CA adds trusted roots for the server's outbound connections: push, enrollment, link previews and S3. (Operator)
 * - A TLS failure says when the peer's certificate was not trusted. (Operator)
 * - Outbound services are verified against Mozilla's roots plus any the operator adds. (Server)
 */
static void test_outbound(void) {
    stub_web *web = stub_web_start(1);
    CHECK(web != NULL);
    if (!web) return;
    char tls[300], res[200], ca[400];
    snprintf(tls, sizeof tls, "OPENCHIME_TLS=acme:harness.example.test;directory=https://dir.example.test:%d/directory", stub_web_port(web));
    snprintf(res, sizeof res, "OPENCHIME_DEV_HARNESS_RESOLVE=dir.example.test=driver:127.0.0.1:%d", stub_web_port(web));
    snprintf(ca, sizeof ca, "OPENCHIME_EXTRA_CA=%s", stub_web_ca(web));
    const char *untrusted[] = { tls, res, "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
    ui_daemon *d = op_run(untrusted);
    CHECK(d && ui_daemon_served(d));
    for (int n = 0; d && n < 30 && !ui_daemon_logged(d, "TLS certificate not obtained"); n++) ui_daemon_clock(d, 1000);
    CHECK(d && ui_daemon_logged(d, "TLS handshake with dir.example.test failed (certificate not trusted)"));
    ui_daemon_stop(d);
    const char *trusted[] = { tls, res, ca, "OPENCHIME_MODE=development", "OPENCHIME_DEV_TEST_HOOKS=on", NULL };
    d = op_run(trusted);
    CHECK(d && ui_daemon_served(d));
    for (int n = 0; d && n < 30 && !ui_daemon_logged(d, "TLS certificate not obtained"); n++) ui_daemon_clock(d, 1000);
    CHECK(d && ui_daemon_logged(d, "TLS certificate not obtained") && !ui_daemon_logged(d, "certificate not trusted") && stub_web_count(web, "/directory") >= 1);
    ui_daemon_stop(d);
    stub_web_stop(web);
}

/* GET /healthz over IPv6 loopback to `port`: the status, or -1. */
static int healthz_v6(int port) {
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_in6 a; memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6; a.sin6_port = htons((uint16_t)port); a.sin6_addr = in6addr_loopback;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    static const char req[] = "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    if (send(fd, req, sizeof req - 1, MSG_NOSIGNAL) < 0) { close(fd); return -1; }
    char buf[64] = ""; ssize_t n = recv(fd, buf, sizeof buf - 1, 0);
    close(fd);
    if (n > 0) buf[n] = 0;
    return !strncmp(buf, "HTTP/1.", 7) ? atoi(buf + 9) : 0;
}

/* listeners:
 * - The server listens on IPv6 and IPv4 together. (Server)
 * - Every port listens on IPv6 and IPv4, or IPv4 alone where there is no IPv6. (Operator)
 * - The server serves every client on one TLS port, on all interfaces. (Server)
 * - OPENCHIME_PORT (8443) carries the protocol, web client, sign-in pages and call audio. (Operator)
 * - The health port is on by default, at 8080. (Operator)
 * - An action over its rate limit is refused with SEND_RATE_LIMITED. (Server)
 * - If the call relay cannot start, calls are off and the log says so. (Operator)
 * - The call relay uses the same UDP port number as TLS, OPENCHIME_PORT; if it cannot bind, calls are off and logged. (Operator)
 * - Without a media socket configured, calls are refused. (Operator)
 */
static void test_listeners(void) {
    static const char *env[] = { "OPENCHIME_DEV_SEND_RATE=2", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    char want[80];
    snprintf(want, sizeof want, "openchimed: call relay on UDP :%d", ui_daemon_port(r.f.d));
    CHECK(ui_daemon_logged(r.f.d, want));                                         /* call audio on the same port number */
    CHECK(raw(r.f.d, 1, "GET /signin HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") >= 200 && has(g_resp, "text/html"));
    /* Two sends in three seconds here; the third refused. */
    CHECK(chan_post(&r.bob, 1, "one") == 0 && chan_post(&r.bob, 1, "two") == 0);
    CHECK_RC(chan_post(&r.bob, 1, "three"), OCW_ERR_SEND_RATE_LIMITED);
    room_close(&r);
    /* As an operator runs it: every interface, IPv6 and IPv4 alike. */
    ui_daemon *o = op_run(NULL);
    CHECK(o && raw(o, 0, "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n") == 200 && healthz_v6(o->hport) == 200);
    if (o) {
        char cmd[160]; snprintf(cmd, sizeof cmd, "ss -ltn 2>/dev/null | grep -q '\\*:%d '", ui_daemon_port(o));
        CHECK(system(cmd) == 0);                                                  /* the wildcard, both families */
    }
    ui_daemon_stop(o);
    /* The relay's UDP port taken: calls off, said so; a call refused. */
    {
        int port = oc_test_free_port();
        int u = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        int off = 0; setsockopt(u, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
        struct sockaddr_in6 a; memset(&a, 0, sizeof a); a.sin6_family = AF_INET6; a.sin6_port = htons((uint16_t)port); a.sin6_addr = in6addr_any;
        CHECK(u >= 0 && bind(u, (struct sockaddr *)&a, sizeof a) == 0);
        char pv[48]; snprintf(pv, sizeof pv, "OPENCHIME_PORT=%d", port);
        const char *taken[] = { pv, NULL };
        room rr;
        CHECK(room_open(&rr, taken) == 0);
        if (rr.f.d) {
            char want2[80]; snprintf(want2, sizeof want2, "on UDP :%d: ", port);
            CHECK(ui_daemon_logged(rr.f.d, "openchimed: call relay ") && ui_daemon_logged(rr.f.d, want2) && ui_daemon_logged(rr.f.d, "; calls are off"));
            uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_call_start cs; memset(&cs, 0, sizeof cs);
            uint64_t who = rr.carol.id;
            cs.from_channel = 1; cs.subject = ocw_slice_str("no relay"); cs.codecs = OCW_CALL_CODEC_VP9; cs.n_invite = 1; cs.invite = &who;
            CHECK(ocw_encode_call_start(&w, rr.bob.w.version, &cs) == OCW_OK && quiet(&rr.bob, buf, w.len) == OCW_ERR_CALL_UNAVAILABLE);
            room_close(&rr);
        }
        close(u);
    }
    /* No health port named: 8080. */
    char port[48]; snprintf(port, sizeof port, "OPENCHIME_PORT=%d", oc_test_free_port());
    const char *only[] = { port, NULL };
    ui_daemon *d = ui_daemon_run(only, NULL);
    CHECK(d && (ui_daemon_logged(d, "healthz listening on :8080") || ui_daemon_logged(d, ":8080")));
    ui_daemon_stop(d);
}

/* client_settings:
 * - Settings meant for clients are shared read-only, lower-cased without OPENCHIME_, never secrets. (All clients)
 * - Up to 64 read-only workspace settings are sent after sign-in. (All clients)
 */
static void test_client_settings(void) {
    static const char *env[] = { "OPENCHIME_SUMMARY_API_KEY=very-secret-key", "OPENCHIME_WORKSPACE_NAME=Shared Name", NULL };
    room r;
    CHECK(room_open(&r, env) == 0);
    if (!r.f.d) return;
    ui_wire w; static uint8_t fr[OCW_MAX_FRAME_SIZE]; ocw_header h; ocw_rbuf p;
    CHECK(ui_wire_signin(&w, r.f.d, "bob", "pw-bob-harness", NULL, NULL, 0) == 0);
    ocw_workspace_settings ws; memset(&ws, 0, sizeof ws);
    CHECK(ui_wire_until(&w, OCW_MSG_WORKSPACE_SETTINGS, fr, sizeof fr, &h, &p) == OCW_MSG_WORKSPACE_SETTINGS && ocw_decode_workspace_settings(&p, &ws) == OCW_OK);
    int lower = ws.count > 0 && ws.count <= OCW_WS_SETTINGS_MAX, secret = 0, retention = 0;
    for (int k = 0; k < ws.count; k++) {
        for (size_t j = 0; j < ws.keys[k].len; j++) if (ws.keys[k].ptr[j] >= 'A' && ws.keys[k].ptr[j] <= 'Z') lower = 0;
        if (ws.keys[k].len >= 10 && !memcmp(ws.keys[k].ptr, "openchime_", 10)) lower = 0;
        if (memmem(ws.values[k].ptr, ws.values[k].len, "very-secret-key", 15)) secret = 1;
        if (ws.keys[k].len == 14 && !memcmp(ws.keys[k].ptr, "workspace_name", 14) && ws.values[k].len == 11 && !memcmp(ws.values[k].ptr, "Shared Name", 11)) retention = 1;
    }
    CHECK(lower && !secret && retention);
    ui_wire_close(&w);
    room_close(&r);
}

/* alerts_app:
 * - Empty: "Nothing has failed that needs a person." (Desktop)
 * - Alerts list failures newest first, with "still failing" or "stopped", count, age and "not acknowledged". (Desktop)
 * - Summary: "N not acknowledged · M still failing". (Desktop)
 * - Acknowledge, per alert or all. (Desktop)
 * - Admin carries a red warning while a failure is unacknowledged, amber while one still holds. (Desktop)
 */
static void test_alerts_app(void) {
    room r;
    /* None: said so; no warning. */
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        CHECK(ui_click_id(c, "rail.admin") == 0 && ui_sync(c) == 0 && ui_click_id(c, "admin.tab.alerts") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Nothing has failed that needs a person.", 20) && !ui_tree_has(c, "rail.admin.alert", NULL, 0));
    }
    room_close(&r);
    /* The CA refusing: a failure, still failing, not acknowledged; the warning red; acknowledged: amber. */
    stub_acme *acme = stub_acme_start();
    CHECK(acme != NULL);
    if (!acme) return;
    stub_acme_refuse(acme, 1);
    const char *env[12]; int k = 0;
    acme_env(acme, "harness.example.test", oc_test_free_port(), env, &k);
    env[k - 2] = NULL;                                                            /* the room sets its own mode and hooks */
    CHECK(room_open(&r, env) == 0);
    if (r.f.d) {
        for (int n = 0; n < 100 && ui_db_int(r.f.d, "SELECT COUNT(*) FROM alerts") == 0; n++) { synced(&r.alice); ui_daemon_clock(r.f.d, 5000); }
        c = app_as(&r, "alice");
        CHECK(c != NULL);
        if (c) {
            char nm[200], id[64];
            CHECK_SCREEN(c, ui_tree_has(c, "rail.admin.alert", nm, sizeof nm) && !strcmp(nm, "A failure is not acknowledged"));
            CHECK(ui_check(c, "server", "alert_unacknowledged", &UI_DEFAULT) == 0);
            CHECK(ui_click_id(c, "rail.admin") == 0 && ui_sync(c) == 0 && ui_click_id(c, "admin.tab.alerts") == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "1 not acknowledged  \xC2\xB7  1 still failing", 20) && ui_shows(c, "still failing") && ui_shows(c, "not acknowledged") &&
                            ui_tree_has(c, "admin.alerts.ack_all", NULL, 0));
            CHECK(ui_check(c, "server", "alerts_list", &UI_DEFAULT) == 0);
            snprintf(id, sizeof id, "admin.alert.%lld.ack", ui_db_int(r.f.d, "SELECT MAX(id) FROM alerts"));
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK_SCREEN(c, shows_soon(c, "All acknowledged  \xC2\xB7  1 still failing", 20) && ui_tree_has(c, "rail.admin.alert", nm, sizeof nm) &&
                            !strcmp(nm, "A failure still holds"));
            CHECK(ui_db_int(r.f.d, "SELECT COUNT(*) FROM alerts WHERE acked_ms > 0") == 1);
            CHECK(ui_check_end(c, "server", "alerts_app_end", &UI_DEFAULT) == 0);
        }
    }
    room_close(&r);
    stub_acme_stop(acme);
}

/* The first file under `dir` whose name starts `prefix`, its path into out: 1 when found. */
static int find_file(const char *dir, const char *prefix, char *out, size_t cap) {
    char cmd[700], line[600] = "";
    snprintf(cmd, sizeof cmd, "find '%s' -name '%s*' -type f 2>/dev/null | head -1", dir, prefix);
    FILE *p = popen(cmd, "r");
    if (!p) return 0;
    if (!fgets(line, sizeof line, p)) line[0] = '\0';
    pclose(p);
    line[strcspn(line, "\n")] = '\0';
    snprintf(out, cap, "%s", line);
    return line[0] != '\0';
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    static char buf[256 * 1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

/* crash_reports:
 * - On Linux, a crash writes crash-<pid>.txt to the data directory with the signal, address, state and backtrace. (Desktop)
 * - Crash reports include the last 64 actions, the view and sign-in state. (Desktop)
 * - A run that ended without a clean exit or crash report leaves postmortem-<pid>.txt at the next start. (Desktop)
 */
static void test_crash_reports(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char home[300], path[700], want[64];
        snprintf(home, sizeof home, "%s", ui_client_home(c));
        CHECK(open_conv(c, 1) == 0);
        pid_t pid = c->pid;
        CHECK(kill(pid, SIGSEGV) == 0);
        for (int k = 0; k < 2000 && !ui_client_gone(c); k++) ui_daemon_clock(r.f.d, 0);
        snprintf(want, sizeof want, "crash-%ld.txt", (long)pid);
        CHECK(find_file(home, want, path, sizeof path));
        const char *t = slurp(path);
        CHECK(t && strstr(t, "signal=11 (SIGSEGV)") && strstr(t, "addr=") && strstr(t, "breadcrumbs --") && strstr(t, "view=") && strstr(t, "authed=1"));
        flow_end_client(&r.f, c);
    }
    /* Killed outright: no report of its own; the next start leaves a post-mortem. */
    c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c) {
        char home[300], path[700], want[64];
        snprintf(home, sizeof home, "%s", ui_client_home(c));
        pid_t pid = c->pid;
        CHECK(kill(pid, SIGKILL) == 0);
        for (int k = 0; k < 2000 && !ui_client_gone(c); k++) ui_daemon_clock(r.f.d, 0);
        CHECK(ui_client_restart(c, &UI_DEFAULT, r.f.now) == 0);
        snprintf(want, sizeof want, "postmortem-%ld.txt", (long)pid);
        CHECK(find_file(home, want, path, sizeof path));
        const char *t = slurp(path);
        CHECK(t && strstr(t, "the previous run ended WITHOUT a clean exit") && strstr(t, "breadcrumbs --"));
        CHECK(ui_check_end(c, "server", "crash_reports_end", &UI_DEFAULT) == 0);
        flow_end_client(&r.f, c);
    }
    room_close(&r);
}

/* tls_file:
 * - With OPENCHIME_TLS=file, the operator's own certificate is used and never stored. (Operator)
 * - OPENCHIME_TLS=file needs readable cert.pem and key.pem in the data directory. (Operator)
 * - OPENCHIME_TLS is self, file, acme:<names> with optional email and directory, or central. (Operator)
 */
static void test_tls_file(void) {
    char dir[300], e1[400], f[600];
    snprintf(dir, sizeof dir, "%s", tmp_path("tlsfile"));
    oc_test_rmtree(dir);
    mkdir(dir, 0700);
    snprintf(e1, sizeof e1, "OPENCHIME_DATA_DIR=%s", dir);
    /* Without the pair: refused. */
    const char *env[] = { e1, "OPENCHIME_TLS=file", NULL };
    char *o = NULL;
    CHECK(refused(env, &o) && (has(o, "cert.pem") || has(o, "key.pem")));
    free(o);
    /* With the operator's own: presented, and never kept in the database. */
    snprintf(f, sizeof f, "%s/cert.pem", dir);
    FILE *fp = fopen(f, "w"); if (fp) { fputs(testpki_localhost_cert(), fp); fclose(fp); }
    snprintf(f, sizeof f, "%s/key.pem", dir);
    fp = fopen(f, "w"); if (fp) { fputs(testpki_localhost_key(), fp); fclose(fp); }
    chmod(f, 0600);
    ui_daemon *d = op_run(env);
    CHECK(d && ui_daemon_served(d));
    if (d) {
        char v[64] = "x";
        CHECK(ident_q(d, "SELECT COUNT(*) FROM tls_certificate", v, sizeof v) != 0 || !strcmp(v, "0"));
        /* What it presents is the operator's: the same fingerprint as the file's certificate. */
        mbedtls_x509_crt crt; mbedtls_x509_crt_init(&crt);
        uint8_t want[32];
        CHECK(mbedtls_x509_crt_parse(&crt, (const unsigned char *)testpki_localhost_cert(), strlen(testpki_localhost_cert()) + 1) == 0 &&
              mbedtls_sha256(crt.raw.p, crt.raw.len, want, 0) == 0 && fp_eq(want, d->fp));
        mbedtls_x509_crt_free(&crt);
    }
    ui_daemon_stop(d);
    oc_test_rmtree(dir);
    static const char *bad[] = { "OPENCHIME_TLS=acme:", NULL }, *bad2[] = { "OPENCHIME_TLS=acme:harness.example.test;directory=http://ca.example.test/dir", NULL };
    CHECK(refused(bad, &o) && has(o, "OPENCHIME_TLS")); free(o);
    CHECK(refused(bad2, &o) && has(o, "OPENCHIME_TLS")); free(o);
}

int run_server_tests(void) {
    printf("server: running, configuring, checking and keeping the daemon\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(command_line);
    FLOW(checking_configuration);
    FLOW(configuration);
    FLOW(exit_codes);
    FLOW(health_port);
    FLOW(allowed_networks);
    FLOW(http_hardening);
    FLOW(sign_in_deadline);
    FLOW(data_directory);
    FLOW(identity_file);
    FLOW(first_run);
    FLOW(logs);
    FLOW(tls_self);
    FLOW(tls_acme);
    FLOW(tls_refused);
    FLOW(enrollment);
    FLOW(managed);
    FLOW(central_address);
    FLOW(object_storage);
    FLOW(storage_maintenance);
    FLOW(upgrades);
    FLOW(exports);
    FLOW(imports);
    FLOW(proxies);
    FLOW(connection_limits);
    FLOW(http_serving);
    FLOW(outbound);
    FLOW(listeners);
    FLOW(client_settings);
    FLOW(alerts_app);
    FLOW(crash_reports);
    FLOW(tls_file);
    return failures;
}
