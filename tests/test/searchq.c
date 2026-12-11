/* Search query parsing (REQ-081).
 *
 * This parser decides what a query MEANS in two processes — the client shows the user
 * what it understood and the daemon executes it — so the edge cases are the point of
 * this suite, exactly as with the mention scanner. */

#include "check.h"
#include "oct/searchq.h"

#include <string.h>

static void test_plain(void) {
    oct_searchq q;
    oct_searchq_parse("deploy plan", &q);
    CHECK(strcmp(q.text, "deploy plan") == 0);
    CHECK(q.n_filters == 0 && q.from[0] == '\0' && q.in[0] == '\0' && q.has == 0);

    /* Empty and NULL are both "nothing", not a crash. */
    oct_searchq_parse("", &q);
    CHECK(q.text[0] == '\0' && q.n_filters == 0);
    oct_searchq_parse(NULL, &q);
    CHECK(q.text[0] == '\0');
}

static void test_operators(void) {
    oct_searchq q;
    oct_searchq_parse("from:alice in:design deploy", &q);
    CHECK(strcmp(q.from, "alice") == 0);
    CHECK(strcmp(q.in, "design") == 0);
    CHECK(strcmp(q.text, "deploy") == 0);
    CHECK(q.n_filters == 2);

    /* "#design" and "design" name the same channel: the sigil is stripped so the
     * caller does not have to know which the user typed. */
    oct_searchq_parse("in:#general hello", &q);
    CHECK(strcmp(q.in, "general") == 0 && strcmp(q.text, "hello") == 0);

    /* Case-insensitive operators. */
    oct_searchq_parse("FROM:bob HAS:file", &q);
    CHECK(strcmp(q.from, "bob") == 0 && (q.has & OCT_SQ_HAS_FILE));

    /* Quoted values, so a display name with a space survives. */
    oct_searchq_parse("from:\"ada lovelace\" notes", &q);
    CHECK(strcmp(q.from, "ada lovelace") == 0 && strcmp(q.text, "notes") == 0);

    /* has: accumulates into a mask, and plurals are the same thing. */
    oct_searchq_parse("has:links has:images", &q);
    CHECK((q.has & OCT_SQ_HAS_LINK) && (q.has & OCT_SQ_HAS_IMAGE));
    CHECK(!(q.has & OCT_SQ_HAS_FILE));
    CHECK(q.n_filters == 2);

    /* Dates pass through as typed: only the caller knows the timezone. */
    oct_searchq_parse("after:2026-01-01 before:2026-02-01 x", &q);
    CHECK(strcmp(q.after, "2026-01-01") == 0);
    CHECK(strcmp(q.before, "2026-02-01") == 0);
    CHECK(strcmp(q.text, "x") == 0);

    /* on: is one filter, not two, expressed as the same day in both fields —
     * the caller already turns before:/after: into a range with no third case. */
    oct_searchq_parse("on:2026-03-05 standup", &q);
    CHECK(strcmp(q.after, "2026-03-05") == 0);
    CHECK(strcmp(q.before, "2026-03-05") == 0);
    CHECK(strcmp(q.text, "standup") == 0);
    CHECK(q.n_filters == 1);

    /* A bare on: constrains nothing, same rule as every other operator. */
    oct_searchq_parse("on: standup", &q);
    CHECK(q.after[0] == '\0' && q.before[0] == '\0' && q.n_filters == 0);
    CHECK(strcmp(q.text, "standup") == 0);
}

static void test_not_swallowed(void) {
    oct_searchq q;
    /* An UNKNOWN has: value stays as text rather than vanishing — silently dropping
     * part of a query is how a search lies about what it looked for. */
    oct_searchq_parse("has:banana", &q);
    CHECK(q.has == 0 && q.n_filters == 0);
    CHECK(strcmp(q.text, "has:banana") == 0);

    /* A bare operator constrains nothing and must not be counted as understood. */
    oct_searchq_parse("from: deploy", &q);
    CHECK(q.from[0] == '\0' && q.n_filters == 0 && strcmp(q.text, "deploy") == 0);

    /* A colon inside ordinary text is not an operator. */
    oct_searchq_parse("ratio 3:1 today", &q);
    CHECK(q.n_filters == 0 && strcmp(q.text, "ratio 3:1 today") == 0);

    /* A URL is text, not an in: filter, even though it contains a colon. */
    oct_searchq_parse("https://example.com/x", &q);
    CHECK(q.n_filters == 0 && strcmp(q.text, "https://example.com/x") == 0);
}

