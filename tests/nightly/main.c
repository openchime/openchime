/* The runner of a test folder's binary. Each suite is a file of the folder (or
 * of a library's own tests/<suite>/ folder), uses the CHECK macro (check.h) and
 * exposes run_<suite>_tests(), returning its failure count. The table of
 * suites is not written here: make generates it from the files it finds
 * (suites.inc, docs/STRUCTURE.md §6), so a suite exists because its file does.
 * A non-zero total exits non-zero and fails the run. */

#include <stddef.h>
#include <stdio.h>
#include <sqlite3.h>
#include "check.h"
#include "ocd/config.h"
#include "ocd/migrate.h"
#include "driver.h"

/* Every connection this binary opens -- a suite's own beside the daemon's --
 * is given the SQL functions the daemon registers on each of its own
 * (ocd_migrate_functions), as SQLite opens it: a suite that writes `messages`
 * or reads an excerpt on a connection of its own runs the same triggers and
 * queries the daemon does. The daemon's code still registers them itself on
 * its connections (dbwriter.c, sql_functions), as it does in production. */
static int test_sql_functions_ext(sqlite3 *db, char **err, const sqlite3_api_routines *api) {
    (void)err; (void)api;
    ocd_migrate_functions(db);
    return SQLITE_OK;
}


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

/* Checks that could not run here (tests/nightly/check.h SKIP), summed over the suites. */
int oc_test_skips;
/* Flows run (tests/nightly/check.h FLOW), summed over the suites, and the one running. */
int oc_flows_run;
const char *volatile oc_flow_name = "(none)";
/* The run's mode and its trace (driver.h). */
int oc_ui_baseline;
FILE *oc_ui_trace;
/* The ports given out and the programs started in this flow (testenv.h). */
int oc_test_ports, oc_test_starts;
/* The baseline report's lists and the frame names used (driver.h). */
char  *oc_ui_list[3];
size_t oc_ui_list_len[3], oc_ui_list_cap[3];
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
    if (sig == SIGALRM) {
        /* A flow past its limit (check.h OC_FLOW_SECONDS): where it is waiting. */
        snprintf(line, sizeof line, "\n*** FATAL: flow %s in suite %s ran past %d s, at %.1fs; it is stopped, and the run with it\n",
                 oc_flow_name, g_suite, OC_FLOW_SECONDS, elapsed_s());
        say(line);
        say("*** the trace's last lines (" UI_TRACE_FILE "):\n");
        if (system("tail -n 40 " UI_TRACE_FILE " >&2") != 0) say("(no trace)\n");
    } else {
        snprintf(line, sizeof line, "\n*** FATAL: %s in suite %s at %.1fs, address %p, thread %ld\n",
                 strsignal(sig), g_suite, elapsed_s(), si ? si->si_addr : NULL, (long)gettid());
        say(line);
    }
    const char *lf = oc_check_last_file;
    if (lf) { snprintf(line, sizeof line, "*** the last check it passed: %s:%d\n", lf, oc_check_last_line); say(line); }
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
    int sigs[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGALRM };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
}

/* The suites a run names as its arguments, none for every suite. A name
 * matches whole, and one that is no suite is refused before anything runs. */
static char **g_only;
static int g_nonly;

static int suite_wanted(const char *name) {
    if (g_nonly == 0) return 1;
    for (int i = 0; i < g_nonly; i++)
        if (!strcmp(g_only[i], name)) return 1;
    return 0;
}

/* The suites a run selected, so a filter that names nothing fails rather than
 * passing empty. */
static int g_ran;

/* How long each suite took and how many flows it ran, printed in the order
 * they ran at the end, with the total. */
static struct { const char *name; double s; int flows; } g_times[256];
static int g_ntimes;

static void record_time(const char *name, double s, int flows) {
    if (g_ntimes < (int)(sizeof g_times / sizeof g_times[0])) {
        g_times[g_ntimes].name = name;
        g_times[g_ntimes].s = s;
        g_times[g_ntimes].flows = flows;
        g_ntimes++;
    }
}

