/* Tests for pykit (libs/pykit/src/pyk/, docs/details/APPS.md §10): sources
 * compiled, loaded and run under their limits, each app's names and memory its
 * own, an app stopped in a built-in operation made again, and nothing of the
 * machine in an app's reach, alone, with no daemon. */
#include "check.h"
#include "pyk/pykit.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_method[64], g_args[200];
static atomic_size_t g_total;

/* CPU a run may use: more than any here is said to, and what one past it is said
 * to (pyk_cpu_harness). */
enum { PLENTY_MS = 60000, SHORT_MS = 30 };

static char *host(void *ctx, uint64_t install, const char *method, const char *args, char *err, size_t cap) {
    (void)ctx; (void)install;
    snprintf(g_method, sizeof g_method, "%s", method);
    snprintf(g_args, sizeof g_args, "%s", args);
    if (!strcmp(method, "no")) { snprintf(err, cap, "refused"); return NULL; }
    char *a = malloc(64);
    if (a) snprintf(a, 64, "yes:%s", method);
    return a;
}

static pyk_cfg cfg(void) {
    pyk_cfg c = { .heap_max = 16u << 20, .stack_max = 256u << 10, .total_heap = 64u << 20, .total = &g_total,
                  .cpu_ms = PLENTY_MS, .install = 1, .call = host };
    return c;
}

static pyk_app *load(const char *src) {
    char err[300];
    int rc;
    pyk_cfg c = cfg();
    pyk_app *w = pyk_new("main.py", src, strlen(src), &c, &rc, err, sizeof err);
    if (!w) printf("    load: rc %d: %s\n", rc, err);
    return w;
}

/* How loading `src` ends when it must not load. */
static int refused(const char *src, const pyk_cfg *with, char *err, size_t cap) {
    int rc;
    pyk_cfg c = with ? *with : cfg();
    pyk_cpu_harness(c.cpu_ms == SHORT_MS ? SHORT_MS : 0, 0);
    pyk_app *w = pyk_new("main.py", src, strlen(src), &c, &rc, err, cap);
    pyk_cpu_harness(0, 0);
    if (w) { pyk_free(w); return PYK_OK; }
    return rc;
}

/* Run `in`: its end, and the answer when `want` is given. */
static int g_stuck;      /* a run past its deadline is inside an operation that does not end */
static int ran_in(pyk_app *w, const char *in, uint32_t ms, int want_rc, const char *want) {
    char *a = NULL;
    uint64_t used = 0;
    pyk_cpu_harness(ms == SHORT_MS ? SHORT_MS : 0, g_stuck);
    int rc = pyk_run(w, in, ms, &a, &used);
    int ok = rc == want_rc && (!want || (a && !strcmp(a, want)));
    if (!ok) printf("    run %.60s: rc %d answer %s\n", in, rc, a ? a : "(none)");
    free(a);
    pyk_cpu_harness(0, 0);
    return ok;
}
static int ran(pyk_app *w, const char *in, int want_rc, const char *want) { return ran_in(w, in, PLENTY_MS, want_rc, want); }

/* What `body`, a dispatch's, answers for "". */
static int says(const char *body, const char *want) {
    char src[2000];
    snprintf(src, sizeof src, "def dispatch(s):\n%s\n", body);
    pyk_app *w = load(src);
    int ok = w && ran(w, "", PYK_OK, want);
    pyk_free(w);
    return ok;
}