static void test_describe(void) {
    oct_searchq q; char out[256];
    oct_searchq_parse("in:#design from:alice has:file after:2026-01-01 rollback", &q);
    oct_searchq_describe(&q, out, sizeof out);
    /* Round-trips into something a user can read AND re-type. */
    CHECK(strstr(out, "from:alice") != NULL);
    CHECK(strstr(out, "in:design") != NULL);
    CHECK(strstr(out, "has:file") != NULL);
    CHECK(strstr(out, "after:2026-01-01") != NULL);
    CHECK(strstr(out, "rollback") != NULL);

    /* Re-parsing the description yields the same filters — the property that makes it
     * safe to show as the query. */
    oct_searchq q2;
    oct_searchq_parse(out, &q2);
    CHECK(strcmp(q2.from, q.from) == 0 && strcmp(q2.in, q.in) == 0);
    CHECK(q2.has == q.has && strcmp(q2.text, q.text) == 0);

    /* A tiny buffer truncates rather than overruns. */
    char tiny[8];
    oct_searchq_describe(&q, tiny, sizeof tiny);
    CHECK(strlen(tiny) < sizeof tiny);

    /* on: describes as itself, not as the after:/before: pair it parsed into —
     * showing the user back what they typed, not an equivalent they didn't. */
    oct_searchq_parse("on:2026-03-05 standup", &q);
    oct_searchq_describe(&q, out, sizeof out);
    CHECK(strstr(out, "on:2026-03-05") != NULL);
    CHECK(strstr(out, "after:") == NULL && strstr(out, "before:") == NULL);
    CHECK(strstr(out, "standup") != NULL);
}

/* The filters panel's writer: one operator set, replaced or removed, the free
 * text and the others kept, and what it writes parses back to exactly that. */
