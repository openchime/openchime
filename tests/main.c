/* Entry point for the single OpenChime test binary. Each suite lives in its own
 * translation unit under tests/, uses the shared CHECK macro (tests/check.h),
 * and exposes a run_<suite>_tests() returning its failure count. Built by
 * `make test`; a non-zero total exits non-zero and fails the run. In-process
 * integration suites (TLS, event loop) live here too; the black-box end-to-end
 * run against a real daemon is scripts/test/suite/e2e.sh, also in `make test`.
 *
 * SUITES[] below is the one list of the suites and of where each runs
 * (docs/details/TESTING.md, "The suite"): `build/tests --list all|threads`
 * prints the names the scripts select by. */

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <sqlite3.h>
#include "check.h"
#include "config.h"
#include "migrate.h"

/* Every connection this binary opens -- a suite's own beside the daemon's --
 * is given the SQL functions the daemon registers on each of its own
 * (oc_migrate_functions), as SQLite opens it: a suite that writes `messages`
 * or reads an excerpt on a connection of its own runs the same triggers and
 * queries the daemon does. The daemon's code still registers them itself on
 * its connections (dbwriter.c, sql_functions), as it does in production. */
static int test_sql_functions_ext(sqlite3 *db, char **err, const sqlite3_api_routines *api) {
    (void)err; (void)api;
    oc_migrate_functions(db);
    return SQLITE_OK;
}

int run_protocol_tests(void);
int run_callsig_tests(void);
int run_framebuf_tests(void);
int run_migrate_tests(void);
int run_auth_tests(void);
int run_jwt_tests(void);
int run_demolimits_tests(void);
int run_joinrules_tests(void);
int run_idtoken_tests(void);
int run_relaykeys_tests(void);
int run_totp_tests(void);
int run_webauthn_tests(void);
int run_proxyproto_tests(void);
int run_signin_tests(void);
int run_tkqr_tests(void);
int run_devicecodes_tests(void);
int run_ratelimit_tests(void);
int run_idmap_tests(void);
int run_srccount_tests(void);
int run_clock_tests(void);
int run_authpool_tests(void);
int run_ioloop_tests(void);
int run_roles_tests(void);
int run_dbwriter_tests(void);
int run_http_tests(void);
int run_webhook_payload_tests(void);
int run_sigv4_tests(void);
int run_blob_s3_tests(void);
int run_blob_cache_tests(void);
int run_xferpool_tests(void);
int run_preview_tests(void);
int run_mcp_tests(void);
int run_oauth_tests(void);
int run_storage_tests(void);
int run_config_tests(void);
int run_slow_blob_tests(void);
int run_audio_tests(void);
int run_listen_tests(void);
int run_media_tests(void);
int run_video_media_tests(void);
int run_emoji_tests(void);
int run_tls_tests(void);
int run_acme_tests(void);
int run_netloop_tests(void);
int run_client_core_tests(void);
int run_enroll_tests(void);
int run_push_tests(void);
int run_invite_mail_tests(void);
int run_central_invites_tests(void);
int run_webhooks_out_tests(void);
int run_address_report_tests(void);
int run_release_notes_tests(void);
int run_mention_tests(void);
int run_searchq_tests(void);
int run_richtext_tests(void);
int run_table_tests(void);
int run_url_tests(void);
int run_sock_tests(void);
int run_speakable_tests(void);
int run_action_tests(void);
int run_spoken_tests(void);
int run_motion_tests(void);
int run_ttskit_tests(void);
int run_nnkit_tests(void);
int run_sumkit_tests(void);
int run_sttkit_tests(void);
int run_recognizer_parity_tests(void);
int run_guesser_parity_tests(void);
int run_hang_selftest_tests(void);
int run_tts_worker_tests(void);
int run_export_tests(void);
int run_callrec_tests(void);
int run_callrec_media_tests(void);
int run_export_wire_tests(void);
int run_export_media_tests(void);
int run_summary_tests(void);
int run_voice_pick_tests(void);
int run_tts_data_tests(void);
int run_stt_tests(void);
int run_voice_tests(void);
int run_voice_parity_tests(void);
int run_unfurl_tests(void);
int run_sdltext_map_tests(void);
int run_sdltext_unicode_tests(void);
int run_theme_tests(void);
int run_typeface_tests(void);
int run_e2e_tests(void);
int run_pdm_crypto_tests(void);
int run_call_media_tests(void);
int run_share_media_tests(void);
int run_ui_harness_tests(void);