static void print_times(void) {
    int flows = 0;
    printf("\nsuites: flows and time\n");
    for (int i = 0; i < g_ntimes; i++) {
        printf("  %-16s %5d flows %8.1fs\n", g_times[i].name, g_times[i].flows, g_times[i].s);
        flows += g_times[i].flows;
    }
    printf("  %-16s %5d flows %8.1fs\n", "total", flows, elapsed_s());
}

/* Every suite of this binary, in the order make found them (suites.inc:
 * one SUITE(name) per file). */
#define SUITE(name) int run_##name##_tests(void);
#include "suites.inc"
#undef SUITE
#define SUITE(name) { #name, run_##name##_tests },
static const struct suite {
    const char *name;
    int (*fn)(void);
} SUITES[] = {
#include "suites.inc"
};
#undef SUITE
enum { N_SUITES = sizeof SUITES / sizeof SUITES[0] };

/* One suite, named first, so the output says what was running when it died. */
static int run_here(const struct suite *su) {
    g_suite = su->name;
    printf("== %s\n", su->name);
    fflush(stdout);
    oc_check_last_file = NULL; oc_check_last_line = 0;
    double t0 = elapsed_s();
    int f0 = oc_flows_run;
    int failed = su->fn();
    record_time(su->name, elapsed_s() - t0, oc_flows_run - f0);
    return failed;
}

int main(int argc, char **argv) {
    /* `--baseline` first: the baseline frames are written, not compared (make test-baseline). */
    if (argc > 1 && !strcmp(argv[1], "--baseline")) {
        /* Frames are captured on the runner the proof compares on, and nowhere
         * else: this machine's are not the runner's. */
        const char *gha = getenv("GITHUB_ACTIONS");
        if (!gha || strcmp(gha, "true") != 0) {
            fprintf(stderr, "tests-nightly: a baseline is captured on GitHub's runner only, by test-baseline.yml; nothing was run\n");
            return 2;
        }
        oc_ui_baseline = 1;
        argv++;
        argc--;
    }
    for (int a = 1; a < argc; a++) {
        int known = 0;
        for (int i = 0; i < N_SUITES && !known; i++) known = !strcmp(SUITES[i].name, argv[a]);
        if (!known) {
            fprintf(stderr, "%s: %s is not a suite; the suites are:\n", argv[0], argv[a]);
            for (int i = 0; i < N_SUITES; i++) fprintf(stderr, "  %s\n", SUITES[i].name);
            return 2;
        }
    }
    g_only = argv + 1;
    g_nonly = argc - 1;
    crash_report_install();
    sqlite3_auto_extension((void (*)(void))test_sql_functions_ext);
    /* The suites run in development mode (CONFIG.md "Mode"): the daemon's
     * OPENCHIME_DEV_* rows and the clients' inputs are read. Not overwritten,
     * so a run may try another mode. */
    setenv("OPENCHIME_MODE", "development", 0);
    ocd_config_load(NULL, 0);   /* the writer reads its configuration */
    /* The trace, this run's alone. */
    mkdir("build", 0755);
    mkdir("build/ui-out", 0755);
    oc_ui_trace = fopen(UI_TRACE_FILE, "w");
    if (oc_ui_trace) setvbuf(oc_ui_trace, NULL, _IOLBF, 0);
    else fprintf(stderr, "cannot write %s\n", UI_TRACE_FILE);
    /* A baseline run's before-and-after images are this run's alone. */
    if (ui_baseline() == 1) oc_test_rmtree(UI_CHANGED);
    int total = 0;
    for (int i = 0; i < N_SUITES; i++)
        if (suite_wanted(SUITES[i].name)) { g_ran++; total += run_here(&SUITES[i]); }
    if (g_ran == 0) { printf("\nFAILED: the selection names no suite\n"); return 1; }
    print_times();
    /* A baseline run: the manifest of every screenshot written, then only the
     * new ones and those that differ from what was saved before the run, for a
     * person to look over (TESTING.md §2.2c). */
    if (ui_baseline() == 1) {
        ui_baseline_print_manifest();
        ui_baseline_report();
    }
    if (oc_test_skips) printf("\n%d check(s) could not run: see the SKIP lines above (each is a failure)\n", oc_test_skips);
    if (total == 0) { printf("\nOK: all suites passed\n"); return 0; }
    printf("\nFAILED: %d check(s) across all suites\n", total);
    return 1;
}