/* An app answers, keeps its names between runs, reaches its host and hears a refusal. */
static void test_runs_and_calls(void) {
    pyk_app *w = load("n = 0\n"
                      "def dispatch(s):\n"
                      "    global n\n"
                      "    n += 1\n"
                      "    return s + str(n)\n");
    CHECK(w && ran(w, "a", PYK_OK, "a1") && ran(w, "caf\xc3\xa9 ", PYK_OK, "caf\xc3\xa9 2") && pyk_remade(w) == 0);
    pyk_free(w);
    w = load("def dispatch(s):\n"
             "    try:\n"
             "        return __host(s, '{\"a\":1}')\n"
             "    except TypeError as e:\n"
             "        return 'no: ' + str(e)\n");
    CHECK(w && ran(w, "kv.get", PYK_OK, "yes:kv.get") && !strcmp(g_method, "kv.get") && !strcmp(g_args, "{\"a\":1}"));
    CHECK(w && ran(w, "no", PYK_OK, "no: refused"));
    pyk_free(w);
    /* An app that raises has only that run fail; one that answers no string, too. */
    w = load("def dispatch(s):\n    return s if s else 1 // 0\n");
    CHECK(w && ran(w, "", PYK_ERROR, NULL) && ran(w, "on", PYK_OK, "on"));
    pyk_free(w);
    w = load("def dispatch(s):\n    return 7\n");
    CHECK(w && ran(w, "", PYK_ERROR, NULL));
    pyk_free(w);
    CHECK(atomic_load(&g_total) == 0);
}

/* A prelude's names stay out of the app's but for those it gives, and what it
 * reads of a handler's arguments is what the handler declares. */
static void test_prelude(void) {
    static const char pre[] =
        "__all__ = ['tell']\n"
        "secret = 'p'\n"
        "def show(f):\n"
        "    a = __args(f)\n"
        "    return 'none' if a is None else '%s/%d/%s' % (','.join(a[0]), a[1], a[2])\n"
        "tell = [show]\n"
        "def dispatch(s):\n"
        "    return ' '.join(tell[1:])\n";
    static const char app[] =
        "secret = 'mine'\n"
        "def outer():\n"
        "    kept = 1\n"
        "    def inner(ack, say=None):\n"
        "        return kept\n"
        "    return inner\n"
        "class C:\n"
        "    def m(self, body, *, context):\n"
        "        pass\n"
        "async def co(ack, **rest):\n"
        "    pass\n"
        "for f in (outer(), C().m, co, lambda: 0, len):\n"
        "    tell.append(tell[0](f))\n"
        "for name in ('show', '__host', '__args'):\n"
        "    if name in globals():\n"
        "        tell.append(name)\n"
        "import __main__\n"
        "tell.append(__main__.secret)\n";
    char err[300];
    int rc;
    pyk_cfg c = cfg();
    c.prelude = pre;
    pyk_app *w = pyk_new("main.py", app, strlen(app), &c, &rc, err, sizeof err);
    if (!w) printf("    load: %s\n", err);
    CHECK(w && ran(w, "", PYK_OK, "ack,say/1/False body,context/1/False ack/1/True /0/False none mine"));
    pyk_free(w);
}

/* Two apps share no name, no module and no memory, run turn about on one
 * thread (on two at once: the apprt suite). */
static void test_apart(void) {
    static const char fmt[] =
        "import json, collections, __main__\n"
        "who = '%s'\n"
        "try:\n"
        "    json.mark\n"
        "    who = 'shared'\n"
        "except AttributeError:\n"
        "    json.mark = who\n"
        "kept = {}\n"
        "def dispatch(s):\n"
        "    kept[len(kept) %% 50] = [who * 20 for i in range(20)]\n"
        "    ok = all(v == [who * 20] * 20 for v in kept.values()) and __main__.who == who and json.mark == who\n"
        "    return who if ok else 'mixed'\n";
    char a[1000], b[1000];
    snprintf(a, sizeof a, fmt, "one");
    snprintf(b, sizeof b, fmt, "two");
    pyk_app *x = load(a), *y = load(b);
    CHECK(x && y);
    for (int i = 0; x && y && i < 100; i++) CHECK(ran(x, "", PYK_OK, "one") && ran(y, "", PYK_OK, "two"));
    CHECK(atomic_load(&g_total) == pyk_heap(x) + pyk_heap(y));
    pyk_free(y);
    CHECK(x && atomic_load(&g_total) == pyk_heap(x));
    pyk_free(x);
    CHECK(atomic_load(&g_total) == 0);
}

