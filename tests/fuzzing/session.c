/* Harness: the session state machine -- the daemon's dispatch of a connection's
 * frames (libs/openchimed/src/ocd/netloop.c) and the real database writer behind it, driven
 * through the loop's test seam (netloop.h, ocd_netloop_seam_*) on one
 * connection with no socket.
 *
 * Each input starts from a fresh copy of one database, made once per process
 * with two accounts, an owner and a member, each with a session. The input is
 * a control byte and then OC_SESSION_PARTS runs of bytes (oc_fuzz_split): the
 * connection says HELLO, then the runs are fed in turn, cut into frames as the
 * I/O thread cuts them, with a sign-in (AUTH with the chosen account's session)
 * placed before run `before`. The control byte's low bit chooses the account
 * (0 the owner, 1 the member); its next three bits are `before` (0: signed in
 * first; past the last run: never).
 *
 * What must hold, for any input:
 *   - nothing crashes, and the sanitizers find nothing;
 *   - every frame the daemon writes is a whole frame that the client's decoder
 *     for its type reads (oc_fuzz_decode_server), and of a type the daemon sends;
 *   - the connection is open, or closed, after every run: each feed returns
 *     once nothing the connection started is outstanding, so a run the writer
 *     never answers is a hang, which libFuzzer reports as one;
 *   - nothing is written to the connection after it is closed;
 *   - when the seam and the writer have stopped, no thread they started is left.
 *
 * It starts threads -- the writer and its readers, the transfer workers -- by
 * design (docs/details/TESTING.md §2.2b), and so is fuzzed and replayed only in
 * the nightly suite, like every harness. */

#include "fuzz.h"

#include "ocd/config.h"
#include "ocd/dbwriter.h"
#include "ocd/jwt.h"        /* ocd_base64url_encode: the sign-in's challenge */
#include "ocd/netloop.h"

#include <errno.h>
#include <ftw.h>
#include <mbedtls/sha256.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OC_SESSION_PARTS 8u
#define H "session"

static char g_dir[512], g_db[600];
static uint8_t *g_tmpl;          /* the database every input starts from */
static size_t g_tmpl_len;
static uint8_t g_token[2][OCW_SESSION_TOKEN_LEN];   /* the owner's, the member's */

static void fail_setup(const char *why) {
    fprintf(stderr, "fuzz " H ": setup: %s\n", why);
    abort();
}

/* The writer's next result, waiting on its eventfd: no clock. */
static ocd_dbres *next_result(ocd_dbwriter *w) {
    struct pollfd pfd = { ocd_dbwriter_eventfd(w), POLLIN, 0 };
    ocd_dbres *r;
    while (!(r = ocd_dbwriter_next_result(w)))
        if (poll(&pfd, 1, -1) < 0 && errno != EINTR) return NULL;
    return r;
}

/* A session for `user`, as a person gets one: the sign-in page's job, then AUTH
 * with the token it ended in. */
static void mint_session(ocd_dbwriter *w, const char *user, const char *pass, uint8_t out[OCW_SESSION_TOKEN_LEN]) {
    static const char verifier[] = "session-harness-verifier-session-harness-v";
    uint8_t h[32];
    char challenge[64];
    mbedtls_sha256((const unsigned char *)verifier, strlen(verifier), h, 0);
    challenge[ocd_base64url_encode(h, sizeof h, challenge)] = '\0';

    uint8_t cbuf[256]; ocw_wbuf cw; ocw_wbuf_init(&cw, cbuf, sizeof cbuf);
    if (ocw_encode_local_credential(&cw, ocw_slice_str(user), ocw_slice_str(pass)) != OCW_OK) fail_setup("credential");
    ocd_job *j = ocd_job_new(OCD_JOB_AUTH, 1);
    if (!j) fail_setup("job");
    j->method = OCW_AUTH_LOCAL;
    j->web = OCD_WEB_SIGNIN;
    snprintf(j->web_nonce, sizeof j->web_nonce, "%s", challenge);
    if (ocd_job_set_token(j, cbuf, cw.len) != 0) fail_setup("job token");
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = next_result(w);
    if (!r || r->type != OCD_RES_WEB_OK || !r->body) fail_setup("the sign-in page refused");
    char *tok = strndup((const char *)r->body, r->body_len);
    ocd_dbres_free(r);

    j = ocd_job_new(OCD_JOB_AUTH, 2);
    if (!j || !tok) fail_setup("job");
    j->method = OCW_AUTH_OIDC;
    snprintf(j->auth_source, sizeof j->auth_source, "%s", OCW_SOURCE_ID_LOCAL);
    if (ocd_job_set_token(j, (const uint8_t *)tok, strlen(tok)) != 0 ||
        ocd_job_set_proof(j, (const uint8_t *)verifier, strlen(verifier)) != 0) fail_setup("job token");
    free(tok);
    ocd_dbwriter_submit(w, j);
    r = next_result(w);
    if (!r || r->type != OCD_RES_AUTH_OK || !r->has_session_token) fail_setup("AUTH refused the page's token");
    memcpy(out, r->session_token, OCW_SESSION_TOKEN_LEN);
    ocd_dbres_free(r);
}