static void test_set(void) {
    char out[256];
    oct_searchq q;
    /* Added to a query without it; the text stays. */
    CHECK(oct_searchq_set("deploy plan", "from", "alice", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(!strcmp(q.from, "alice") && !strcmp(q.text, "deploy plan") && q.n_filters == 1);
    /* Replaced, the others kept. */
    CHECK(oct_searchq_set("from:alice in:design deploy", "from", "bob", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(!strcmp(q.from, "bob") && !strcmp(q.in, "design") && !strcmp(q.text, "deploy"));
    /* Removed by an empty value. */
    CHECK(oct_searchq_set("from:alice in:design deploy", "in", "", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(q.in[0] == '\0' && !strcmp(q.from, "alice") && !strcmp(q.text, "deploy") && q.n_filters == 1);
    /* A channel's sigil is dropped, as the parser drops it. */
    CHECK(oct_searchq_set("deploy", "in", "#general", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(!strcmp(q.in, "general"));
    /* A name with a space is quoted and parses back whole. */
    CHECK(oct_searchq_set("deploy", "from", "Ada Lovelace", out, sizeof out) == 0);
    CHECK(strstr(out, "from:\"Ada Lovelace\"") != NULL);   /* contract: the operator's quoted form, as the parser reads it */
    oct_searchq_parse(out, &q);
    CHECK(!strcmp(q.from, "Ada Lovelace") && !strcmp(q.text, "deploy"));
    /* has: is the whole set: one operator per kind, and clearing one keeps the rest. */
    CHECK(oct_searchq_set("deploy has:link", "has", "file,image", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(q.has == (OCT_SQ_HAS_FILE | OCT_SQ_HAS_IMAGE) && !strcmp(q.text, "deploy"));
    CHECK(oct_searchq_set(out, "has", "file", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(q.has == OCT_SQ_HAS_FILE);
    CHECK(oct_searchq_set(out, "has", "", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(q.has == 0 && q.n_filters == 0);
    CHECK(oct_searchq_set("deploy", "has", "spreadsheet", out, sizeof out) == -1);
    /* on: and before:/after: exclude each other. */
    CHECK(oct_searchq_set("after:2026-01-01 before:2026-02-01 x", "on", "2026-03-04", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(!strcmp(q.after, "2026-03-04") && !strcmp(q.before, "2026-03-04") && q.n_filters == 1);
    CHECK(strstr(out, "on:2026-03-04") != NULL);
    CHECK(oct_searchq_set(out, "after", "2026-03-01", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(!strcmp(q.after, "2026-03-01") && q.before[0] == '\0' && !strcmp(q.text, "x"));
    CHECK(oct_searchq_set(out, "before", "2026-03-31", out, sizeof out) == 0);
    oct_searchq_parse(out, &q);
    CHECK(!strcmp(q.after, "2026-03-01") && !strcmp(q.before, "2026-03-31") && q.n_filters == 2);
    /* Too long for `cap`, or a value that cannot be written: refused, `out`
     * untouched; and an op that does not exist. */
    char small[12] = "untouched";
    CHECK(oct_searchq_set("a long enough query", "from", "alice", small, sizeof small) == -1);
    CHECK(!strcmp(small, "untouched"));
    CHECK(oct_searchq_set("deploy", "from", "say \"hi\"", out, sizeof out) == -1);
    CHECK(oct_searchq_set("deploy", "sort", "x", out, sizeof out) == -1);
}

/* has:reaction, has:pin, is:thread, is:saved and during: (REQ-081): read,
 * said back, and kept when the panel changes another filter. */
static void test_searchq_more(void) {
    oct_searchq q;
    oct_searchq_parse("has:reactions is:thread plan", &q);
    CHECK(q.has == (OCT_SQ_HAS_REACTION | OCT_SQ_IS_THREAD) && !strcmp(q.text, "plan") && q.n_filters == 2);
    oct_searchq_parse("has:pinned is:saved", &q);
    CHECK(q.has == (OCT_SQ_HAS_PIN | OCT_SQ_IS_SAVED));
    oct_searchq_parse("is:nonsense", &q);
    CHECK(q.has == 0 && !strcmp(q.text, "is:nonsense"));
    oct_searchq_parse("during:2024-02", &q);
    CHECK(!strcmp(q.after, "2024-02-01") && !strcmp(q.before, "2024-02-29") && !strcmp(q.during, "2024-02"));
    oct_searchq_parse("during:2026", &q);
    CHECK(!strcmp(q.after, "2026-01-01") && !strcmp(q.before, "2026-12-31"));
    oct_searchq_parse("during:2026-03-04", &q);
    CHECK(!strcmp(q.after, "2026-03-04") && !strcmp(q.before, "2026-03-04"));
    oct_searchq_parse("during:2026-13", &q);
    CHECK(!q.after[0] && !strcmp(q.text, "during:2026-13"));
    char d[200];
    oct_searchq_parse("has:pin from:alice during:2026-05", &q);
    oct_searchq_describe(&q, d, sizeof d);
    CHECK(!strcmp(d, "from:alice has:pin during:2026-05"));
    char out[256];
    CHECK(oct_searchq_set("is:saved during:2026 plan", "has", "file", out, sizeof out) == 0);
    CHECK(!strcmp(out, "has:file is:saved during:2026 plan"));
    CHECK(oct_searchq_set("during:2026 plan", "after", "2026-02-01", out, sizeof out) == 0 && !strcmp(out, "after:2026-02-01 plan"));
}

int run_searchq_tests(void) {
    failures = 0;
    test_plain();
    test_operators();
    test_not_swallowed();
    test_describe();
    test_set();
    test_searchq_more();
    printf("test_searchq: plain text, operators, quoting, unknown values kept, describe round-trip, the panel's writer\n");
    return failures;
}