/* A loop that calls nothing is stopped at its deadline, and no `except` or
 * `finally` holds it off; the app keeps its names and runs again. */
static void test_deadline(void) {
    pyk_app *w = load("n = 0\n"
                      "def dispatch(s):\n"
                      "    global n\n"
                      "    n += 1\n"
                      "    if s == 'spin':\n"
                      "        while True:\n"
                      "            pass\n"
                      "    if s == 'hold':\n"
                      "        while True:\n"
                      "            try:\n"
                      "                while True:\n"
                      "                    pass\n"
                      "            except:\n"
                      "                pass\n"
                      "            finally:\n"
                      "                continue\n"
                      "    return str(n)\n");
    CHECK(w && ran_in(w, "spin", SHORT_MS, PYK_DEADLINE, NULL) && ran(w, "", PYK_OK, "2"));
    CHECK(w && ran_in(w, "hold", SHORT_MS, PYK_DEADLINE, NULL) && ran(w, "", PYK_OK, "4") && pyk_remade(w) == 0);
    pyk_free(w);
    /* As it loads, too. */
    char err[300];
    pyk_cfg c = cfg();
    c.cpu_ms = SHORT_MS;
    CHECK(refused("while True:\n    pass\n", &c, err, sizeof err) == PYK_DEADLINE && !strcmp(err, "it ran past its CPU time"));
    CHECK(atomic_load(&g_total) == 0);
}

static int stuck_in(pyk_app *w, const char *in) {
    g_stuck = 1;
    int ok = ran_in(w, in, SHORT_MS, PYK_DEADLINE, NULL);
    g_stuck = 0;
    return ok;
}

/* A built-in operation that would not end is stopped where it stands, and the
 * app is made again by its next run, with nothing of the first still held.
 * ThreadSanitizer keeps the signal from a thread inside one, so not there. */
static void test_stopped_in_a_builtin(void) {
    if (OC_UNDER_TSAN) return;
    static const char *const ops[] = {
        "('a' * 400000).find('a' * 200000 + 'b')",
        "sorted(range(60000), key=lambda i: 1)",
        "re.match('(a*)*(a*)*(a*)*b', 'a' * 60)",
        "(7 ** 60000) * (7 ** 60000) % (3 ** 60000)",
    };
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++) {
        char src[600];
        snprintf(src, sizeof src,
                 "import re\n"
                 "n = 0\n"
                 "def dispatch(s):\n"
                 "    global n\n"
                 "    n += 1\n"
                 "    if s:\n"
                 "        while True:\n"
                 "            try:\n"
                 "                %s\n"
                 "            except Exception:\n"
                 "                pass\n"
                 "    return str(n)\n", ops[i]);
        pyk_app *w = load(src);
        CHECK(w != NULL);
        if (!w) continue;
        CHECK(ran(w, "", PYK_OK, "1"));
        CHECK(stuck_in(w, "go"));
        CHECK(pyk_heap(w) <= 16u << 20 && atomic_load(&g_total) == pyk_heap(w));
        CHECK(ran(w, "", PYK_OK, NULL));
        pyk_free(w);
        CHECK(atomic_load(&g_total) == 0);
    }
    /* One search alone: the app is remade, and its names begin again. */
    pyk_app *w = load("n = 0\n"
                      "def dispatch(s):\n"
                      "    global n\n"
                      "    n += 1\n"
                      "    if s:\n"
                      "        ('a' * 6000000).find('a' * 3000000 + 'b')\n"
                      "    return str(n)\n");
    CHECK(w && ran(w, "", PYK_OK, "1") && stuck_in(w, "go"));
    CHECK(w && pyk_remade(w) == 0 && pyk_heap(w) < 1000);
    CHECK(w && ran(w, "", PYK_OK, "1") && pyk_remade(w) == 1);
    pyk_free(w);
    CHECK(atomic_load(&g_total) == 0);
}