/* ---- when the binary itself dies ---------------------------------------------
 *
 * A crash used to leave nothing: standard output is block-buffered into CI's
 * pipe, so even the name of the suite running went down with the process, and
 * there was no backtrace -- one crash on CI was knowable only as "Segmentation
 * fault (core dumped)". So the output is line-buffered, the suite running is
 * named, and a fatal signal prints where it happened: the faulting address, the
 * crashing thread's stack resolved to file and line, and -- where gdb is
 * installed, as it is on CI -- every thread's stack, since the thread that
 * faults is often not the one that broke what it touched. Then the signal is
 * raised again, so the exit status is the one it would have been. */

#include <execinfo.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *volatile g_suite = "(before the first suite)";

/* Checks that could not run here (tests/check.h SKIP), summed over the suites. */
int oc_test_skips;
static int g_skips;
static struct timespec g_start;

static double elapsed_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)(t.tv_sec - g_start.tv_sec) + (double)(t.tv_nsec - g_start.tv_nsec) / 1e9;
}

/* Only what a signal handler may do, until the stacks are printed: the process
 * is already lost, but a handler that deadlocks in malloc prints nothing. */
static void say(const char *s) { ssize_t n = write(2, s, strlen(s)); (void)n; }

static void on_fatal(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    char line[256];
    snprintf(line, sizeof line, "\n*** FATAL: %s in suite %s at %.1fs, address %p, thread %ld\n",
             strsignal(sig), g_suite, elapsed_s(), si ? si->si_addr : NULL, (long)gettid());
    say(line);
    /* The crashing thread's stack, resolved by addr2line against this binary. */
    void *pc[64];
    int n = backtrace(pc, 64);
    say("*** the crashing thread:\n");
    backtrace_symbols_fd(pc, n, 2);
    char cmd[4096];
    int at = snprintf(cmd, sizeof cmd, "addr2line -f -C -i -p -e /proc/%ld/exe", (long)getpid());
    char **sym = backtrace_symbols(pc, n);
    for (int i = 0; sym && i < n && at < (int)sizeof cmd - 40; i++) {
        /* "./build/tests(+0x1a2b3)" or "./build/tests(fn+0x10) [0x55..]": the
         * offset in the file is what addr2line wants for a position-independent
         * binary; a frame in another library is skipped. */
        const char *o = strstr(sym[i], "(+0x");
        if (!o || !strstr(sym[i], "tests")) continue;
        at += snprintf(cmd + at, sizeof cmd - at, " %.*s", (int)strcspn(o + 2, ")"), o + 2);
    }
    free(sym);
    say("*** resolved:\n");
    if (system(cmd) != 0) say("(addr2line failed)\n");
    /* Every thread, from gdb attached to this process, if there is a gdb. */
    pid_t me = getpid(), child = fork();
    if (child == 0) {
        char pid[32];
        snprintf(pid, sizeof pid, "%ld", (long)me);
        execlp("gdb", "gdb", "-p", pid, "-batch", "-nx", "-ex", "set pagination off",
               "-ex", "set debuginfod enabled off",
               "-ex", "thread apply all bt", (char *)NULL);
        say("(no gdb: only the crashing thread's stack above)\n");
        _exit(0);
    }
    if (child > 0) { int st; waitpid(child, &st, 0); }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void crash_report_install(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    clock_gettime(CLOCK_MONOTONIC, &g_start);
    /* gdb attaches from a child, which Yama's default ptrace scope allows only if
     * this process says so. */
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
    /* Its own stack, so a stack overflow is reported too. */
    static char alt[1 << 16];
    stack_t ss = { .ss_sp = alt, .ss_size = sizeof alt, .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fatal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    int sigs[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
}

/* Run one suite, or not: OC_TEST_ONLY is a comma-separated list of names to run
 * ("media,audio" runs run_media_tests and run_audio_tests), empty for all. With
 * OC_TEST_REPEAT the whole selection runs that many times. Both exist for
 * hunting a crash that appears once in fifty runs: the alternative is a
 * minute of unrelated suites per attempt. Unset, nothing changes. */
static const char *g_only;

/* OC_TEST_EXCEPT is the opposite list: the suites NOT to run. The scripts
 * select by OC_TEST_ONLY and the table's own lists (--list, below). */
static const char *g_except;

static int listed(const char *list, const char *name) {
    for (const char *p = list; p && *p; ) {
        size_t n = strcspn(p, ",");
        if (n && memmem(name, strlen(name), p, n)) return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}

/* Whether the list names `name` whole: "voice_parity" or
 * "run_voice_parity_tests", not "voice". A UI or MANUAL suite runs only when
 * named so, so a filter meant for others never starts one. */
static int named(const char *list, const char *name) {
    for (const char *p = list; p && *p; ) {
        size_t n = strcspn(p, ",");
        size_t len = strlen(name);
        if (n == len && !memcmp(p, name, n)) return 1;
        if (len > 10 && n == len - 10 && !strncmp(name, "run_", 4) && !strcmp(name + len - 6, "_tests") &&
            !memcmp(p, name + 4, n))
            return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}

static int suite_wanted(const char *name) {
    if (g_except && *g_except && listed(g_except, name)) return 0;
    return !g_only || !*g_only || listed(g_only, name);
}

/* The suites a run selected, so a filter that names nothing fails rather than
 * passing empty. */
static int g_ran;

/* How long each suite took, printed slowest first at the end: the suite has a
 * budget (docs/details/TESTING.md, "The suite"), and this says where it goes. */
static struct { const char *name; double s; } g_times[128];
static int g_ntimes;

static void record_time(const char *name, double s) {
    if (g_ntimes < (int)(sizeof g_times / sizeof g_times[0])) {
        g_times[g_ntimes].name = name;
        g_times[g_ntimes].s = s;
        g_ntimes++;
    }
}

static int by_time(const void *a, const void *b) {
    double x = *(const double *)((const char *)a + offsetof(__typeof__(g_times[0]), s));
    double y = *(const double *)((const char *)b + offsetof(__typeof__(g_times[0]), s));
    return x < y ? 1 : x > y ? -1 : 0;
}

static void print_times(void) {
    qsort(g_times, (size_t)g_ntimes, sizeof g_times[0], by_time);
    printf("\nsuite times (%.1fs in all):\n", elapsed_s());
    for (int i = 0; i < g_ntimes; i++) printf("  %7.1fs  %s\n", g_times[i].s, g_times[i].name);
}

/* Every suite, and where it runs:
 *   ALL      in the suite (`make test`, before every push and once in the
 *            release-candidate), plainly, with its timing judged. A suite
 *            slower than the suite's budget -- `make test` prints each
 *            suite's time, slowest first -- is made faster, not moved.
 *   THREADS  its code starts threads, so the nightly suite also runs it under
 *            ThreadSanitizer (`make test-nightly PART=threads`); PLAIN, it does
 *            not. Checked at run time, not trusted (thread_unlisted, below).
 *            TIMED and WALK start threads too and are named for what they
 *            are -- a suite with timer tests, an end-to-end walk of the daemon
 *            or the client, or real-time media -- and run under the sanitizer
 *            as THREADS does. */
/* UI is the UI harness (tests/ui/, docs/details/TESTING.md "The UI harness"):
 * it drives the desktop build on a desktop, so it is not in the suite and runs
 * only when named (`make test-ui`). MANUAL is a check made once, to show an
 * engine matches its published model, kept for a change to that engine or its
 * committed data: not in the suite either, and run only when named
 * (`OC_TEST_ONLY=voice_parity,recognizer_parity,guesser_parity build/tests`,
 * TESTING.md §2.2). */
enum suite_tier { ALL, UI, MANUAL };
enum { PLAIN = 0, THREADS = 1, TIMED = 2, WALK = 3 };
#define S(fn, tier, threads) { #fn, fn, tier, threads }
static const struct suite {
    const char *name;
    int (*fn)(void);
    enum suite_tier tier;
    int threads;
} SUITES[] = {
    S(run_protocol_tests,        ALL,  PLAIN),
    S(run_framebuf_tests,        ALL,  PLAIN),
    S(run_migrate_tests,         ALL,  PLAIN),
    S(run_auth_tests,            ALL,  PLAIN),
    S(run_jwt_tests,             ALL,  PLAIN),
    S(run_demolimits_tests,      ALL,  PLAIN),
    S(run_joinrules_tests,       ALL,  PLAIN),
    S(run_idtoken_tests,         ALL,  PLAIN),
    S(run_relaykeys_tests,       ALL,  THREADS),
    S(run_totp_tests,            ALL,  PLAIN),
    S(run_webauthn_tests,        ALL,  PLAIN),
    S(run_proxyproto_tests,      ALL,  PLAIN),
    S(run_signin_tests,          ALL,  THREADS),
    S(run_tkqr_tests,            ALL,  PLAIN),
    S(run_devicecodes_tests,     ALL,  PLAIN),
    S(run_ratelimit_tests,       ALL,  PLAIN),
    S(run_idmap_tests,           ALL,  PLAIN),
    S(run_srccount_tests,        ALL,  PLAIN),
    S(run_clock_tests,           ALL,  THREADS),
    S(run_authpool_tests,        ALL,  THREADS),
    S(run_ioloop_tests,          ALL,  THREADS),
    S(run_roles_tests,           ALL,  PLAIN),
    S(run_dbwriter_tests,        ALL,  WALK),
    S(run_http_tests,            ALL,  PLAIN),
    S(run_webhook_payload_tests, ALL,  PLAIN),
    S(run_sigv4_tests,           ALL,  PLAIN),
    S(run_blob_s3_tests,         ALL,  THREADS),
    S(run_blob_cache_tests,      ALL,  THREADS),
    S(run_xferpool_tests,        ALL,  THREADS),
    S(run_preview_tests,         ALL,  THREADS),
    S(run_mcp_tests,             ALL,  PLAIN),
    S(run_oauth_tests,           ALL,  PLAIN),
    S(run_config_tests,          ALL,  PLAIN),
    S(run_storage_tests,         ALL,  THREADS),
    S(run_slow_blob_tests,       ALL,  THREADS),
    S(run_audio_tests,           ALL,  PLAIN),
    S(run_listen_tests,          ALL,  PLAIN),
    S(run_media_tests,           ALL,  WALK),
    S(run_export_media_tests,    ALL,  WALK),
    S(run_callrec_media_tests,   ALL,  WALK),
    S(run_video_media_tests,     ALL,  THREADS),
    S(run_emoji_tests,           ALL,  PLAIN),
    S(run_tls_tests,             ALL,  THREADS),
    S(run_acme_tests,            ALL,  THREADS),
    S(run_netloop_tests,         ALL,  WALK),
    S(run_client_core_tests,     ALL,  WALK),
    S(run_callsig_tests,         ALL,  PLAIN),
    S(run_enroll_tests,          ALL,  THREADS),
    S(run_push_tests,            ALL,  THREADS),
    S(run_invite_mail_tests,     ALL,  THREADS),
    S(run_central_invites_tests, ALL,  THREADS),
    S(run_webhooks_out_tests,    ALL,  THREADS),
    S(run_address_report_tests,  ALL,  THREADS),
    S(run_release_notes_tests,   ALL,  THREADS),
    S(run_mention_tests,         ALL,  PLAIN),
    S(run_searchq_tests,         ALL,  PLAIN),
    S(run_richtext_tests,        ALL,  PLAIN),
    S(run_table_tests,           ALL,  PLAIN),
    S(run_url_tests,             ALL,  PLAIN),
    S(run_sock_tests,            ALL,  PLAIN),
    S(run_speakable_tests,       ALL,  PLAIN),
    S(run_action_tests,          ALL,  PLAIN),
    S(run_spoken_tests,          ALL,  PLAIN),
    S(run_motion_tests,          ALL,  PLAIN),
    S(run_nnkit_tests,           ALL,  PLAIN),
    S(run_sumkit_tests,          ALL,  PLAIN),
    S(run_ttskit_tests,          ALL,  PLAIN),
    S(run_tts_worker_tests,      ALL,  THREADS),
    S(run_export_tests,          ALL,  THREADS),
    S(run_callrec_tests,         ALL,  THREADS),
    S(run_export_wire_tests,     ALL,  THREADS),
    S(run_summary_tests,         ALL,  WALK),
    S(run_voice_pick_tests,      ALL,  PLAIN),
    S(run_tts_data_tests,        ALL,  PLAIN),
    S(run_sttkit_tests,          ALL,  PLAIN),
    S(run_stt_tests,             ALL,  THREADS),
    S(run_voice_tests,           ALL,  PLAIN),
    S(run_voice_parity_tests,    MANUAL, PLAIN),
    S(run_recognizer_parity_tests, MANUAL, PLAIN),
    S(run_guesser_parity_tests,  MANUAL, PLAIN),
    S(run_hang_selftest_tests,   MANUAL, PLAIN),
    S(run_unfurl_tests,          ALL,  PLAIN),
    S(run_sdltext_map_tests,     ALL,  PLAIN),
    S(run_sdltext_unicode_tests, ALL,  PLAIN),
    S(run_theme_tests,           ALL,  PLAIN),
    S(run_typeface_tests,        ALL,  PLAIN),
    S(run_e2e_tests,             ALL,  PLAIN),
    S(run_pdm_crypto_tests,      ALL,  PLAIN),
    S(run_call_media_tests,      ALL,  PLAIN),
    S(run_share_media_tests,     ALL,  THREADS),
    S(run_ui_harness_tests,      UI,   WALK),
};
#undef S
enum { N_SUITES = sizeof SUITES / sizeof SUITES[0] };

/* A suite this run takes: a UI or MANUAL suite only when OC_TEST_ONLY names it
 * whole (named, above). */
static int suite_runs(const struct suite *s) {
    if ((s->tier == UI || s->tier == MANUAL) && !(g_only && *g_only && named(g_only, s->name))) return 0;
    return suite_wanted(s->name);
}

/* Which suites start threads (TESTING.md §2.4). Only those marked THREADS in
 * SUITES[] run under ThreadSanitizer, and whether a suite starts one depends
 * on the code it calls, not on words in its file -- so the plain test binary
 * is linked with -Wl,--wrap=pthread_create, and every thread a suite starts is
 * seen here. The ThreadSanitizer binary is not wrapped: its
 * __real_pthread_create stays unresolved (weak) and this is never called. */
static volatile int g_thread_started;
extern int __real_pthread_create(pthread_t *t, const pthread_attr_t *a,
                                 void *(*fn)(void *), void *arg) __attribute__((weak));
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg) {
    __atomic_store_n(&g_thread_started, 1, __ATOMIC_RELAXED);
    return __real_pthread_create(t, a, fn, arg);
}

/* A suite that started a thread and is not marked THREADS would never run
 * under the sanitizer: a failure, naming where to mark it. */
static int thread_unlisted(const struct suite *su) {
    if (!__atomic_load_n(&g_thread_started, __ATOMIC_RELAXED) || su->threads) return 0;
    printf("  FAIL %s starts a thread but is not marked THREADS in SUITES[] (tests/main.c)\n", su->name);
    return 1;
}

/* One suite in this process, named first, so the output says what was running
 * when it died. */
/* ---- the hang guard ------------------------------------------------------------
 *
 * Tests wait on events, never on time (TESTING.md §2.3), so an event that never
 * comes is a hang. A suite still running after OC_TEST_HANG_S seconds (600
 * unless set) is stopped here: its name and the last check it passed are
 * printed, and the run exits 3. A guard against a hang, never a verdict on
 * speed -- it is far longer than any suite takes. Async-signal-safe: write(2)
 * and _exit only. */
static void hang_write(const char *s) { ssize_t r = write(2, s, strlen(s)); (void)r; }
static void on_hang(int sig) {
    (void)sig;
    char num[24]; int n = __atomic_load_n(&oc_check_last_line, __ATOMIC_RELAXED), i = (int)sizeof num - 1;
    num[i] = '\0';
    do { num[--i] = (char)('0' + n % 10); n /= 10; } while (n && i > 0);
    const char *file = __atomic_load_n(&oc_check_last_file, __ATOMIC_RELAXED);
    hang_write("\nHANG: ");
    hang_write(g_suite ? g_suite : "?");
    hang_write(" did not finish within OC_TEST_HANG_S; the last check it passed: ");
    hang_write(file ? file : "none");
    if (file) { hang_write(":"); hang_write(num + i); }
    hang_write("\n");
    _exit(3);
}
static unsigned hang_s(void) {
    const char *v = getenv("OC_TEST_HANG_S");
    long s = v && *v ? strtol(v, NULL, 10) : 600;
    return s > 0 ? (unsigned)s : 600u;
}

/* A suite that waits for an event that never comes: the guard's own test
 * (MANUAL: OC_TEST_ONLY=hang_selftest OC_TEST_HANG_S=1 build/tests exits 3,
 * naming it). */
int run_hang_selftest_tests(void) {
    printf("hang_selftest: waits for what never comes, so the hang guard stops it\n");
    CHECK(1);
    static volatile int never;
    WAIT_UNTIL(never);
    return failures;
}

static int run_here(const struct suite *su) {
    g_suite = su->name;
    oc_check_last_file = NULL; oc_check_last_line = 0;
    signal(SIGALRM, on_hang);
    alarm(hang_s());
    double t0 = elapsed_s();
    __atomic_store_n(&g_thread_started, 0, __ATOMIC_RELAXED);
    int failed = su->fn();
    alarm(0);
    failed += thread_unlisted(su);
    record_time(su->name, elapsed_s() - t0);
    return failed;
}

/* ---- suites side by side ------------------------------------------------------
 *
 * Nearly all of a run is waiting -- on timers, sockets, real-time audio and
 * video -- so OC_TEST_JOBS=N runs up to N suites at once, each in a process of
 * its own: what one suite does to its process (environment, test knobs, signal
 * handlers) stays there. A suite's output goes to a file and is printed whole
 * when it ends, so suites do not interleave. Each suite's databases are its
 * own, and a suite that listens takes its port from the kernel (TESTING.md
 * §2.4).
 * Unset or 1, the suites run one after another in this process. */

typedef struct { pid_t pid; const struct suite *su; FILE *out; int rd; double t0; } job;

/* Fork one suite. Its failure count and time come back on a pipe; a suite that
 * dies sends nothing, and its exit status says how it ended. */
static int job_start(job *j, const struct suite *su) {
    int fds[2];
    j->su = su; j->t0 = elapsed_s();
    j->out = tmpfile();
    if (!j->out || pipe(fds) != 0) { if (j->out) fclose(j->out); return -1; }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) { fclose(j->out); close(fds[0]); close(fds[1]); return -1; }
    if (pid == 0) {
        close(fds[0]);
        dup2(fileno(j->out), STDOUT_FILENO);
        dup2(fileno(j->out), STDERR_FILENO);
        g_ntimes = 0;
        printf("--- %s\n", su->name);
        int failed = run_here(su);
        double t = g_ntimes ? g_times[0].s : 0;
        int skipped = oc_test_skips;
        fflush(NULL);
        if (write(fds[1], &failed, sizeof failed) != (ssize_t)sizeof failed ||
            write(fds[1], &t, sizeof t) != (ssize_t)sizeof t ||
            write(fds[1], &skipped, sizeof skipped) != (ssize_t)sizeof skipped) _exit(3);
        exit(0);
    }
    close(fds[1]);
    j->pid = pid; j->rd = fds[0];
    return 0;
}

/* Wait for one of the running suites to end; print its output and return its
 * failures (1 for one that died without saying). */
static int job_reap(job *jobs, int *n) {
    int status;
    pid_t pid = waitpid(-1, &status, 0);
    if (pid < 0) return 1;
    int k = 0;
    while (k < *n && jobs[k].pid != pid) k++;
    if (k == *n) return 0;
    job *j = &jobs[k];
    int failed = -1; double t = elapsed_s() - j->t0;
    int skipped = 0;
    if (read(j->rd, &failed, sizeof failed) != (ssize_t)sizeof failed || read(j->rd, &t, sizeof t) != (ssize_t)sizeof t ||
        read(j->rd, &skipped, sizeof skipped) != (ssize_t)sizeof skipped)
        failed = -1;
    else g_skips += skipped;
    close(j->rd);
    fflush(stdout);
    rewind(j->out);
    char buf[8192]; size_t got;
    while ((got = fread(buf, 1, sizeof buf, j->out)) > 0) fwrite(buf, 1, got, stdout);
    fclose(j->out);
    if (failed < 0) {
        if (WIFSIGNALED(status)) printf("  FAIL %s died: %s\n", j->su->name, strsignal(WTERMSIG(status)));
        else printf("  FAIL %s exited %d without its result\n", j->su->name, WEXITSTATUS(status));
        failed = 1;
    }
    fflush(stdout);
    record_time(j->su->name, t);
    jobs[k] = jobs[--*n];
    return failed;
}

static int run_parallel(int max_jobs) {
    job jobs[64];
    if (max_jobs > (int)(sizeof jobs / sizeof jobs[0])) max_jobs = (int)(sizeof jobs / sizeof jobs[0]);
    int n = 0, total = 0;
    for (int i = 0; i < N_SUITES; i++) {
        if (!suite_runs(&SUITES[i])) continue;
        g_ran++;
        if (n == max_jobs) total += job_reap(jobs, &n);
        if (job_start(&jobs[n], &SUITES[i]) == 0) n++;
        else { printf("  FAIL %s: could not start\n", SUITES[i].name); total++; }
    }
    while (n > 0) total += job_reap(jobs, &n);
    return total;
}

/* --list all|threads: the names of the suites `make test` runs (every one but
 * the UI harness's) or the nightly ThreadSanitizer pass runs (those that start
 * threads: THREADS, TIMED and WALK), one per line, from SUITES[]. */
static int list_suites(const char *which) {
    int all = which && !strcmp(which, "all"), threads = which && !strcmp(which, "threads");
    if (!all && !threads) {
        fprintf(stderr, "usage: tests --list all|threads\n");
        return 2;
    }
    for (int i = 0; i < N_SUITES; i++)
        if (SUITES[i].tier != UI && SUITES[i].tier != MANUAL && (all || SUITES[i].threads != PLAIN))
            printf("%s\n", SUITES[i].name);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--list")) return list_suites(argc > 2 ? argv[2] : NULL);
    if (argc > 1) {
        fprintf(stderr, "usage: tests [--list all|threads]\n");
        return 2;
    }
    crash_report_install();
    sqlite3_auto_extension((void (*)(void))test_sql_functions_ext);
    /* The suites run in development mode (CONFIG.md "Mode"): the daemon's
     * OPENCHIME_DEV_* rows and the clients' inputs are read. Not overwritten,
     * so a run may try another mode. */
    setenv("OPENCHIME_MODE", "development", 0);
    /* The suites sign in as a person does, through the daemon's page
     * (tests/testsignin.h, AUTH.md §8.10). */
    oc_config_load(NULL, 0);   /* the writer reads its configuration */
    g_only = getenv("OC_TEST_ONLY");
    g_except = getenv("OC_TEST_EXCEPT");
    const char *rep = getenv("OC_TEST_REPEAT");
    int rounds = rep && *rep ? atoi(rep) : 1;
    if (rounds < 1) rounds = 1;
    const char *jv = getenv("OC_TEST_JOBS");
    int max_jobs = jv && *jv ? atoi(jv) : 1;
    int total = 0;
    for (int round = 0; round < rounds; round++) {
        if (rounds > 1) printf("=== round %d of %d\n", round + 1, rounds);
        if (max_jobs > 1) { total += run_parallel(max_jobs); continue; }
        for (int i = 0; i < N_SUITES; i++)
            if (suite_runs(&SUITES[i])) { g_ran++; total += run_here(&SUITES[i]); }
    }
    if (g_ran == 0) { printf("\nFAILED: the selection names no suite\n"); return 1; }
    print_times();
    g_skips += oc_test_skips;   /* the suites run in this process */
    if (g_skips) printf("\n%d check(s) skipped: see the SKIP lines above (in CI each is a failure)\n", g_skips);
    if (total == 0) { printf("\nOK: all suites passed\n"); return 0; }
    printf("\nFAILED: %d check(s) across all suites\n", total);
    return 1;
}
