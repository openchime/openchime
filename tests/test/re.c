/* The linkifier engine (oct/re.h): its subset, its refusals, its captures,
 * and its time, linear in the text even for patterns that make a
 * backtracking engine take exponential time. */
#include "check.h"
#include "oct/re.h"
#include "ocs/clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/* `pat` against `s`: the whole match as text into `out` ("" none), 1 if one. */
static int m(const char *pat, const char *s, char *out, size_t cap) {
    char why[128];
    oct_re *re = oct_re_compile(pat, why, sizeof why);
    if (!re) { snprintf(out, cap, "!%s", why); return 0; }
    size_t c[2 * (OCT_RE_GROUPS_MAX + 1)];
    int got = oct_re_search(re, s, strlen(s), 0, c);
    if (got) snprintf(out, cap, "%.*s", (int)(c[1] - c[0]), s + c[0]);
    else snprintf(out, cap, "%s", "");
    oct_re_free(re);
    return got;
}
static int is(const char *pat, const char *s, const char *want) {
    char got[256];
    m(pat, s, got, sizeof got);
    if (strcmp(got, want)) printf("  re %s on \"%s\": \"%s\", wanted \"%s\"\n", pat, s, got, want);
    return !strcmp(got, want);
}
static int refused(const char *pat) {
    char why[128] = "";
    oct_re *re = oct_re_compile(pat, why, sizeof why);
    oct_re_free(re);
    return !re && why[0];
}

static void test_subset(void) {
    CHECK(is("ENG-\\d+", "see ENG-123 now", "ENG-123"));
    CHECK(is("a.c", "xabcx", "abc") && is("a.c", "a\nc", ""));
    CHECK(is("\\w+", "  hello_9 ", "hello_9") && is("\\s+", "a \t b", " \t "));
    CHECK(is("\\D+", "12ab34", "ab") && is("\\W", "ab-c", "-") && is("\\S+", "  xy ", "xy"));
    CHECK(is("[a-c]+", "zzabcabd", "abcab") && is("[^0-9]+", "12ab3", "ab") && is("[\\d.]+", "v1.2.3!", "1.2.3"));
    CHECK(is("colou?r", "the color", "color") && is("ab*c", "ac", "ac") && is("ab+c", "ac abbc", "abbc"));
    CHECK(is("x{3}", "xxxx", "xxx") && is("x{2,4}", "xxxxxx", "xxxx") && is("a{0,1}b", "b", "b"));
    CHECK(is("cat|dog", "hotdog", "dog") && is("(ab|a)c", "ac", "ac"));
    CHECK(is("\\.\\(\\)", "a.()b", ".()"));
    /* Leftmost, then greedy. */
    CHECK(is("a+", "baaab aaaa", "aaa"));
}

static void test_captures(void) {
    oct_re *re = oct_re_compile("([A-Z]+)-(\\d+)(x)?", NULL, 0);
    CHECK(re != NULL && oct_re_groups(re) == 3);
    size_t c[2 * (OCT_RE_GROUPS_MAX + 1)];
    const char *s = "fix ENG-42 and OPS-7";
    CHECK(oct_re_search(re, s, strlen(s), 0, c) == 1);
    CHECK(c[2] == 4 && c[3] == 7 && c[4] == 8 && c[5] == 10 && c[6] == (size_t)-1);
    CHECK(oct_re_search(re, s, strlen(s), c[1], c) == 1 && c[2] == 15);   /* the next, from the end of the first */
    CHECK(oct_re_search(re, s, strlen(s), strlen(s), c) == 0);
    oct_re_free(re);
}

static void test_refusals(void) {
    CHECK(refused("") && refused("(ab") && refused("ab)") && refused("[ab") && refused("*a"));
    CHECK(refused("a{51}") && refused("a{3,2}") && refused("a{,3}") && refused("^a") && refused("a$"));
    CHECK(refused("(?:a)") && refused("\\q") && refused("[z-a]"));
    CHECK(refused("(a)(b)(c)(d)(e)(f)(g)(h)(i)(j)"));
    char big[OCT_RE_PATTERN_MAX + 2];
    memset(big, 'a', sizeof big - 1); big[sizeof big - 1] = '\0';
    CHECK(refused(big));
    CHECK(refused("(a{50}){50}"));   /* too large once spelled out */
    /* An empty match is no match. */
    CHECK(is("a*", "bbb", ""));
}

static void test_linear(void) {
    /* (a*)*b over ten thousand a's: exponential for a backtracking engine,
     * a few milliseconds here. */
    static char s[10001];
    memset(s, 'a', 10000); s[10000] = '\0';
    uint64_t t0 = ocs_clock_mono_ms();
    oct_re *re = oct_re_compile("(a*)*b", NULL, 0);
    CHECK(re != NULL);
    size_t c[2 * (OCT_RE_GROUPS_MAX + 1)];
    CHECK(oct_re_search(re, s, 10000, 0, c) == 0);
    oct_re *re2 = oct_re_compile("(a|aa)+$x|(a|a?)+b", NULL, 0);
    CHECK(re2 == NULL);   /* $ is refused */
    oct_re *re3 = oct_re_compile("(a|a?)+b", NULL, 0);
    CHECK(re3 && oct_re_search(re3, s, 10000, 0, c) == 0);
    oct_re_free(re); oct_re_free(re3);
    CHECK(ocs_clock_mono_ms() - t0 < 2000);
}

int run_re_tests(void) {
    failures = 0;
    test_subset();
    test_captures();
    test_refusals();
    test_linear();
    printf("test_re: subset, captures, refusals, linear time\n");
    return failures;
}