/* The heap and the stack: each run past its own ends so, and the app runs again. */
static void test_heap_and_stack(void) {
    pyk_app *w = load("def down(n):\n"
                      "    return down(n + 1) + 1\n"
                      "def dispatch(s):\n"
                      "    if s == 'grow':\n"
                      "        a = []\n"
                      "        while True:\n"
                      "            a.append('x' * 5000 + str(len(a)))\n"
                      "    if s == 'big':\n"
                      "        bytearray(1 << 40)\n"
                      "    if s == 'deep':\n"
                      "        down(0)\n"
                      "    if s == 'nest':\n"
                      "        a = []\n"
                      "        for i in range(100000):\n"
                      "            a = [a]\n"
                      "        return repr(a)\n"
                      "    return 'on'\n");
    CHECK(w && ran(w, "grow", PYK_HEAP, NULL) && pyk_heap(w) <= 16u << 20 && ran(w, "", PYK_OK, "on"));
    CHECK(w && ran(w, "big", PYK_HEAP, NULL) && ran(w, "", PYK_OK, "on"));
    CHECK(w && ran(w, "deep", PYK_STACK, NULL) && ran(w, "", PYK_OK, "on"));
    CHECK(w && ran(w, "nest", PYK_STACK, NULL) && ran(w, "", PYK_OK, "on"));
    pyk_free(w);
    CHECK(atomic_load(&g_total) == 0);
    /* Every app's memory together has its own limit. */
    pyk_cfg c = cfg();
    c.total_heap = 1u << 20;
    char err[300];
    CHECK(refused("a = [i for i in range(1000000)]\ndef dispatch(s):\n    return s\n", &c, err, sizeof err) == PYK_HEAP);
    CHECK(strstr(err, "MemoryError") && atomic_load(&g_total) == 0);
    c.total_heap = 1000;
    CHECK(refused("def dispatch(s):\n    return s\n", &c, err, sizeof err) == PYK_HEAP && atomic_load(&g_total) == 0);
}

/* What an install checks a source by: that it compiles, without running it. */
static void test_check(void) {
    static const char good[] = "while True:\n    pass\n";      /* would never end: it is not run */
    char err[300];
    CHECK(pyk_check("main.py", good, strlen(good), err, sizeof err) == 0);
    static const char bad[] = "x = 1\ndef f(:\n    pass\n";
    CHECK(pyk_check("main.py", bad, strlen(bad), err, sizeof err) == -1);
    CHECK(!strcmp(err, "SyntaxError: invalid syntax (main.py, line 2)"));
    static const char out[] = "x = 1\nreturn x\n";
    CHECK(pyk_check("main.py", out, strlen(out), err, sizeof err) == -1 && strstr(err, "'return' outside function"));
    /* MicroPython's compiled form is not a source. */
    CHECK(pyk_check("main.py", "M\x06\x00\x1f\x01\x00", 6, err, sizeof err) == -1 && strstr(err, "SyntaxError"));
    /* Nested past what the stack holds: refused, whichever way it is nested. */
    static const struct { char c; const char *rest; } deep[] = { { '(', "" }, { '[', "" }, { '-', "x" }, { '~', "x" } };
    enum { MANY = 200000 };
    char *src = malloc(MANY + 10);
    CHECK(src != NULL);
    for (size_t i = 0; src && i < sizeof deep / sizeof *deep; i++) {
        memset(src, deep[i].c, MANY);
        strcpy(src + MANY, deep[i].rest);
        err[0] = '\0';
        int rc = pyk_check("main.py", src, strlen(src), err, sizeof err);
        if (rc != -1) printf("    nested with '%c': %d %s\n", deep[i].c, rc, err);
        CHECK(rc == -1 && err[0]);
    }
    /* A constant is worked out as it is read, so it nests in nothing; one that takes longer than a check may is refused. */
    if (src) {
        memset(src, '-', MANY);
        strcpy(src + MANY, "1");
        pyk_cpu_harness(SHORT_MS > 100 ? SHORT_MS : 100, 0);        /* all that a check is allowed (CHECK_CPU_MS) */
        CHECK(pyk_check("main.py", src, strlen(src), err, sizeof err) == -1 && err[0]);
        pyk_cpu_harness(0, 0);
    }
    free(src);
    CHECK(refused("x = 1\n", NULL, err, sizeof err) == PYK_ERROR && !strcmp(err, "NameError: the app defines no dispatch()"));
    CHECK(refused("x = 1\n\nraise ValueError('no')\n", NULL, err, sizeof err) == PYK_ERROR && !strcmp(err, "ValueError: no (main.py, line 3)"));
    CHECK(pyk_is("main.py") && pyk_is("lib/main.py") && !pyk_is("main.js") && !pyk_is(".py") && !pyk_is(NULL) && !pyk_is("main.pyc"));
    CHECK(atomic_load(&g_total) == 0);
}