static void rm_db(void) {
    char p[700];
    unlink(g_db);
    snprintf(p, sizeof p, "%s-wal", g_db); unlink(p);
    snprintf(p, sizeof p, "%s-shm", g_db); unlink(p);
}

static int rm_one(const char *p, const struct stat *st, int flag, struct FTW *f) {
    (void)st; (void)flag; (void)f;
    return remove(p);
}
/* At exit, the directory and everything in it: a night runs this process
 * hundreds of times over. */
static void cleanup(void) {
    if (g_dir[0]) nftw(g_dir, rm_one, 16, FTW_DEPTH | FTW_PHYS);
}

/* Once per process: the configuration (development mode, test hooks on, its
 * data in a directory of its own, in memory where /dev/shm is), and the
 * database every input starts from. */
static void setup(void) {
    const char *base = access("/dev/shm", W_OK) == 0 ? "/dev/shm" : (getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    snprintf(g_dir, sizeof g_dir, "%s/oc-fuzz-session-XXXXXX", base);
    if (!mkdtemp(g_dir)) fail_setup("no directory of its own");
    atexit(cleanup);
    char data[600];
    snprintf(data, sizeof data, "%s/data", g_dir);
    mkdir(data, 0700);
    setenv("OPENCHIME_MODE", "development", 1);
    setenv("OPENCHIME_DEV_TEST_HOOKS", "on", 1);
    setenv("OPENCHIME_DATA_DIR", data, 1);
    char err[256];
    if (ocd_config_load(err, sizeof err) != 0) fail_setup(err);

    snprintf(g_db, sizeof g_db, "%s/session.db", g_dir);
    rm_db();
    ocd_dbwriter *w = ocd_dbwriter_start(g_db);
    if (!w) fail_setup("the writer did not start");
    ocd_dbwriter_seam_set_pw_mem(w, 2048);
    if (!ocd_dbwriter_register_local(w, "olive", "olive-session-pw-1", OCW_ROLE_OWNER, 2048) ||
        !ocd_dbwriter_register_local(w, "milo", "milo-session-pw-1", OCW_ROLE_MEMBER, 2048))
        fail_setup("the accounts were not made");
    mint_session(w, "olive", "olive-session-pw-1", g_token[0]);
    mint_session(w, "milo", "milo-session-pw-1", g_token[1]);
    ocd_dbwriter_stop(w);

    FILE *f = fopen(g_db, "rb");
    if (!f) fail_setup("the database is not there");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_tmpl = n > 0 ? malloc((size_t)n) : NULL;
    if (!g_tmpl || fread(g_tmpl, 1, (size_t)n, f) != (size_t)n) fail_setup("reading the database");
    g_tmpl_len = (size_t)n;
    fclose(f);
}

static void fresh_db(void) {
    rm_db();
    FILE *f = fopen(g_db, "wb");
    if (!f || fwrite(g_tmpl, 1, g_tmpl_len, f) != g_tmpl_len) fail_setup("writing the database");
    fclose(f);
}

/* Threads this process started whose start routine has not returned: counted
 * around pthread_create, which the harness's link wraps (-Wl,--wrap,
 * tools/make/tests.mk), as the test binary's does. Counted here rather than read from
 * /proc/self/task, which still lists a thread for a moment after
 * pthread_join has returned for it. Nothing in the daemon leaves a thread by
 * pthread_exit, so a routine's return is its end. */
static int g_running;
struct trampoline { void *(*fn)(void *); void *arg; };
static void *trampoline_main(void *p) {
    struct trampoline t = *(struct trampoline *)p;
    free(p);
    void *r = t.fn(t.arg);
    __atomic_sub_fetch(&g_running, 1, __ATOMIC_ACQ_REL);
    return r;
}
int __real_pthread_create(pthread_t *th, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *th, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *th, const pthread_attr_t *a, void *(*fn)(void *), void *arg) {
    struct trampoline *t = malloc(sizeof *t);
    if (!t) return EAGAIN;
    t->fn = fn; t->arg = arg;
    __atomic_add_fetch(&g_running, 1, __ATOMIC_ACQ_REL);
    int rc = __real_pthread_create(th, a, trampoline_main, t);
    if (rc != 0) { __atomic_sub_fetch(&g_running, 1, __ATOMIC_ACQ_REL); free(t); }
    return rc;
}
static int threads_now(void) { return __atomic_load_n(&g_running, __ATOMIC_ACQUIRE); }

/* Every frame written so far: whole, and read by its type's decoder. */
static void check_output(const ocd_netloop_test *t) {
    size_t len = 0;
    const uint8_t *out = ocd_netloop_seam_output(t, &len);
    size_t pos = 0;
    while (pos < len) {
        if (len - pos < 4) OC_FUZZ_BROKEN(H, "the daemon wrote a partial frame");
        size_t whole = 4 + ((size_t)out[pos] << 24 | (size_t)out[pos + 1] << 16 |
                            (size_t)out[pos + 2] << 8 | out[pos + 3]);
        if (whole > len - pos) OC_FUZZ_BROKEN(H, "the daemon wrote a partial frame");
        ocw_header hdr; ocw_rbuf p;
        if (ocw_parse_frame(out + pos, whole, &hdr, &p) != OCW_OK) OC_FUZZ_BROKEN(H, "the daemon wrote a frame that does not parse");
        int rc = oc_fuzz_decode_server(hdr.msg_type, p.data, p.len);
        if (rc == OC_FUZZ_NOT_SENT) {
            fprintf(stderr, "fuzz " H ": type 0x%04x\n", hdr.msg_type);
            OC_FUZZ_BROKEN(H, "the daemon wrote a frame of a type it does not send");
        }
        if (rc != OCW_OK) {
            fprintf(stderr, "fuzz " H ": type 0x%04x, %d\n", hdr.msg_type, rc);
            OC_FUZZ_BROKEN(H, "the daemon wrote a frame its type's decoder refuses");
        }
        pos += whole;
    }
}

static int feed(ocd_netloop_test *t, const uint8_t *data, size_t len) {
    int open = ocd_netloop_seam_feed(t, data, len);
    check_output(t);
    ocd_netloop_seam_take(t);
    if (ocd_netloop_seam_wrote_after_close(t)) OC_FUZZ_BROKEN(H, "the daemon wrote to a closed connection");
    return open;
}

int oc_fuzz_session(const uint8_t *data, size_t len) {
    if (!g_tmpl) setup();
    if (len < 1) return 0;
    const int member = data[0] & 1;
    const size_t before = (data[0] >> 1) & 7;
    static char buf[1u << 20];
    const char *part[OC_SESSION_PARTS]; size_t plen[OC_SESSION_PARTS];
    if (len - 1 + OC_SESSION_PARTS > sizeof buf) return 0;
    oc_fuzz_split(data + 1, len - 1, OC_SESSION_PARTS, buf, part, plen);

    const int threads0 = threads_now();
    fresh_db();
    ocd_dbwriter *w = ocd_dbwriter_start(g_db);
    if (!w) fail_setup("the writer did not start");
    ocd_dbwriter_seam_set_pw_mem(w, 2048);
    ocd_netloop_test *t = ocd_netloop_seam_start(w);
    if (!t || !ocd_netloop_seam_open(t, "198.51.100.7")) fail_setup("the seam did not start");

    uint8_t fb[512]; ocw_wbuf fw;
    ocw_wbuf_init(&fw, fb, sizeof fb);
    ocw_hello hello = { OCW_PROTOCOL_VERSION, OCW_PROTOCOL_VERSION, ocw_slice_str("fuzz") };
    if (ocw_encode_hello(&fw, &hello) != OCW_OK) fail_setup("HELLO");
    int open = feed(t, fb, fw.len);
    for (size_t i = 0; i < OC_SESSION_PARTS && open; i++) {
        if (i == before) {
            ocw_wbuf_init(&fw, fb, sizeof fb);
            ocw_auth a = { OCW_AUTH_SESSION, { NULL, 0 }, { g_token[member], OCW_SESSION_TOKEN_LEN }, { NULL, 0 }, { NULL, 0 } };
            if (ocw_encode_auth(&fw, OCW_PROTOCOL_VERSION, &a) != OCW_OK) fail_setup("AUTH");
            open = feed(t, fb, fw.len);
            if (!open) break;
        }
        if (plen[i]) open = feed(t, (const uint8_t *)part[i], plen[i]);
    }

    ocd_netloop_seam_stop(t);
    ocd_dbwriter_stop(w);
    if (threads_now() != threads0) OC_FUZZ_BROKEN(H, "a thread was left running");
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_session(data, size); }