/* An app has the language and a few modules: no file, no wait, nothing of the machine. */
static void test_nothing_ambient(void) {
    static const char *const gone[] = { "os", "sys", "socket", "_thread", "machine", "io", "select", "asyncio", "gc", "micropython",
                                        "subprocess", "uctypes", "vfs", "platform" };
    for (size_t i = 0; i < sizeof gone / sizeof *gone; i++) {
        char body[200];
        snprintf(body, sizeof body, "    try:\n        import %s\n    except ImportError:\n        return 'no'\n    return 'yes'", gone[i]);
        CHECK(says(body, "no"));
    }
    static const char *const names[] = { "open", "input", "exec", "eval", "compile", "help" };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        char body[200];
        snprintf(body, sizeof body, "    try:\n        %s\n    except NameError:\n        return 'no'\n    return 'yes'", names[i]);
        CHECK(says(body, "no"));
    }
    CHECK(says("    import time\n    return str(hasattr(time, 'sleep')) + str(time.time() > 1.7e9)", "FalseTrue"));
    CHECK(says("    import random\n    n = [random.randint(3, 5) for i in range(300)]\n"
               "    return str(sorted(set(n))) + random.choice('x') + str(0 <= random.random() < 1)", "[3, 4, 5]xTrue"));
    CHECK(says("    import time\n    return str(time.gmtime(86400 * 365.25 * 30 + 3661))", "(2000, 1, 1, 13, 1, 1, 5, 1, 0)"));
    CHECK(says("    print('nowhere')\n    return 'ok'", "ok"));
}

/* The language as an app's author expects it, and the modules it may import. */
static void test_language(void) {
    CHECK(says("    return str(2 ** 100 + 1) + ' ' + str(0.5 / 4)", "1267650600228229401496703205377 0.125"));
    CHECK(says("    import json\n    return json.dumps(json.loads('{\"a\": [1, 2.5, null, true, \"\\\\u00e9\"]}'))",
               "{\"a\": [1, 2.5, null, true, \"\xc3\xa9\"]}"));
    /* An emoji as JSON may write it, and half of one. */
    CHECK(says("    import json\n    return json.loads('\"\\\\ud83d\\\\ude00 \\\\\\\\ud83d \\\\ud83d\"')", "\xf0\x9f\x98\x80 \\ud83d \xef\xbf\xbd"));
    CHECK(says("    import re\n    m = re.search('(\\\\w+)-(\\\\d+)', 'see no-42 now')\n    return m.group(0) + str(m.groups())", "no-42('no', '42')"));
    CHECK(says("    import hashlib, binascii\n    return binascii.hexlify(hashlib.sha256(b'abc').digest()).decode()",
               "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(says("    import struct, math, collections\n    d = collections.OrderedDict(b=1, a=2)\n"
               "    return str(struct.unpack('<H', b'\\x01\\x02')[0]) + f'{math.pi:.2f}' + str(list(d))", "5133.14['b', 'a']"));
}

int run_pykit_tests(void) {
    atomic_init(&g_total, 0);
    pyk_cpu_harness(0, 0);
    test_runs_and_calls();
    test_prelude();
    test_apart();
    test_deadline();
    test_stopped_in_a_builtin();
    test_heap_and_stack();
    test_check();
    test_nothing_ambient();
    test_language();
    return failures;
}
