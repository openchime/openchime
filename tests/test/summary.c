/* Channel and DM summaries (REQ-310, ARCH-116): the pieces, the checks, the
 * store and its purge, the load gate, and the worker's whole build over a stub
 * model -- everything but a real model, which make test never loads. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "check.h"
#include "testenv.h"
#include "oct/json.h"
#include "ocd/dbwriter.h"
#include "ocd/migrate.h"
#include "ocd/sum_core.h"
#include "ocd/sum_engine.h"
#include "ocd/sum_fetch.h"
#include "ocd/https_client.h"
#include "sk/summary_pack.h"
#include "sumkit_fixture.h"
#include "testenv.h"
#include <mbedtls/sha256.h>
#include <sys/stat.h>
#include "ocd/sum_load.h"
#include "ocd/sum_store.h"
#include "ocd/sum_worker.h"
#include "ocs/clock.h"

#define MIN 60000ll

/* The suite's own directory (tests/test/testenv.h): every database is made there. */
static char g_dir[256];
static const char *db_at(const char *name, char *out, size_t cap) { return oc_test_path(out, cap, g_dir, name); }

/* --- reading what is built: its structure and fields, not its words ---------- */

static int starts_with(const char *s, const char *pre) { return s && !strncmp(s, pre, strlen(pre)); }
static int ends_with(const char *s, const char *suf) {
    size_t n = s ? strlen(s) : 0, m = strlen(suf);
    return n >= m && !strcmp(s + n - m, suf);
}
/* `user` opens with the stage's intro: the format's words before its first
 * conversion. */
static int opens_with_fmt(const char *user, const char *fmt) {
    return user && !strncmp(user, fmt, strcspn(fmt, "%"));
}
/* Every line of `l` is in the prompt as the model reads it: numbered, a reply
 * indented. */
static int shows_lines(const char *prompt, const ocd_sum_lines *l) {
    for (int i = 0; i < l->n; i++) {
        char want[2048];
        snprintf(want, sizeof want, "%s[%d] %s\n", l->v[i].indent ? "  " : "", i + 1, l->v[i].text);
        if (!strstr(prompt, want)) return 0;
    }
    return 1;
}

/* JSON by path ("a.b[2].c") over the daemon's reader (libs/octext/src/oct/json.h). */
static int jparse(oct_json *d, const char *js) {
    memset(d, 0, sizeof *d);
    return js ? oct_json_parse(d, js, strlen(js)) : -1;
}
static int jtok(const oct_json *d, const char *path) {
    int i = 0;
    const char *p = path;
    while (*p && i >= 0) {
        if (*p == '.') p++;
        if (*p == '[') {
            char *end = NULL;
            long k = strtol(p + 1, &end, 10);
            if (!end || *end != ']' || d->t[i].type != JSMN_ARRAY || k < 0 || k >= d->t[i].size) return -1;
            p = end + 1;
            int c = i + 1;
            for (long j = 0; j < k; j++) c = oct_json_skip(d, c);
            i = c;
        } else {
            char key[64];
            size_t n = strcspn(p, ".[");
            if (!n || n >= sizeof key || d->t[i].type != JSMN_OBJECT) return -1;
            memcpy(key, p, n);
            key[n] = '\0';
            p += n;
            i = oct_json_get(d, i, key);
        }
    }
    return i;
}
/* The string at `path` is `want`. */
static int jis(const oct_json *d, const char *path, const char *want) {
    char got[1024];
    int i = jtok(d, path);
    return i >= 0 && oct_json_str(d, i, got, sizeof got) == 0 && !strcmp(got, want);
}
/* The primitive (number, true, false, null) at `path`, as written, is `want`. */
static int jprim(const oct_json *d, const char *path, const char *want) {
    int i = jtok(d, path);
    if (i < 0 || d->t[i].type != JSMN_PRIMITIVE) return 0;
    size_t n = (size_t)(d->t[i].end - d->t[i].start);
    return n == strlen(want) && !memcmp(d->js + d->t[i].start, want, n);
}
/* How many members the array or object at `path` has, or -1. */
static int jlen(const oct_json *d, const char *path) {
    int i = jtok(d, path);
    return i < 0 || (d->t[i].type != JSMN_ARRAY && d->t[i].type != JSMN_OBJECT) ? -1 : d->t[i].size;
}
/* The array at `path` holds exactly the integers `want`. */
static int jints(const oct_json *d, const char *path, const long long *want, int n) {
    if (jlen(d, path) != n) return 0;
    for (int k = 0; k < n; k++) {
        char sub[160], v[32];
        snprintf(sub, sizeof sub, "%s[%d]", path, k);
        snprintf(v, sizeof v, "%lld", want[k]);
        if (!jprim(d, sub, v)) return 0;
    }
    return 1;
}
/* A stored body read back: its summary, wrapped for a client or not. */
static const char *spath(const oct_json *d, const char *path, char *out, size_t cap) {
    snprintf(out, cap, "summary.%s", path);
    if (jtok(d, out) < 0) snprintf(out, cap, "%s", path);
    return out;
}

/* --- cutting ------------------------------------------------------------------ */

static void test_cut(void) {
    ocd_sum_msg m[] = {
        { 1, 0, 10, 0 * MIN, 0, "Ann", "first", },
        { 2, 0, 11, 5 * MIN, 0, "Bob", "second", },
        { 3, 1, 11, 6 * MIN, 0, "Bob", "a reply to the first", },
        { 4, 0, 10, 300 * MIN, 0, "Ann", "much later", },
    };
    ocd_sum_cut c;
    CHECK(ocd_sum_cut_build(m, 4, 1000, 45 * MIN, &c) == 0);
    /* The quiet gap starts a new chunk; the thread sits at its last reply. */
    CHECK(c.n == 2);
    if (c.n == 2) {
        CHECK(c.pieces[0].n_chunks == 1 && c.pieces[0].chunks[0].n == 3);
        CHECK(c.pieces[0].end_ms == 6 * MIN);
        CHECK(c.pieces[1].chunks[0].n == 1 && m[c.pieces[1].chunks[0].idx[0]].id == 4);
    }
    ocd_sum_cut_free(&c);

    /* Deterministic, and appending leaves the earlier pieces as they were. */
    ocd_sum_cut a, b;
    CHECK(ocd_sum_cut_build(m, 3, 1000, 45 * MIN, &a) == 0);
    CHECK(ocd_sum_cut_build(m, 4, 1000, 45 * MIN, &b) == 0);
    CHECK(a.n >= 1 && b.n >= 1 && a.pieces[0].chunks[0].n == b.pieces[0].chunks[0].n);
    ocd_sum_cut_free(&a);
    ocd_sum_cut_free(&b);

    /* A size limit cuts too; and a thread bigger than it is its own chunks. */
    static char big[2400];
    memset(big, 'x', sizeof big - 1);
    ocd_sum_msg t[] = {
        { 1, 0, 10, 0, 0, "Ann", big, },
        { 2, 1, 11, MIN, 0, "Bob", big, },
        { 3, 1, 10, 2 * MIN, 0, "Ann", big, },
        { 4, 0, 11, 3 * MIN, 0, "Bob", "after", },
    };
    CHECK(ocd_sum_cut_build(t, 4, 1000, 45 * MIN, &c) == 0);
    CHECK(c.n == 2);
    if (c.n == 2) {
        CHECK(c.pieces[0].is_big_thread && c.pieces[0].n_chunks == 3 && c.pieces[0].root_id == 1);
        CHECK(!c.pieces[1].is_big_thread);
    }
    ocd_sum_cut_free(&c);
}

/* --- lines, the prompt and reading an answer ----------------------------------- */

static void test_parse(void) {
    /* A run of messages saying the same but for their numbers is one line,
     * whoever wrote them; the line stands for all of them and shows three. */
    ocd_sum_msg m[] = {
        { 100, 0, 10, 0, 0, "Ann", "Ticket 6701 is open; Bob please look.", },
        { 101, 100, 11, MIN, 0, "Bob", "On it.", },
        { 102, 0, 12, 2 * MIN, 0, "Bot", "Order 55 cancelled.", },
        { 103, 0, 12, 3 * MIN, 0, "Bot", "Order 56 cancelled.", },
        { 104, 0, 13, 4 * MIN, 0, "Cara", "Order 57 cancelled.", },
        { 105, 0, 12, 5 * MIN, 0, "Bot", "Order 58 cancelled.", },
    };
    ocd_sum_cut c;
    CHECK(ocd_sum_cut_build(m, 6, 1000, 45 * MIN, &c) == 0);
    ocd_sum_lines l = {0};
    CHECK(c.n == 1 && ocd_sum_chunk_lines(m, &c.pieces[0].chunks[0], &l) == 0);
    CHECK(l.n == 3);
    if (l.n == 3) {
        /* contract: the line as the model reads it -- its author, then the message as written */
        CHECK(!strcmp(l.v[0].text, "Ann: Ticket 6701 is open; Bob please look.") && !strcmp(l.v[0].by, "Ann"));
        CHECK(l.v[1].indent == 1 && l.v[1].n_all == 1 && l.v[1].all[0] == 101);
        /* contract: a run of four, as the model reads it */
        CHECK(!strcmp(l.v[2].text, "Bot: Order 55 cancelled. (x4)") && l.v[2].n_all == 4 && l.v[2].n_refs == 3 &&
              l.v[2].refs[2] == 104 && !strcmp(l.v[2].by, "Bot\nCara"));
    }
    CHECK(ocd_sum_lines_words(&l) == 16);

    /* How many notes a call may write: one to every OCD_SUM_TOKENS_PER_NOTE tokens
     * read, at least OCD_SUM_NOTES_MIN, at most the answer room -- and never more
     * than half the lines, which is what makes every merge smaller. */
    CHECK(ocd_sum_notes_for(100, 40) == OCD_SUM_NOTES_MIN);
    CHECK(ocd_sum_notes_for(2500, 40) == 10);
    CHECK(ocd_sum_notes_for(100000, 1000) == OCD_SUM_NOTES_ROOM);
    CHECK(ocd_sum_notes_for(2500, 6) == 3 && ocd_sum_notes_for(2500, 1) == 1);
    /* Never fewer than OCD_SUM_NOTES_FLOOR when there are that many lines: a few
     * unrelated lines are not forced into one note. */
    CHECK(ocd_sum_notes_for(2500, 3) == 3 && ocd_sum_notes_for(2500, 2) == 2 && ocd_sum_notes_for(2500, 4) == 3);
    /* Notes: the lines numbered, at most as many as asked, held to a grammar
     * of notes citing lines that exist. */
    ocd_sum_buf prompt = {0}, g = {0}, out = {0};
    const char *intro = "Messages from #support.";
    CHECK(ocd_sum_notes_prompt(intro, &l, 8, &prompt, &g) == 0);
    {
        /* The intro, every line numbered, and the ask for at most 8 -- built
         * from the prompt's own constants (sum_core.h), not quoted. */
        char ask[2048];
        snprintf(ask, sizeof ask, OCD_SUM_NOTES_ASK, 8, OCD_SUM_CITES_MAX);
        CHECK(starts_with(prompt.p, intro) && shows_lines(prompt.p, &l) && ends_with(prompt.p, ask));
        CHECK(strstr(ask, OCD_SUM_NOTES_FORM) != NULL);
    }
    /* contract: the answer's grammar (GBNF), which the model is held to */
    CHECK(strstr(g.p, "root ::= note{1,8}\n") && strstr(g.p, "id ::= \"1\" | \"2\" | \"3\"\n"));
    ocd_sum_buf_free(&prompt);
    ocd_sum_buf_free(&g);
#define FACT_TICKET "Ann asked Bob to look at ticket 6701, and he took it."
#define FACT_ORDERS "Four orders were cancelled."
    const char *notes =
        "- [1][2] action | Ticket 6701 | " FACT_TICKET "\n"
        "- [1] action | ticket | ann asked bob to look at ticket 6701.\n"
        "- [3] event | Orders | " FACT_ORDERS " Order 9999 was refunded.\n"
        "- [2] decision | Ticket | Cara closed the ticket.\n"
        "- [3] event | Orders | None\n";
    int dropped = 0;
    CHECK(ocd_sum_parse_notes(notes, &l, &out, &dropped, 0) == 2);
    /* Dropped: the repeat, the sentence with a number no line has, the note
     * naming someone its line does not, and the one saying nothing. */
    CHECK(dropped == 3);
    {
        /* The body, read as JSON: the two notes kept, each its kind, topic,
         * text (the sentence the number was not in kept), the lines cited and
         * covered, and who. */
        oct_json d;
        CHECK(out.p && jparse(&d, out.p) == 0);
        static const long long r0[] = { 100, 101 }, r1[] = { 102, 103, 104 }, a1[] = { 102, 103, 104, 105 };
        CHECK(jlen(&d, "notes") == 2);
        CHECK(jis(&d, "notes[0].kind", "action") && jis(&d, "notes[0].topic", "Ticket 6701") &&
              jis(&d, "notes[0].text", FACT_TICKET) && jints(&d, "notes[0].refs", r0, 2) &&
              jints(&d, "notes[0].all", r0, 2) && jlen(&d, "notes[0].by") == 2 &&
              jis(&d, "notes[0].by[0]", "Ann") && jis(&d, "notes[0].by[1]", "Bob"));
        CHECK(jis(&d, "notes[1].kind", "event") && jis(&d, "notes[1].topic", "Orders") &&
              jis(&d, "notes[1].text", FACT_ORDERS) && jints(&d, "notes[1].refs", r1, 3) &&
              jints(&d, "notes[1].all", a1, 4) && jlen(&d, "notes[1].by") == 2 &&
              jis(&d, "notes[1].by[0]", "Bot") && jis(&d, "notes[1].by[1]", "Cara"));
        oct_json_free(&d);
    }
    /* Read back as lines for the next level: each stands for what its note does. */
    ocd_sum_lines up = {0};
    CHECK(ocd_sum_notes_lines(out.p, "On Fri 04 Sep:", &up) == 0 && up.n == 2);
    if (up.n == 2) {
        /* contract: a note as the next level's line -- (kind) topic: text */
        CHECK(!strcmp(up.v[0].text, "(action) Ticket 6701: " FACT_TICKET) &&
              up.v[0].kind == 'a' && up.v[0].label && up.v[0].n_all == 2 && !strcmp(up.v[0].by, "Ann\nBob"));
        CHECK(up.v[1].kind == 'e' && up.v[1].n_all == 4 && up.v[1].n_refs == 3 && !up.v[1].label);
    }
    CHECK(ocd_sum_body_empty(out.p) == 0 && ocd_sum_body_empty("{\"notes\":[]}") == 1);
    ocd_sum_buf_free(&out);
    /* Not notes: nothing cited, no "|". */
    CHECK(ocd_sum_parse_notes("Here are some notes.\n", &l, &out, &dropped, 0) == 0);
    /* One more note than asked for: the first `notes_max` kept are taken. */
    ocd_sum_buf_free(&out);
    memset(&out, 0, sizeof out);
    CHECK(ocd_sum_parse_notes("- [1] action | Ticket | Ann asked Bob to look at the ticket.\n"
                             "- [3] event | Orders | Four orders were cancelled.\n"
                             "- [2] decision | Ticket | Cara closed the ticket.\n", &l, &out, &dropped, 2) == 2);
    {
        oct_json d;   /* the first two kept, in order; the third, a decision, not */
        CHECK(jparse(&d, out.p) == 0 && jlen(&d, "notes") == 2 && jis(&d, "notes[0].kind", "action") &&
              jis(&d, "notes[1].kind", "event"));
        oct_json_free(&d);
    }
    ocd_sum_buf_free(&out);

    /* The summary: sized to its span -- a word to every ten, between the floor
     * and the ceiling, never longer than the span; a topic to every hundred. */
    ocd_sum_caps cs, cf, tiny, huge;
    ocd_sum_caps_for(300, &cs);
    ocd_sum_caps_for(4000, &cf);
    ocd_sum_caps_for(12, &tiny);
    ocd_sum_caps_for(20000, &huge);
    CHECK(cs.total == OCD_SUM_MIN_WORDS && cs.topics == 2 && cs.topics_min == 0 && cs.details_min == 0 && cs.more == 0);
    CHECK(cf.total == 400 && cf.topics == 4 && cf.topics_min == 2 && cf.details_min == 2 && cf.details == 3 &&
          cf.more == OCD_SUM_MORE_TOPICS);
    CHECK(tiny.total == 12);
    CHECK(huge.total == OCD_SUM_MAX_WORDS && huge.topics == OCD_SUM_MAX_TOPICS && huge.topics_min == 4);
    /* The room: what the shape holds at most, well above the total; the
     * answer's rail is sized to it, not to the total. */
    CHECK(cs.room == 60 + 2 * (6 + 80 + 3 * 40) + 5 * 40 && cs.room > 6 * cs.total);
    CHECK(cf.room == 60 + 4 * (6 + 80 + 3 * 40) + 5 * 40 + 10 * 6 && cf.room > cf.total);
    /* The length is asked for in sentences a part and a ceiling on the whole. */
    const char *intro2 = "Notes on #support.";
    CHECK(ocd_sum_final_prompt(intro2, &up, &cf, &prompt, &g) == 0);
    {
        /* The intro, the lines, the form with its "more" line, the ask with
         * the caps' numbers, the more's ask and the citation rule: each built
         * from the prompt's constants (sum_core.h). */
        char ask[2048], more[256], cite[1024];
        snprintf(ask, sizeof ask, OCD_SUM_FINAL_ASK, cf.topics_min, cf.topics, cf.details_min, cf.details, cf.attention);
        snprintf(more, sizeof more, OCD_SUM_FINAL_ASK_MORE, cf.more);
        snprintf(cite, sizeof cite, OCD_SUM_FINAL_CITE, OCD_SUM_CITES_MAX);
        CHECK(starts_with(prompt.p, intro2) && shows_lines(prompt.p, &up));
        CHECK(strstr(prompt.p, OCD_SUM_FINAL_FORM) && strstr(prompt.p, OCD_SUM_FINAL_FORM_MORE));
        CHECK(strstr(prompt.p, ask) && strstr(prompt.p, more) && ends_with(prompt.p, cite));
    }
    /* contract: the answer's grammar (GBNF) */
    CHECK(strstr(g.p, "root ::= ov topic{2,4} attn? more?\n") && strstr(g.p, "aitem ::=") && strstr(g.p, "det{2,3}"));
    ocd_sum_buf_free(&prompt);
    ocd_sum_buf_free(&g);
    CHECK(ocd_sum_final_prompt("Messages.", &l, &cs, &prompt, &g) == 0);
    /* No more topics at this size: neither the line nor its rule. */
    CHECK(cs.more == 0 && strstr(prompt.p, OCD_SUM_FINAL_FORM) && !strstr(prompt.p, OCD_SUM_FINAL_FORM_MORE));
    /* contract: the answer's grammar (GBNF) */
    CHECK(strstr(g.p, "root ::= ov topic{0,2} attn?\n") && !strstr(g.p, "more ::="));
    ocd_sum_buf_free(&prompt);
    ocd_sum_buf_free(&g);

    /* Read back: the overview, topics ranked by weight (the decision first),
     * details, what needs attention, more topics; checked as notes are. */
    ocd_sum_lines both = {0};
    CHECK(ocd_sum_notes_lines("{\"notes\":[{\"kind\":\"event\",\"topic\":\"Orders\",\"text\":\"Four orders were "
                             "cancelled.\",\"refs\":[102],\"all\":[102,103,104,105],\"by\":[\"Bot\"]},"
                             "{\"kind\":\"decision\",\"topic\":\"Ticket\",\"text\":\"Bob took ticket 6701.\","
                             "\"refs\":[101],\"all\":[100,101],\"by\":[\"Ann\",\"Bob\"]}]}", NULL, &both) == 0);
#define OV_TEXT "Bob took ticket 6701, and four orders were cancelled."
    const char *ans =
        "Overview: [2] " OV_TEXT "\n"
        "## Orders\n"
        "[1] Four orders were cancelled.\n"
        "- [1] Four orders were cancelled.\n"
        "- [1] Order 77 was lost.\n"
        "## Ticket 6701\n"
        "[2] Bob took the ticket.\n"
        "- [2] Ann asked; Bob took it.\n"
        "Needs attention:\n"
        "- [2] action: Bob to fix ticket 6701\n"
        "- [2] question: Did Bot agree?\n"
        "More topics: 1. Lunch; 2. Parking [1][2]; orders; Lunch\n";
    ocd_sum_final f;
    CHECK(ocd_sum_parse_final(ans, &both, &cf, &f, &dropped) == 0);
    ocd_sum_final_rank(&f);
    CHECK(f.ov.text && !strcmp(f.ov.text, OV_TEXT) && f.ov.refs[0] == 101);
    CHECK(f.nt == 2);
    if (f.nt == 2) {
        /* contract: data in, data out -- the topic as titled */
        CHECK(!strcmp(f.top[0].title, "Ticket 6701") && f.top[0].weight == 3 && f.top[0].n_all == 2);
        CHECK(!strcmp(f.top[1].title, "Orders") && f.top[1].nd == 0 && f.top[1].n_all == 4);   /* repeat, invented number */
    }
    /* Bot wrote none of the lines the question cites, nor is named in them. */
    CHECK(f.na == 1 && f.att_kind[0] == 'a' && !strcmp(f.att[0].text, "Bob to fix ticket 6701"));   /* contract: as written */
    CHECK(f.nm == 2 && !strcmp(f.more[1], "Parking"));
    CHECK(dropped == 3);
    ocd_sum_buf_free(&out);
    CHECK(ocd_sum_final_json(&f, &out) == 0);
    {
        /* The stored body (sum_core.h), read as JSON. */
        oct_json d;
        static const long long r101[] = { 101 };
        CHECK(out.p && jparse(&d, out.p) == 0);
        CHECK(jis(&d, "overview.text", OV_TEXT) && jints(&d, "overview.refs", r101, 1));
        CHECK(jlen(&d, "topics") == 2 && jis(&d, "topics[0].title", "Ticket 6701") &&
              jis(&d, "topics[0].text", "Bob took the ticket.") && jints(&d, "topics[0].refs", r101, 1) &&
              jprim(&d, "topics[0].count", "2") && jlen(&d, "topics[0].people") == 2 &&
              jis(&d, "topics[0].people[0]", "Ann") && jis(&d, "topics[0].people[1]", "Bob") &&
              jlen(&d, "topics[0].details") == 1 && jis(&d, "topics[0].details[0].text", "Ann asked; Bob took it.") &&
              jints(&d, "topics[0].details[0].refs", r101, 1));
        CHECK(jis(&d, "topics[1].title", "Orders"));
        CHECK(jlen(&d, "attention") == 1 && jis(&d, "attention[0].kind", "action") &&
              jis(&d, "attention[0].text", "Bob to fix ticket 6701") && jints(&d, "attention[0].refs", r101, 1));
        CHECK(jlen(&d, "more") == 2 && jis(&d, "more[0]", "Lunch") && jis(&d, "more[1]", "Parking"));
        CHECK(jprim(&d, "words", "0"));
        oct_json_free(&d);
    }
    CHECK(ocd_sum_body_readable(out.p) && !ocd_sum_body_readable("{\"refs\":[],\"topics\":[]}"));
    ocd_sum_buf_free(&out);
    /* Held to a whole of 12 words: the lowest topic goes to "More topics", then
     * details and attention, then the account is cut at a sentence. */
    ocd_sum_caps small = cf;
    small.total = 12;
    CHECK(ocd_sum_final_fit(&f, &small) == 1);
    CHECK(f.nt <= 1 && f.na == 0 && !strcmp(f.more[0], "Orders"));
    ocd_sum_final_free(&f);
    /* Not a summary. */
    CHECK(ocd_sum_parse_final("I cannot help.\n", &both, &cf, &f, NULL) == -1);
    /* Citations written bare, as a model not held to the brackets writes them:
     * before the word, after it, a range, a list, with a colon; a number that
     * is part of a word or a time is not one. */
    CHECK(ocd_sum_parse_final("1-2 Overview: Bob took the ticket.\n"
                             "## Ticket\n"
                             "2: Bob took the ticket.\n"
                             "- 1, 2 Four orders were cancelled.\n"
                             "- 2 Bob took it at noon.\n"
                             "Needs attention:\n"
                             "- 2 action: Bob to fix ticket 6701\n", &both, &cf, &f, &dropped) == 0);
    /* contract: data in, data out -- the text as given, as far as it is kept */
    CHECK(f.ov.text && !strcmp(f.ov.text, "Bob took the ticket.") && f.ov.n_cited == 2);
    CHECK(f.nt == 1 && f.top[0].para.n_cited == 1 && f.top[0].para.cited[0] == 1);
    /* contract: data in, data out -- the text as given, as far as it is kept */
    CHECK(f.nt == 1 && f.top[0].nd == 2 && f.top[0].det[0].n_cited == 2 && !strcmp(f.top[0].det[1].text, "Bob took it at noon."));
    CHECK(f.na == 1 && f.att_kind[0] == 'a');
    ocd_sum_final_free(&f);
    CHECK(ocd_sum_parse_final("Overview: 12th was the day.\n", &both, &cf, &f, NULL) == -1);
    /* Bracketed citations before the word, and topic titles without "##". */
    CHECK(ocd_sum_parse_final("[1][2] Overview: Bob took the ticket.\n"
                             "[1][2] Ticket 6701\n"
                             "[2] Bob took the ticket.\n"
                             "- [1] Four orders were cancelled.\n"
                             "[1] Orders\n"
                             "[1] Four orders were cancelled.\n", &both, &cf, &f, &dropped) == 0);
    CHECK(f.ov.text && f.ov.n_cited == 2);
    /* contract: data in, data out -- the topics as titled */
    CHECK(f.nt == 2 && !strcmp(f.top[0].title, "Ticket 6701") && f.top[0].nd == 1 && !strcmp(f.top[1].title, "Orders"));
    /* contract: data in, data out -- the text as given, as far as it is kept */
    CHECK(f.nt == 2 && f.top[1].para.text && !strcmp(f.top[1].para.text, "Four orders were cancelled."));
    ocd_sum_final_free(&f);

    /* The headings written as titles are the sections they name, not topics. */
    CHECK(ocd_sum_parse_final("Overview: [1] Bob took the ticket.\n"
                             "## Ticket 6701\n"
                             "[2] Bob took the ticket.\n"
                             "## Needs attention\n"
                             "- [2] question: Ann asked who has the ticket.\n"
                             "## More topics: Orders; Returns\n", &both, &cf, &f, &dropped) == 0);
    /* contract: data in, data out -- the topic as titled */
    CHECK(f.nt == 1 && !strcmp(f.top[0].title, "Ticket 6701"));
    CHECK(f.na == 1 && f.nm == 2 && !strcmp(f.more[1], "Returns"));
    ocd_sum_final_free(&f);

    /* Cutting a part: at the last whole sentence that fits, else at a word. */
    char t1[] = "One two three. Four five six seven.";
    /* contract: data in, data out -- the text as given, as far as it is kept */
    CHECK(ocd_sum_cut_words(t1, 5) == 1 && !strcmp(t1, "One two three."));
    char t2[] = "One two three four five six.";
    /* contract: data in, data out -- the text as given, as far as it is kept */
    CHECK(ocd_sum_cut_words(t2, 3) == 1 && !strcmp(t2, "One two three"));
    CHECK(ocd_sum_cut_words(t2, 9) == 0);
    {
        /* The whole prompt is the rewrite's constant over the part, its words and the cap. */
        const char *part = "Too long a part.";
        char want[512];
        snprintf(want, sizeof want, OCD_SUM_REWRITE_ASK, (size_t)4, part, 3);
        CHECK(ocd_sum_words(part) == 4);
        CHECK(ocd_sum_rewrite_prompt(part, 3, &prompt, &g) == 0);
        CHECK(prompt.p && !strcmp(prompt.p, want) && strstr(g.p, "{3,24}"));
    }
    ocd_sum_buf_free(&prompt);
    ocd_sum_buf_free(&g);

    ocd_sum_lines_free(&both);
    ocd_sum_lines_free(&up);
    ocd_sum_lines_free(&l);
    ocd_sum_cut_free(&c);
}

/* A message too big for a chunk splits at paragraphs, then lines, sentences and
 * words, and loses nothing. */
static void test_split(void) {
    static char text[6000];
    text[0] = '\0';
    for (int p = 0; p < 6; p++) {
        for (int s = 0; s < 8; s++) strcat(text, "This sentence is about twenty-five bytes. ");
        strcat(text, "\n\n");
    }
    char **parts = NULL;
    int n = 0;
    CHECK(ocd_sum_split_text(text, 100, &parts, &n) == 0);
    CHECK(n >= 4);
    size_t total = 0;
    ocd_sum_buf joined = {0};
    for (int i = 0; i < n; i++) {
        CHECK(strlen(parts[i]) <= 100 * OCD_SUM_BYTES_PER_TOKEN);
        total += strlen(parts[i]);
        ocd_sum_buf_puts(&joined, parts[i]);
    }
    CHECK(total == strlen(text) && !strcmp(joined.p, text));
    /* Whole paragraphs where they fit. */
    CHECK(n > 0 && strstr(parts[0], "\n\n") != NULL);
    ocd_sum_buf_free(&joined);
    ocd_sum_parts_free(parts, n);
    /* One word longer than a part: cut, never inside a character. */
    static char word[900];
    memset(word, 0, sizeof word);
    for (int i = 0; i + 2 < (int)sizeof word - 1; i += 2) { word[i] = (char)0xC3; word[i + 1] = (char)0xA9; }
    CHECK(ocd_sum_split_text(word, 50, &parts, &n) == 0);
    for (int i = 0; i < n; i++) CHECK(((unsigned char)parts[i][0] & 0xC0) != 0x80);
    ocd_sum_parts_free(parts, n);
}

/* The model made on first use (sum_fetch.h): a stand-in for the repository,
 * as the outgoing-request hook, holds a small model of the family as Qwen
 * publishes one; it is fetched, each file checked, converted, the result
 * checked, the sources deleted and the licence kept; a second start fetches
 * nothing; a wrong file, a wrong result and a stop each leave nothing behind. */
typedef struct {
    char dir[512];
    int  served;
} filesrv;

/* GET <base>/m/<name>: the file of that name in s->dir, or a 404. */
static int filesrv_hook(void *ctx, const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    (void)err; (void)errcap;
    filesrv *s = ctx;
    char name[256] = "", path[1200];
    sscanf(rq->head, "GET /m/%255s", name);
    snprintf(path, sizeof path, "%s/%s", s->dir, name);
    FILE *f = name[0] ? fopen(path, "rb") : NULL;
    if (!f) return ocd_https_resp_set(r, 404, NULL, NULL, 0);
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *body = malloc(len > 0 ? (size_t)len : 1);
    size_t got = body && len > 0 ? fread(body, 1, (size_t)len, f) : 0;
    fclose(f);
    char head[64];
    snprintf(head, sizeof head, "Content-Length: %zu\r\n", got);
    int rc = ocd_https_resp_set(r, 200, head, body, got);
    free(body);
    s->served++;
    return rc;
}

static void hex_sha_file(const char *path, char hex[65]) {
    unsigned char sha[32];
    FILE *f = fopen(path, "rb");
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    unsigned char buf[65536];
    size_t r;
    while (f && (r = fread(buf, 1, sizeof buf, f)) > 0) mbedtls_sha256_update(&c, buf, r);
    if (f) fclose(f);
    mbedtls_sha256_finish(&c, sha);
    mbedtls_sha256_free(&c);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", sha[i]);
}

static int exists(const char *dir, const char *name) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    struct stat st;
    return stat(p, &st) == 0;
}

static int pause_never(void *ctx) { (void)ctx; return 0; }
static int pause_stop(void *ctx) { (void)ctx; return 1; }

static void test_model_fetch(void) {
    char srv_dir[512], tmp[512];
    CHECK(oc_test_mkdtemp("sumfetch-src", srv_dir, sizeof srv_dir) == 0);
    CHECK(oc_test_sumkit_model(srv_dir, SKF_NONE) == 0);
    /* What the conversion must give: the fixture converted here. */
    char pack[1200], pack_hex[65];
    snprintf(pack, sizeof pack, "%s/expected.bin", srv_dir);
    char err[512] = "";
    CHECK(sk_summary_pack(srv_dir, pack, 0, NULL, NULL, NULL, NULL, err, sizeof err) == 0);
    hex_sha_file(pack, pack_hex);
    unlink(pack);
    static const char *const names[4] = { "config.json", "tokenizer.json", "LICENSE", "model.safetensors" };
    char hex[4][65], path[1200];
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", srv_dir, names[i]);
        hex_sha_file(path, hex[i]);
    }
    filesrv s;
    memset(&s, 0, sizeof s);
    snprintf(s.dir, sizeof s.dir, "%s", srv_dir);
    ocd_https_seam_set_hook(filesrv_hook, &s);
    const char *base = "https://models.test/m/";
    ocd_sum_source_file files[4];
    for (int i = 0; i < 4; i++) files[i] = (ocd_sum_source_file){ names[i], names[i], hex[i], 64u << 20 };
    ocd_sum_source src = { base, files, 4, pack_hex };
    volatile int stop = 0;
    char out[1200];

    /* Made, checked, the sources gone and the licence kept. */
    CHECK(oc_test_mkdtemp("sumfetch", tmp, sizeof tmp) == 0);
    CHECK(ocd_sum_model_ensure(tmp, &src, &stop, pause_never, NULL, out, sizeof out, err, sizeof err) == 0);
    CHECK(s.served == 4 && exists(tmp, "summary.bin") && exists(tmp, "summary.bin.ok") && exists(tmp, "LICENSE") &&
          !exists(tmp, "source"));
    char got[65];
    hex_sha_file(out, got);
    CHECK(strcmp(got, pack_hex) == 0);
    /* A second start fetches nothing. */
    CHECK(ocd_sum_model_ensure(tmp, &src, &stop, pause_never, NULL, out, sizeof out, err, sizeof err) == 0 &&
          s.served == 4);
    oc_test_rmtree(tmp);

    /* A source that is not the one pinned. */
    files[0].sha256 = "0000000000000000000000000000000000000000000000000000000000000000";
    CHECK(oc_test_mkdtemp("sumfetch", tmp, sizeof tmp) == 0);
    CHECK(ocd_sum_model_ensure(tmp, &src, &stop, pause_never, NULL, out, sizeof out, err, sizeof err) == -1 &&
          strstr(err, "config.json is not the one expected")); /* contract: the log names the file that failed */
    CHECK(!exists(tmp, "summary.bin") && !exists(tmp, "source"));
    oc_test_rmtree(tmp);
    files[0].sha256 = hex[0];
    /* A conversion whose result is not the one pinned. */
    src.pack_sha256 = "1111111111111111111111111111111111111111111111111111111111111111";
    CHECK(oc_test_mkdtemp("sumfetch", tmp, sizeof tmp) == 0);
    CHECK(ocd_sum_model_ensure(tmp, &src, &stop, pause_never, NULL, out, sizeof out, err, sizeof err) == -1 &&
          strstr(err, "converted model is not the one expected")); /* contract: the log says the conversion failed its check */
    CHECK(!exists(tmp, "summary.bin") && !exists(tmp, "summary.bin.new") && !exists(tmp, "source"));
    oc_test_rmtree(tmp);
    src.pack_sha256 = pack_hex;
    /* Stopped: while fetching, and between the conversion's tensors. */
    stop = 1;
    CHECK(oc_test_mkdtemp("sumfetch", tmp, sizeof tmp) == 0);
    CHECK(ocd_sum_model_ensure(tmp, &src, &stop, pause_never, NULL, out, sizeof out, err, sizeof err) == -1 &&
          strstr(err, "stopped"));
    CHECK(!exists(tmp, "summary.bin") && !exists(tmp, "source"));
    stop = 0;
    CHECK(ocd_sum_model_ensure(tmp, &src, &stop, pause_stop, NULL, out, sizeof out, err, sizeof err) == -1 &&
          strstr(err, "stopped"));
    CHECK(!exists(tmp, "summary.bin") && !exists(tmp, "summary.bin.new") && !exists(tmp, "source"));
    oc_test_rmtree(tmp);

    ocd_https_seam_set_hook(NULL, NULL);
    oc_test_rmtree(srv_dir);
}

/* The harness's release (OPENCHIME_DEV_HARNESS_SUMMARY_ORIGIN and _PINS): the same
 * fetch from the harness's origin against the pins in its file, in place of
 * the release's; a pins file with no pack pin, or none at all, is refused. */
static void test_model_fetch_harness(void) {
    char srv_dir[512], tmp[512], err[512] = "", out[1200];
    CHECK(oc_test_mkdtemp("sumfetch-src", srv_dir, sizeof srv_dir) == 0);
    CHECK(oc_test_sumkit_model(srv_dir, SKF_NONE) == 0);
    char pack[1200], pack_hex[65];
    snprintf(pack, sizeof pack, "%s/expected.bin", srv_dir);
    CHECK(sk_summary_pack(srv_dir, pack, 0, NULL, NULL, NULL, NULL, err, sizeof err) == 0);
    hex_sha_file(pack, pack_hex);
    unlink(pack);
    static const char *const names[4] = { "config.json", "tokenizer.json", "LICENSE", "model.safetensors" };
    char pins[1200], path[1200], hex[65];
    snprintf(pins, sizeof pins, "%s/pins", srv_dir);
    FILE *f = fopen(pins, "w");
    CHECK(f != NULL);
    for (int i = 0; f && i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", srv_dir, names[i]);
        hex_sha_file(path, hex);
        fprintf(f, "file %s %s %s %u\n", names[i], names[i], hex, 64u << 20);
    }
    if (f) { fprintf(f, "pack %s\n", pack_hex); fclose(f); }
    filesrv s;
    memset(&s, 0, sizeof s);
    snprintf(s.dir, sizeof s.dir, "%s", srv_dir);
    ocd_https_seam_set_hook(filesrv_hook, &s);
    ocd_sum_source src;
    CHECK(ocd_sum_source_harness("https://models.test/m/", pins, &src, err, sizeof err) == 0);
    CHECK(src.n_files == 4 && !strcmp(src.base_url, "https://models.test/m/") && !strcmp(src.pack_sha256, pack_hex));
    volatile int stop = 0;
    CHECK(oc_test_mkdtemp("sumfetch", tmp, sizeof tmp) == 0);
    CHECK(ocd_sum_model_ensure(tmp, &src, &stop, pause_never, NULL, out, sizeof out, err, sizeof err) == 0);
    CHECK(s.served == 4 && exists(tmp, "summary.bin") && exists(tmp, "LICENSE"));
    oc_test_rmtree(tmp);
    /* Pins with no pack, and no pins file at all. */
    f = fopen(pins, "w");
    if (f) { fprintf(f, "file config.json config.json %s 100\n", pack_hex); fclose(f); }
    CHECK(ocd_sum_source_harness("https://models.test/m/", pins, &src, err, sizeof err) == -1);
    snprintf(path, sizeof path, "%s/no-such-pins", srv_dir);
    CHECK(ocd_sum_source_harness("https://models.test/m/", path, &src, err, sizeof err) == -1);
    ocd_https_seam_set_hook(NULL, NULL);
    oc_test_rmtree(srv_dir);
}

/* --- the store, its guard and the purge ---------------------------------------- */

/* Every migration, each its own committed transaction, run once into a
 * template that each test's database begins as a copy of. */
static int copy_template(const char *path) {
    static int made;
    char tpl[320];
    db_at("template.db", tpl, sizeof tpl);
    if (!made) {
        unlink(tpl);
        sqlite3 *db = NULL;
        char *err = NULL;
        made = sqlite3_open(tpl, &db) == SQLITE_OK && ocd_migrate_default(db, &err) == 0 ? 1 : -1;
        free(err);
        sqlite3_close(db);
    }
    if (made < 0) return -1;
    FILE *in = fopen(tpl, "rb"), *out = fopen(path, "wb");
    char buf[65536];
    size_t n;
    int ok = in && out;
    while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in) fclose(in);
    if (out) fclose(out);
    return ok ? 0 : -1;
}

static sqlite3 *fresh_db(const char *path) {
    unlink(path);
    sqlite3 *db = NULL;
    if (copy_template(path) != 0 || sqlite3_open(path, &db) != SQLITE_OK) { sqlite3_close(db); return NULL; }
    sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON;"
                     "INSERT INTO users(id, subject, display_name, created_at_ms) VALUES(10,'a','Ann',0),(11,'b','Bob',0);"
                     "INSERT INTO channels(id, kind, name, is_public, created_at_ms) VALUES(1,'channel','support',1,0);"
                     "INSERT INTO channel_members(channel_id, user_id, joined_at_ms) VALUES(1,10,0),(1,11,0);",
                 NULL, NULL, NULL);
    return db;
}

static void add_msg(sqlite3 *db, int64_t id, int64_t parent, int64_t author, int64_t at, const char *body) {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "INSERT INTO messages(id, channel_id, author_id, body, created_at_ms, parent_id) "
                           "VALUES(?1,1,?2,?3,?4,?5);", -1, &st, NULL);
    sqlite3_bind_int64(st, 1, id);
    sqlite3_bind_int64(st, 2, author);
    sqlite3_bind_blob(st, 3, body, (int)strlen(body), SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, at);
    if (parent) sqlite3_bind_int64(st, 5, parent); else sqlite3_bind_null(st, 5);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

static int count_nodes(sqlite3 *db) {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM summary_nodes;", -1, &st, NULL);
    int n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    return n;
}

static void test_store(void) {
    char pathb[320];
    const char *path = db_at("store.db", pathb, sizeof pathb);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    add_msg(db, 1, 0, 10, 1000, "hello");
    add_msg(db, 2, 1, 11, 2000, "a reply");
    add_msg(db, 3, 0, 10, 90000000, "another day");

    ocd_sum_window w;
    CHECK(ocd_sum_load_window(db, 1, 0, 86400000, &w) == 0);
    /* contract: data in, data out -- the channel and author as stored */
    CHECK(w.n == 2 && !strcmp(w.channel, "support") && !strcmp(w.msgs[1].author, "Bob"));
    ocd_sum_window_free(&w);

    /* chunk(1,2) <- period(day 0); chunk(3) <- period(day 1) */
    ocd_sum_new n[4];
    memset(n, 0, sizeof n);
    ocd_sum_input in0[2] = { { OCD_SUM_IN_MSG, 1, 0 }, { OCD_SUM_IN_MSG, 2, 0 } };
    ocd_sum_input in1[1] = { { OCD_SUM_IN_NEW, 0, 0 } };
    ocd_sum_input in2[1] = { { OCD_SUM_IN_MSG, 3, 0 } };
    ocd_sum_input in3[1] = { { OCD_SUM_IN_NEW, 2, 0 } };
    ocd_sum_input *ins[4] = { in0, in1, in2, in3 };
    int nin[4] = { 2, 1, 1, 1 };
    int kinds[4] = { OCD_SUM_KIND_CHUNK, OCD_SUM_KIND_PERIOD, OCD_SUM_KIND_CHUNK, OCD_SUM_KIND_PERIOD };
    int64_t starts[4] = { 1000, 0, 90000000, 86400000 }, ends[4] = { 2000, 86400000, 90000000, 172800000 };
    for (int i = 0; i < 4; i++) {
        n[i].kind = kinds[i];
        n[i].in = malloc((size_t)nin[i] * sizeof *n[i].in);
        memcpy(n[i].in, ins[i], (size_t)nin[i] * sizeof *n[i].in);
        n[i].n_in = nin[i];
        ocd_sum_ikey('x', n[i].in, n[i].n_in, n[i].ikey, sizeof n[i].ikey);
        n[i].body = strdup("{\"notes\":[{\"kind\":\"event\",\"topic\":\"x\",\"text\":\"x\",\"refs\":[],\"all\":[],\"by\":[]}]}");
        n[i].start_ms = starts[i];
        n[i].end_ms = ends[i];
    }
    CHECK(ocd_sum_store(db, 1, "v1", n, 4) == 0);
    CHECK(count_nodes(db) == 4);
    int64_t id = 0;
    char *body = NULL;
    CHECK(ocd_sum_find_period(db, 1, 0, 86400000, 0, "v1", 0, &id, &body, NULL, 0) == 1 && id == n[1].id);
    free(body);
    body = NULL;
    /* An older version is served only when asked for. */
    CHECK(ocd_sum_find_period(db, 1, 0, 86400000, 0, "v2", 0, &id, &body, NULL, 0) == 0);
    char got[32] = "";
    CHECK(ocd_sum_find_period(db, 1, 0, 86400000, 0, "v2", 1, &id, &body, got, sizeof got) == 1 && !strcmp(got, "v1"));
    free(body);

    /* An edit purges the chunk and the period above it, and nothing else. */
    sqlite3_exec(db, "UPDATE messages SET edited_at_ms=5 WHERE id=2;", NULL, NULL, NULL);
    CHECK(ocd_sum_purge(db, 1, 2, 1, 2000) == 2);
    CHECK(count_nodes(db) == 2);
    /* The guard: a batch read before the edit is refused, and nothing is kept. */
    for (int i = 0; i < 2; i++) n[i].id = 0;
    CHECK(ocd_sum_store(db, 1, "v1", n, 2) == 1);
    CHECK(count_nodes(db) == 2);
    /* A new message on day 1 purges that day's period (and only it). */
    add_msg(db, 4, 0, 11, 95000000, "new");
    CHECK(ocd_sum_purge(db, 1, 4, 4, 95000000) == 1);
    CHECK(count_nodes(db) == 1);
    ocd_sum_new_free(n, 4);
    sqlite3_close(db);
    unlink(path);
}

/* --- the load gate -------------------------------------------------------------- */

typedef struct { uint64_t busy, total, mem, net, now; } fake;
static int f_cpu(void *c, uint64_t *b, uint64_t *t) { fake *f = c; *b = f->busy; *t = f->total; return 0; }
static int f_mem(void *c, uint64_t *m) { *m = ((fake *)c)->mem; return 0; }
static int f_net(void *c, uint64_t *n) { *n = ((fake *)c)->net; return 0; }
static uint64_t f_now(void *c) { return ((fake *)c)->now; }

static void tick(fake *f, unsigned busy_pct, uint64_t mem, uint64_t net) {
    f->now += OCD_SUM_LOAD_SAMPLE_MS;
    f->total += 1000;
    f->busy += busy_pct * 10;
    f->mem = mem;
    f->net += net;
}

static void test_gate(void) {
    fake f = { 0, 0, 4096, 0, 1000 };
    ocd_sum_probe p = { f_cpu, f_mem, f_net, f_now, &f };
    ocd_sum_load g;
    ocd_sum_load_init(&g, &p);
    CHECK(ocd_sum_load_busy(&g) == 1);             /* the first reading is a baseline */
    tick(&f, 10, 4096, 0);
    CHECK(ocd_sum_load_busy(&g) == 0);
    CHECK(!ocd_sum_load_settled(&g));
    for (unsigned i = 0; i < OCD_SUM_IDLE_SETTLE_MS / OCD_SUM_LOAD_SAMPLE_MS; i++) { tick(&f, 10, 4096, 0); ocd_sum_load_busy(&g); }
    CHECK(ocd_sum_load_settled(&g));
    tick(&f, 90, 4096, 0);
    CHECK(ocd_sum_load_busy(&g) == 1);             /* busy CPU pauses */
    CHECK(!ocd_sum_load_settled(&g));
    tick(&f, 60, 4096, 0);
    CHECK(ocd_sum_load_busy(&g) == 1);             /* above the resume line: still paused */
    tick(&f, 30, 4096, 0);
    CHECK(ocd_sum_load_busy(&g) == 0);
    tick(&f, 10, 100, 0);
    CHECK(ocd_sum_load_busy(&g) == 1);             /* low memory pauses */
    CHECK(!ocd_sum_load_should_unload(&g));
    for (unsigned i = 0; i < OCD_SUM_MEM_UNLOAD_MS / OCD_SUM_LOAD_SAMPLE_MS; i++) { tick(&f, 10, 100, 0); ocd_sum_load_busy(&g); }
    CHECK(ocd_sum_load_should_unload(&g));         /* ...and, kept low, unloads */
    tick(&f, 10, 4096, (uint64_t)OCD_SUM_NET_BUSY_BPS * 2);
    CHECK(ocd_sum_load_busy(&g) == 1);             /* people's traffic pauses */
    CHECK(!ocd_sum_load_should_unload(&g));
}

/* --- the whole build, over a stub model ----------------------------------------- */

/* The stub: every call is checked to carry the one system prompt, and answers
 * by its grammar -- notes, a summary or a rewrite -- citing line 1. In "fat"
 * mode its notes are the most it may write, each long, so merging is needed. */
typedef struct {
    int calls, leaf, merge, part, final, rewrite, shorten, other_system, fat;
    int long_finals;   /* the first this many summaries are written far over their total */
    int fail_finals;   /* the first this many summary calls fail outright */
    int runaway_finals; /* the first this many summary calls run away (hit their rail) */
} stub;
/* The stub's own words, which a test finds again where they are passed on:
 * tokens of its own, not sentences. A long answer's detail, forty times over. */
#define STUB_DOWN    "stub-model-down"
#define STUB_RUNAWAY "stub-ran-away"
/* The long answer's detail, and a phrase from it to find in a stored summary:
 * test data the stub writes, so finding it is finding the stub's own words. */
#define LONG_MARK    "after the usual discussion"
#define LONG_DETAIL  "- [1] They agreed to ship it on the day they had planned, " LONG_MARK ".\n"
static void *s_open(void *ctx, char *err, size_t cap) { (void)err; (void)cap; return ctx; }
static void s_close(void *h) { (void)h; }
static int s_run(void *h, const char *system, const char *user, const char *grammar, int max_out,
                 ocd_sum_gate_fn gate, void *gctx, char **out, ocd_sum_run_stats *st, char *err, size_t cap) {
    (void)max_out; (void)err; (void)cap;
    stub *s = h;
    if (gate && gate(gctx)) return -1;
    if (st) memset(st, 0, sizeof *st);
    s->calls++;
    if (system != ocd_sum_system) s->other_system++;
    ocd_sum_buf b = {0};
    /* contract: the grammar's rules (GBNF) say which answer is asked for */
    if (grammar && strstr(grammar, "note ::=")) {
        /* Which stage, by the intro it opens with (sum_core.h). */
        if (opens_with_fmt(user, OCD_SUM_INTRO_MESSAGES)) s->leaf++;
        else if (opens_with_fmt(user, OCD_SUM_INTRO_NOTES)) s->merge++;
        else if (opens_with_fmt(user, OCD_SUM_INTRO_PART)) s->part++;
        /* As many notes as the grammar allows ("note{1,N}"), when fat. */
        const char *brace = strstr(grammar, "note{1,");
        int n = s->fat && brace ? atoi(brace + 7) : 1;
        for (int i = 0; i < n && i < 26; i++)
            ocd_sum_buf_printf(&b, "- [1] decision | plan %c | They agreed to ship the %c release on the planned day, "
                                  "as discussed at length by everyone involved in the thread, after the usual "
                                  "back and forth about what was ready and what was not and who would do it.\n",
                              'a' + i, 'a' + i);
    /* contract: the grammar's rules (GBNF) say which answer is asked for */
    } else if (grammar && strstr(grammar, "ov ::=") && opens_with_fmt(user, OCD_SUM_SHORTEN_HEAD)) {
        /* Asked to write it again shorter: shorter it is, unless still told
         * to write long. */
        s->shorten++;
        if (s->long_finals > 0) {
            s->long_finals--;
            ocd_sum_buf_puts(&b, "Overview: [1] They agreed to ship.\n## Plan\n[1] They agreed to ship.\n");
            for (int i = 0; i < 40; i++) ocd_sum_buf_puts(&b, LONG_DETAIL);
        } else {
            ocd_sum_buf_puts(&b, "Overview: [1] They agreed to ship.\n## Plan\n[1] They agreed to ship.\n- [1] agreed\n");
        }
    /* contract: the grammar's rules (GBNF) */
    } else if (grammar && strstr(grammar, "ov ::=")) {
        s->final++;
        if (s->fail_finals > 0) {
            s->fail_finals--;
            snprintf(err, cap, "%s", STUB_DOWN);
            if (st) st->fail = OCD_SUM_FAIL_MODEL;
            return -1;
        }
        if (s->runaway_finals > 0) {
            s->runaway_finals--;
            *out = strdup("!!!!!!!!!!!!");
            snprintf(err, cap, "%s %d", STUB_RUNAWAY, max_out);
            if (st) st->fail = OCD_SUM_FAIL_RUNAWAY;
            return -1;
        }
        if (s->long_finals > 0) {
            s->long_finals--;
            ocd_sum_buf_puts(&b, "Overview: [1] They agreed to ship.\n## Plan\n[1] They agreed to ship.\n");
            for (int i = 0; i < 40; i++) ocd_sum_buf_puts(&b, LONG_DETAIL);
        } else {
            ocd_sum_buf_puts(&b, "Overview: [1] They agreed to ship.\n## Plan\n[1] They agreed to ship.\n- [1] agreed\n");
        }
    } else {
        s->rewrite++;
        ocd_sum_buf_puts(&b, "Shorter.\n");
    }
    *out = b.p;
    return 0;
}

typedef struct { sqlite3 *db; int stores; char last[4096]; char err[600]; int rewrites; } sink;
static int k_store(void *ctx, const ocd_sum_answer *a, ocd_sum_new *nodes, int n) {
    sink *k = ctx;
    k->stores++;
    k->rewrites = a->rewrites;
    int rc = n ? ocd_sum_store(k->db, a->channel, a->version, nodes, n) : 0;
    if (!a->ok) { snprintf(k->err, sizeof k->err, "%s", a->err ? a->err : ""); return 0; }
    if (rc == 0 && a->body) snprintf(k->last, sizeof k->last, "%s", a->body);
    return rc;
}

static void setup(ocd_sum_worker_cfg *cfg, const char *path, ocd_sum_engine *e, sink *k, size_t threshold) {
    memset(cfg, 0, sizeof *cfg);
    cfg->db_path = path;
    cfg->engine = e;
    cfg->sink.store = k_store;
    cfg->sink.ctx = k;
    cfg->threshold = threshold;
    cfg->gap_ms = OCD_SUM_GAP_MS;
}

static int count_where(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    int n = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1;
    sqlite3_finalize(st);
    return n;
}

static void drop_db(const char *path) {
    char p[400];
    unlink(path);
    snprintf(p, sizeof p, "%s-wal", path);
    unlink(p);
    snprintf(p, sizeof p, "%s-shm", path);
    unlink(p);
}

static void test_build(void) {
    char pathb[320];
    const char *path = db_at("build.db", pathb, sizeof pathb);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    /* Two quiet-separated conversations on one day, one on the next. */
    add_msg(db, 1, 0, 10, 1 * 3600000, "We should ship on Friday.");
    add_msg(db, 2, 1, 11, 1 * 3600000 + MIN, "Agreed.");
    add_msg(db, 3, 0, 11, 5 * 3600000, "Lunch?");
    add_msg(db, 4, 0, 10, 30 * 3600000, "Shipped.");
    stub s = {0};
    ocd_sum_engine e = { &s, "stub", s_open, s_close, s_run, 0 };
    sink k = { db, 0, "", "", 0 };
    ocd_sum_worker_cfg cfg;
    setup(&cfg, path, &e, &k, OCD_SUM_THRESHOLD_TOKENS);
    char err[600] = "";
    /* A span that fits one prompt is summarized from its messages, in one call. */
    CHECK(ocd_sum_build_now(&cfg, 1, 0, 2 * 86400000ll, 0, err, sizeof err) == 0);
    CHECK(s.calls == 1 && s.final == 1 && s.leaf == 0 && s.other_system == 0);
    {
        /* What the client is sent: the stub's overview, citing message 1; the
         * topic covers one message, by Ann. */
        oct_json d;
        static const long long r1[] = { 1 };
        CHECK(jparse(&d, k.last) == 0 && jis(&d, "summary.overview.text", "They agreed to ship.") &&
              jints(&d, "summary.overview.refs", r1, 1));
        CHECK(jprim(&d, "summary.topics[0].count", "1") && jlen(&d, "summary.topics[0].people") == 1 &&
              jis(&d, "summary.topics[0].people[0]", "Ann"));
        oct_json_free(&d);
    }
    /* Again: found, nothing asked. */
    int before = s.calls;
    CHECK(ocd_sum_build_now(&cfg, 1, 0, 2 * 86400000ll, 0, err, sizeof err) == 0);
    CHECK(s.calls == before);
    /* Another span over some of the same messages is its own summary. */
    CHECK(ocd_sum_build_now(&cfg, 1, 0, 86400000ll, 0, err, sizeof err) == 0);
    CHECK(s.calls == before + 1);
    /* An edit purges what was built on the message; the next request builds again. */
    sqlite3_exec(db, "UPDATE messages SET edited_at_ms=7, body=CAST('Shipped late.' AS BLOB) WHERE id=4;", NULL, NULL, NULL);
    CHECK(ocd_sum_purge(db, 1, 4, 4, 30 * 3600000) >= 1);
    before = s.calls;
    CHECK(ocd_sum_build_now(&cfg, 1, 0, 2 * 86400000ll, 0, err, sizeof err) == 0);
    CHECK(s.calls == before + 1);
    /* Idle work takes notes on the chunks ahead of time. */
    add_msg(db, 5, 0, 10, 50 * 3600000, "Next week.");
    add_msg(db, 6, 0, 11, 55 * 3600000, "Sure.");
    before = s.calls;
    CHECK(ocd_sum_chunks_now(&cfg, 1, 2 * 86400000ll, 3 * 86400000ll, err, sizeof err) == 0);
    CHECK(s.calls == before + 2 && s.leaf == 2);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE kind=0 AND json_extract(body,'$.notes[0].kind')='decision';") == 2);
    /* An empty span: no call, an empty summary. */
    before = s.calls;
    CHECK(ocd_sum_build_now(&cfg, 1, 10 * 86400000ll, 11 * 86400000ll, 0, err, sizeof err) == 0);
    {
        oct_json d;
        char sp[64];
        CHECK(s.calls == before && jparse(&d, k.last) == 0 && jlen(&d, spath(&d, "topics", sp, sizeof sp)) == 0);
        oct_json_free(&d);
    }

    /* A summary far over its total is handed back once to be written shorter;
     * the shorter answer is the one stored, and the call is counted. */
    add_msg(db, 7, 0, 10, 60 * 3600000, "Shipping Friday.");
    s.long_finals = 1;
    before = s.calls;
    CHECK(ocd_sum_build_now(&cfg, 1, 2 * 86400000ll + 12 * 3600000, 3 * 86400000ll, 0, err, sizeof err) == 0);
    CHECK(s.calls == before + 2 && s.shorten == 1 && k.rewrites == 1);
    {
        /* The shorter answer is the one stored: something was stored, and none
         * of the long answer's details are in it. */
        CHECK(k.last[0] != '\0');
        CHECK(strstr(k.last, LONG_MARK) == NULL);
    }
    /* Written again no shorter: the first answer stands, trimmed to its
     * total, and there is still only the one extra call. */
    add_msg(db, 8, 0, 11, 61 * 3600000, "Noted.");
    s.long_finals = 2;
    before = s.calls;
    s.shorten = 0;
    CHECK(ocd_sum_build_now(&cfg, 1, 2 * 86400000ll + 12 * 3600000, 3 * 86400000ll + 1, 0, err, sizeof err) == 0);
    CHECK(s.calls == before + 2 && s.shorten == 1 && s.long_finals == 0);
    {
        const char *b = strstr(k.last, "\"summary\":");
        int words = 0, in = 0;
        for (const char *q = b ? b : ""; *q; q++) { int sp = *q == ' ' || *q == '\n'; if (!sp && !in) words++; in = !sp; }
        CHECK(words < 200);
    }
    s.long_finals = 0;

    /* An answer that runs away is asked for once more, the same request; a
     * second runaway fails the build. */
    /* Enough words that the stub's nine-word answer is within the total. */
    add_msg(db, 9, 0, 10, 62 * 3600000, "Done with the shipping plan for this week, thanks everyone.");
    s.runaway_finals = 1;
    before = s.calls;
    CHECK(ocd_sum_build_now(&cfg, 1, 2 * 86400000ll + 12 * 3600000, 3 * 86400000ll + 2, 0, err, sizeof err) == 0);
    CHECK(s.calls == before + 2 && s.runaway_finals == 0);
    add_msg(db, 11, 0, 11, 63 * 3600000, "Yes.");
    s.runaway_finals = 2;
    before = s.calls;
    CHECK(ocd_sum_build_now(&cfg, 1, 2 * 86400000ll + 12 * 3600000, 3 * 86400000ll + 3, 0, err, sizeof err) == -1);
    CHECK(s.calls == before + 2 && strstr(err, STUB_RUNAWAY) != NULL);   /* the engine's reason, passed on */
    s.runaway_finals = 0;

    /* A build whose final call fails keeps the chunk notes it made: the next
     * build of the same span starts from them and makes only the final call. */
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);   /* the four hundred in one transaction */
    for (int i = 0; i < 400; i++) {
        /* Each worded differently, so none is folded into another as a repeat. */
        char text[200];
        snprintf(text, sizeof text, "A message about the plan for %c%c day, long enough that four hundred of them "
                 "need notes before a summary can be written.", 'a' + i % 26, 'a' + (i / 26) % 26);
        add_msg(db, 100 + i, 0, 10 + (i & 1), 6 * 86400000ll + i * 3 * MIN, text);
    }
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    s.fail_finals = 1;
    before = s.calls;
    int leaf_before = s.leaf;
    CHECK(ocd_sum_build_now(&cfg, 1, 6 * 86400000ll, 7 * 86400000ll, 0, err, sizeof err) == -1);
    CHECK(strstr(err, STUB_DOWN) != NULL);   /* the engine's reason, passed on */
    int made = s.leaf - leaf_before;
    CHECK(made >= 2);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE kind=0 AND start_ms>=518400000 AND start_ms<604800000;") == made);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE kind=3 AND start_ms=518400000;") == 0);
    before = s.calls;
    CHECK(ocd_sum_build_now(&cfg, 1, 6 * 86400000ll, 7 * 86400000ll, 0, err, sizeof err) == 0);
    CHECK(s.calls == before + 1 && s.leaf == leaf_before + made);
    sqlite3_close(db);
    drop_db(path);
}

/* A span too big for one prompt: notes on every chunk, merged -- at least two
 * into one, fewer notes out than lines in -- level after level until they fit,
 * then one summary from them and the messages they cite. However much there
 * is, it ends. A thread and a message too big for a chunk are merged to one
 * node the same way. */
static void test_recursion(void) {
    char pathb[320];
    const char *path = db_at("recursion.db", pathb, sizeof pathb);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    int64_t id = 100000;
    sqlite3_exec(db, "BEGIN;", NULL, NULL, NULL);   /* the thousand in one transaction */
    for (int i = 0; i < 1000; i++)     /* far more than one prompt holds, or one level of merges */
        add_msg(db, id++, 0, 10 + (i & 1), (int64_t)i * 10000 + 60000,
                "A message about the plan for today, long enough that two hundred of them do not fit one prompt.");
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    stub s = {0};
    s.fat = 1;
    ocd_sum_engine e = { &s, "stub", s_open, s_close, s_run, 0 };
    sink k = { db, 0, "", "", 0 };
    ocd_sum_worker_cfg cfg;
    setup(&cfg, path, &e, &k, 60);
    char err[600] = "";
    CHECK(ocd_sum_build_now(&cfg, 1, 0, 86400000ll, 0, err, sizeof err) == 0);
    CHECK(s.leaf > 60 && s.merge > 4 && s.final == 1 && s.other_system == 0);
    /* Two levels at least: a section built from sections. */
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_inputs i JOIN summary_nodes p ON p.id=i.parent_id "
                          "JOIN summary_nodes c ON c.id=i.child_id WHERE i.child_kind=1 AND p.kind=2 AND c.kind=2;") > 0);
    /* Every merge took two or more. */
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes n WHERE n.kind=2 AND "
                          "(SELECT COUNT(*) FROM summary_inputs i WHERE i.parent_id=n.id) < 2;") == 0);
    /* Every node holds at most the answer room's notes, every merge fewer than
     * its children together; every body is whole JSON. */
    char q[400];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM summary_nodes WHERE kind<>3 AND json_array_length(body,'$.notes')>%d;",
             OCD_SUM_NOTES_ROOM);
    CHECK(count_where(db, q) == 0);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes n WHERE n.kind=2 AND json_array_length(n.body,'$.notes') >= "
                          "(SELECT SUM(json_array_length(c.body,'$.notes')) FROM summary_inputs i JOIN summary_nodes c "
                          "ON c.id=i.child_id WHERE i.parent_id=n.id);") == 0);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE json_valid(body)=0;") == 0);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE kind=3;") == 1);

    /* A thread too big for a chunk: one node for the whole thread. */
    for (int i = 0; i < 6; i++)
        add_msg(db, 1000 + i, i ? 1000 : 0, 10 + (i & 1), 2 * 86400000ll + i * MIN,
                "A longer reply in a busy thread, with a few more words in it.");
    s.leaf = s.merge = 0;
    CHECK(ocd_sum_chunks_now(&cfg, 1, 2 * 86400000ll, 3 * 86400000ll, err, sizeof err) == 0);
    CHECK(s.leaf >= 2 && s.merge >= 1);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE kind=1 AND root_id=1000;") == 1);

    /* A message too big for a chunk: notes on its parts, merged to one. */
    static char big[1200];
    big[0] = '\0';
    while (strlen(big) + 40 < sizeof big) strcat(big, "One sentence of a very long message. ");
    add_msg(db, 2000, 0, 10, 4 * 86400000ll, big);
    s.part = s.merge = 0;
    CHECK(ocd_sum_chunks_now(&cfg, 1, 4 * 86400000ll, 5 * 86400000ll, err, sizeof err) == 0);
    CHECK(s.part >= 4 && s.merge >= 1);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE ikey LIKE 'q:%';") == s.part);
    /* Every part's node is built on the message, so an edit purges them all. */
    sqlite3_exec(db, "UPDATE messages SET edited_at_ms=9 WHERE id=2000;", NULL, NULL, NULL);
    CHECK(ocd_sum_purge(db, 1, 2000, 2000, 4 * 86400000ll) >= s.part + 1);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_nodes WHERE ikey LIKE 'q:%';") == 0);
    sqlite3_close(db);
    drop_db(path);
}

/* --- the queue, and idle work giving way to it -------------------------------------- */

/* A model that is busy until the gate tells it to stop, once; after that it
 * answers at once. While it is busy, someone asks (g_q_arrive, once): what
 * a request arriving mid-answer looks like, on one thread. */
static volatile int g_q_hold, g_q_stopped, g_q_calls;
static void (*g_q_arrive)(void);
static void *q_open(void *ctx, char *err, size_t cap) { (void)err; (void)cap; return ctx; }
static void q_close(void *h) { (void)h; }
static int q_run(void *h, const char *system, const char *user, const char *grammar, int max_out,
                 ocd_sum_gate_fn gate, void *gctx, char **out, ocd_sum_run_stats *st, char *err, size_t cap) {
    (void)h; (void)system; (void)user; (void)max_out;
    __atomic_add_fetch(&g_q_calls, 1, __ATOMIC_ACQ_REL);
    if (st) memset(st, 0, sizeof *st);
    while (__atomic_load_n(&g_q_hold, __ATOMIC_ACQUIRE)) {
        if (gate && gate(gctx)) {
            __atomic_store_n(&g_q_hold, 0, __ATOMIC_RELEASE);
            __atomic_add_fetch(&g_q_stopped, 1, __ATOMIC_ACQ_REL);
            snprintf(err, cap, "stopped");
            return -1;
        }
        /* A model at work, asking its gate between steps: the request arrives,
         * and the next ask must stop it. */
        if (!g_q_arrive) { snprintf(err, cap, "not told to stop"); return -1; }
        void (*arrive)(void) = g_q_arrive;
        g_q_arrive = NULL;
        arrive();
    }
    /* contract: the grammar's rules (GBNF) say which answer is asked for */
    *out = strdup(grammar && strstr(grammar, "note ::=") ? "- [1] decision | plans | They agreed.\n"
                                                         : "Overview: [1] They agreed.\n## Plans\n[1] They agreed.\n");
    return 0;
}
/* A quiet machine whose clock runs fast, so idle work starts at once. */
static int q_cpu(void *c, uint64_t *b, uint64_t *t) { (void)c; static uint64_t n; n += 100; *b = 0; *t = n; return 0; }
static int q_mem(void *c, uint64_t *m) { (void)c; *m = 1u << 20; return 0; }
static int q_net(void *c, uint64_t *n) { (void)c; *n = 0; return 0; }
static uint64_t q_now(void *c) { (void)c; static uint64_t t; t += 20000; return t; }

typedef struct { sqlite3 *db; volatile int answered, answered_ok; } qsink;
static int q_store(void *ctx, const ocd_sum_answer *a, ocd_sum_new *nodes, int n) {
    qsink *k = ctx;
    int rc = n ? ocd_sum_store(k->db, a->channel, a->version, nodes, n) : 0;
    if (a->request_id && rc != 1) {
        char sql[96];
        snprintf(sql, sizeof sql, "DELETE FROM summary_requests WHERE id=%lld;", (long long)a->request_id);
        sqlite3_exec(k->db, sql, NULL, NULL, NULL);
        __atomic_store_n(&k->answered_ok, a->ok && rc == 0, __ATOMIC_RELEASE);
        __atomic_store_n(&k->answered, 1, __ATOMIC_RELEASE);
    }
    return rc;
}
static int q_take(void *ctx, int64_t row) {
    qsink *k = ctx;
    char sql[128];
    snprintf(sql, sizeof sql, "UPDATE summary_requests SET state='running' WHERE id=%lld AND state='queued';",
             (long long)row);
    sqlite3_exec(k->db, sql, NULL, NULL, NULL);
    return sqlite3_changes(k->db) == 1;
}

static int64_t now_ms(void) { return (int64_t)ocs_clock_wall_ms(); }

/* Idle work summarizes what is recent and leaves the old for when someone asks;
 * a request in the queue (summary_requests) stops idle work mid-answer and is
 * made, and the idle work is done after. */
/* The request that arrives while idle work's answer is under way. */
static sqlite3 *g_q_db;
static ocd_sum_worker *g_q_w;
static int64_t g_q_now;
static void q_someone_asks(void) {
    char sql[256];
    snprintf(sql, sizeof sql,
             "INSERT INTO summary_requests (conn_id, req_id, user_id, channel_id, start_ms, end_ms, created_at_ms) "
             "VALUES (5, 9, 10, 1, %lld, %lld, %lld);", (long long)(g_q_now - 86400000), (long long)(g_q_now + 1),
             (long long)g_q_now);
    CHECK(sqlite3_exec(g_q_db, sql, NULL, NULL, NULL) == SQLITE_OK);
    ocd_sum_worker_wake(g_q_w);
}

static void test_queue(void) {
    char pathb[320];
    const char *path = db_at("queue.db", pathb, sizeof pathb);
    drop_db(path);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    int64_t now = now_ms();
    add_msg(db, 1, 0, 10, now - 3600000, "We should ship on Friday.");
    add_msg(db, 2, 0, 11, now - 3600000 + MIN, "Agreed.");
    add_msg(db, 3, 0, 10, now - 30ll * 86400000, "An old note from last month.");
    static ocd_sum_engine eng = { NULL, "queue", q_open, q_close, q_run, 0 };
    eng.ctx = &eng;
    static ocd_sum_probe quiet = { q_cpu, q_mem, q_net, q_now, NULL };
    qsink k = { db, 0, 0 };
    ocd_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.db_path = path;
    cfg.engine = &eng;
    cfg.probe = &quiet;
    cfg.sink.store = q_store;
    cfg.sink.take = q_take;
    cfg.sink.ctx = &k;
    cfg.background = 1;
    __atomic_store_n(&g_q_stopped, 0, __ATOMIC_RELEASE);   /* this test's own counts */
    __atomic_store_n(&g_q_calls, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_q_hold, 1, __ATOMIC_RELEASE);
    char err[256] = "";
    ocd_sum_worker *w = ocd_sum_worker_new(&cfg, err, sizeof err);
    CHECK(w != NULL);
    if (!w) { sqlite3_close(db); return; }
    g_q_db = db; g_q_w = w; g_q_now = now;
    g_q_arrive = q_someone_asks;
    /* Idle work starts on the recent conversation, and the model is busy;
     * someone asks meanwhile -- their request joins the queue, and the
     * worker is told -- and idle work gives way. Steps until the machine
     * has settled enough for idle work to start. */
    for (int i = 0; i < 16 && g_q_calls < 1; i++) ocd_sum_worker_step(w, ocs_clock_mono_ms());
    CHECK(g_q_calls >= 1 && g_q_stopped == 1 && g_q_arrive == NULL);
    /* The request, made next. */
    CHECK(ocd_sum_worker_step(w, ocs_clock_mono_ms()) == 1);
    CHECK(k.answered);
    CHECK(g_q_stopped == 1 && k.answered_ok);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_requests;") == 0);
    /* Then the idle work it gave way to, until there is none left. */
    for (int i = 0; i < 16 && ocd_sum_worker_step(w, ocs_clock_mono_ms()); i++) {}
    ocd_sum_worker_stop(w);
    /* What idle work was doing was made for the request; the old note is left
     * for whoever asks for last month. */
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_inputs i JOIN summary_nodes n ON n.id=i.parent_id "
                          "WHERE n.kind=0 AND i.child_kind=0 AND i.child_id=1;") == 1);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_inputs i JOIN summary_nodes n ON n.id=i.parent_id "
                          "WHERE n.kind=0 AND i.child_kind=0 AND i.child_id=3;") == 0);
    sqlite3_close(db);
    drop_db(path);
}

/* A request outlives the daemon (SUMMARIES.md §5): one left waiting or being
 * made when it stopped waits again at the next start, watched by nobody, and a
 * notice left unseen is still there. The start's requeue, called as the writer
 * calls it when it starts. */
static void test_requeue_at_start(void) {
    char pathb[320];
    const char *path = db_at("requeue.db", pathb, sizeof pathb);
    drop_db(path);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    CHECK(sqlite3_exec(db,
        "INSERT INTO summary_requests (conn_id, req_id, user_id, channel_id, scope, start_ms, end_ms, state, "
        "created_at_ms) VALUES (7, 3, 10, 1, 1, 0, 100, 'running', 1), (8, 4, 11, 1, 4, 0, 100, 'queued', 2);"
        "INSERT INTO summary_notices (user_id, channel_id, scope, start_ms, end_ms, status, body, made_at_ms) "
        "VALUES (10, 1, 1, 0, 100, 0, '{}', 5);", NULL, NULL, NULL) == SQLITE_OK);
    ocd_sum_requeue(db);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_requests;") == 2);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_requests WHERE state='queued' AND conn_id=0 AND req_id=0;") == 2);
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_notices WHERE seen_at_ms IS NULL;") == 1);
    sqlite3_close(db);
    drop_db(path);
}

/* A notice seen more than a day ago is deleted by the storage sweep; one seen
 * within the day, and one never seen however old, stay (SUMMARIES.md §5). */
static void test_notice_prune(void) {
    char pathb[320];
    const char *path = db_at("prune.db", pathb, sizeof pathb);
    drop_db(path);
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(path);
    if (w) ocd_dbwriter_seam_set_pw_mem(w, 2048);   /* a cheap Argon2id for tests */
    CHECK(w != NULL);
    if (!w) return;
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(path, &db) == SQLITE_OK);
    long long now = (long long)OC_TEST_WALL_MS, hour = 3600000ll;
    ocs_clock_hold(OC_TEST_MONO_MS, (uint64_t)now);   /* the sweep's now is the test's */
    char sql[640];
    snprintf(sql, sizeof sql,
             "INSERT INTO summary_notices (id, user_id, channel_id, scope, start_ms, end_ms, status, body, made_at_ms, "
             "seen_at_ms) VALUES (1, 10, 1, 1, 0, 100, 0, '{}', %lld, %lld), (2, 10, 1, 1, 0, 100, 0, '{}', %lld, %lld), "
             "(3, 10, 1, 1, 0, 100, 0, '{}', %lld, NULL);",
             now - 30 * hour, now - 25 * hour, now - 2 * hour, now - 1 * hour, now - 400 * hour);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    ocd_job *j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    CHECK(j != NULL);
    if (j) {
        j->maint_grace_ms = (uint64_t)hour;
        j->maint_batch = 8;
        ocd_dbwriter_submit(w, j);
        ocd_dbres *r = NULL;
        CHECK(ocd_dbwriter_seam_run(w) >= 1 && (r = ocd_dbwriter_next_result(w)) != NULL);
        CHECK(r != NULL);
        if (r) ocd_dbres_free(r);
    }
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_notices WHERE id=1;") == 0);   /* seen 25 h ago */
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_notices WHERE id=2;") == 1);   /* seen 1 h ago */
    CHECK(count_where(db, "SELECT COUNT(*) FROM summary_notices WHERE id=3;") == 1);   /* never seen */
    sqlite3_close(db);
    ocd_dbwriter_stop(w);
    ocs_clock_release();
    drop_db(path);
}

/* A hosted model does not run on this machine, so the load gate does not hold
 * it: on a machine kept busy, a request to a hosted model is still answered. */
static int b_cpu(void *c, uint64_t *b, uint64_t *t) { (void)c; static uint64_t n; n += 100; *b = n; *t = n; return 0; }
/* As the hosted engine: the gate asked once, before the request. */
static int r_run(void *h, const char *system, const char *user, const char *grammar, int max_out,
                 ocd_sum_gate_fn gate, void *gctx, char **out, ocd_sum_run_stats *st, char *err, size_t cap) {
    if (gate && gate(gctx)) { snprintf(err, cap, "stopped"); return -1; }
    return q_run(h, system, user, grammar, max_out, NULL, NULL, out, st, err, cap);
}

static void test_remote_ungated(void) {
    char pathb[320];
    const char *path = db_at("remote.db", pathb, sizeof pathb);
    drop_db(path);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    int64_t now = now_ms();
    add_msg(db, 1, 0, 10, now - 3600000, "We should ship on Friday.");
    static ocd_sum_engine eng = { NULL, "hosted", q_open, q_close, r_run, 1 };
    eng.ctx = &eng;
    static ocd_sum_probe busy = { b_cpu, q_mem, q_net, q_now, NULL };
    qsink k = { db, 0, 0 };
    ocd_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.db_path = path;
    cfg.engine = &eng;
    cfg.probe = &busy;
    cfg.sink.store = q_store;
    cfg.sink.take = q_take;
    cfg.sink.ctx = &k;
    __atomic_store_n(&g_q_hold, 0, __ATOMIC_RELEASE);
    char err[256] = "", sql[256];
    ocd_sum_worker *w = ocd_sum_worker_new(&cfg, err, sizeof err);
    CHECK(w != NULL);
    if (!w) { sqlite3_close(db); return; }
    snprintf(sql, sizeof sql,
             "INSERT INTO summary_requests (conn_id, req_id, user_id, channel_id, start_ms, end_ms, created_at_ms) "
             "VALUES (5, 9, 10, 1, %lld, %lld, %lld);", (long long)(now - 86400000), (long long)(now + 1),
             (long long)now);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
    ocd_sum_worker_wake(w);
    CHECK(ocd_sum_worker_step(w, ocs_clock_mono_ms()) == 1 && k.answered);
    CHECK(k.answered_ok);
    ocd_sum_worker_stop(w);
    sqlite3_close(db);
    drop_db(path);
}

/* Notes on a call's transcript (CALLS.md §8.5): made before anything else the
 * worker has, from the lines as the model reads messages, and handed to the
 * sink one line a note -- or NULL when the model fails, or the worker stops
 * with a transcript still waiting. A sink that takes no notes is refused. */
static int g_cn_fail;
static char *g_cn_prompt;
static int cn_run(void *h, const char *system, const char *user, const char *grammar, int max_out,
                  ocd_sum_gate_fn gate, void *gctx, char **out, ocd_sum_run_stats *st, char *err, size_t cap) {
    (void)h; (void)system; (void)grammar; (void)max_out; (void)gate; (void)gctx;
    if (st) memset(st, 0, sizeof *st);
    free(g_cn_prompt);
    g_cn_prompt = strdup(user);
    if (g_cn_fail) { snprintf(err, cap, "stub failure"); return -1; }
    *out = strdup("- [1] decision | Shipping | They ship on Friday.\n- [2] action | Docs | The notes get written.\n");
    return *out ? 0 : -1;
}
typedef struct { int told; uint64_t call; char notes[512]; int none; } cnsink;
static void cn_notes(void *ctx, const ocd_sum_call *who, const char *notes) {
    cnsink *k = ctx;
    k->told++;
    k->call = who->call_id;
    k->none = notes == NULL;
    snprintf(k->notes, sizeof k->notes, "%s", notes ? notes : "");
}
static int cn_store(void *ctx, const ocd_sum_answer *a, ocd_sum_new *nodes, int n) {
    (void)ctx; (void)a; (void)nodes; (void)n;
    return 0;
}

static void test_call_notes(void) {
    char pathb[320];
    const char *path = db_at("callnotes.db", pathb, sizeof pathb);
    drop_db(path);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    static ocd_sum_engine eng = { NULL, "notes", q_open, q_close, cn_run, 1 };
    eng.ctx = &eng;
    static ocd_sum_probe quiet = { q_cpu, q_mem, q_net, q_now, NULL };
    cnsink k = {0};
    ocd_sum_worker_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.db_path = path;
    cfg.engine = &eng;
    cfg.probe = &quiet;
    cfg.sink.store = cn_store;
    cfg.sink.ctx = &k;
    char err[256] = "";
    ocd_sum_worker *w = ocd_sum_worker_new(&cfg, err, sizeof err);
    CHECK(w != NULL);
    if (!w) { sqlite3_close(db); return; }
    ocd_sum_call who = { 77, 10, 0 };
    const char *lines = "alice: We ship on Friday.\nbob: I will write the notes.\n";
    CHECK(ocd_sum_worker_call_notes(w, &who, lines) == -1);              /* this sink takes none */
    ocd_sum_worker_stop(w);

    cfg.sink.call_notes = cn_notes;
    w = ocd_sum_worker_new(&cfg, err, sizeof err);
    CHECK(w != NULL);
    if (!w) { sqlite3_close(db); return; }
    g_cn_fail = 0;
    CHECK(ocd_sum_worker_call_notes(w, &who, lines) == 0);
    CHECK(ocd_sum_worker_step(w, ocs_clock_mono_ms()) == 1);
    CHECK(k.told == 1 && k.call == 77 && !k.none);
    CHECK(!strcmp(k.notes, "- (decision) Shipping: They ship on Friday.\n- (action) Docs: The notes get written."));
    CHECK(g_cn_prompt && strstr(g_cn_prompt, "alice: We ship on Friday.") && strstr(g_cn_prompt, "bob: I will write the notes."));
    /* The model fails: no notes, and the transcript is still told. */
    g_cn_fail = 1;
    CHECK(ocd_sum_worker_call_notes(w, &who, lines) == 0);
    CHECK(ocd_sum_worker_step(w, ocs_clock_mono_ms()) == 1);
    CHECK(k.told == 2 && k.none);
    /* Stopped with one waiting: told without notes. */
    g_cn_fail = 0;
    CHECK(ocd_sum_worker_call_notes(w, &who, lines) == 0);
    ocd_sum_worker_stop(w);
    CHECK(k.told == 3 && k.none);
    free(g_cn_prompt);
    g_cn_prompt = NULL;
    sqlite3_close(db);
    drop_db(path);
}

/* Integration posts are summarized under the name they sign with; what a client
 * is sent carries the span's count, who posted (most first, an integration as
 * id 0) and the messages the details cite. Call events and deleted messages are
 * neither summarized nor counted. */
static void test_client_body(void) {
    char pathb[320];
    const char *path = db_at("client.db", pathb, sizeof pathb);
    sqlite3 *db = fresh_db(path);
    CHECK(db != NULL);
    if (!db) return;
    add_msg(db, 1, 0, 10, 1000, "Order 55 is in.");
    add_msg(db, 2, 1, 11, 2000, "Thanks.");
    add_msg(db, 3, 0, 10, 3000, "Order 56 cancelled.");
    add_msg(db, 4, 0, 10, 4000, "Order 57 cancelled.");
    add_msg(db, 5, 0, 11, 5000, "a call");
    add_msg(db, 6, 0, 11, 6000, "gone");
    sqlite3_exec(db, "UPDATE messages SET author_name='PartsFisher' WHERE id IN (3,4);"
                     "UPDATE messages SET kind=1 WHERE id=5; UPDATE messages SET deleted_at_ms=1 WHERE id=6;",
                 NULL, NULL, NULL);
    ocd_sum_window w;
    CHECK(ocd_sum_load_window(db, 1, 0, 10000, &w) == 0);
    CHECK(w.n == 4);
    /* contract: data in, data out -- the text as given, as far as it is kept */
    if (w.n == 4) CHECK(!strcmp(w.msgs[2].author, "PartsFisher") && !strcmp(w.msgs[2].text, "Order 56 cancelled."));
    ocd_sum_window_free(&w);
    const char *body =
        "{\"overview\":{\"text\":\"Orders came and went.\",\"refs\":[1]},\"topics\":[{\"title\":\"Orders\","
        "\"text\":\"Two were cancelled.\",\"refs\":[3],\"count\":3,\"people\":[],"
        "\"details\":[{\"text\":\"55 came in\",\"refs\":[1]},{\"text\":\"56 and 57 were cancelled\",\"refs\":[3,4]},"
        "{\"text\":\"again\",\"refs\":[3,6]}]}],\"attention\":[],\"more\":[]}";
    char *cb = ocd_sum_client_body(db, body, 1, 0, 10000);
    CHECK(cb != NULL);
    if (cb) {
        /* Read as JSON: the summary; who posted, most first, the
         * integration as id 0; the count; and the cited messages. */
        oct_json d;
        CHECK(jparse(&d, cb) == 0 && jtok(&d, "summary.overview") >= 0);
        CHECK(jlen(&d, "posters") == 3 &&
              jprim(&d, "posters[0].id", "0") && jis(&d, "posters[0].name", "PartsFisher") &&
              jprim(&d, "posters[1].id", "10") && jis(&d, "posters[1].name", "Ann") &&
              jprim(&d, "posters[2].id", "11") && jis(&d, "posters[2].name", "Bob"));
        CHECK(jprim(&d, "count", "4"));
        CHECK(jis(&d, "sources.1.author", "Ann") && jprim(&d, "sources.1.author_id", "10") &&
              jprim(&d, "sources.1.at", "1000") && jprim(&d, "sources.1.parent", "0") &&
              jis(&d, "sources.1.text", "Order 55 is in."));
        CHECK(jis(&d, "sources.3.author", "PartsFisher") && jprim(&d, "sources.3.author_id", "0") &&
              jprim(&d, "sources.3.at", "3000") && jprim(&d, "sources.3.parent", "0") &&
              jis(&d, "sources.3.text", "Order 56 cancelled."));
        CHECK(jtok(&d, "sources.4") >= 0 && jtok(&d, "sources.6") < 0);   /* cited; deleted: not a source */
        oct_json_free(&d);
    }
    free(cb);
    sqlite3_close(db);
    drop_db(path);
}

/* --- the hosted engine --------------------------------------------------------- */

/* One HTTP exchange on loopback: the request kept, a canned answer sent. */
/* The hosted model's server, as the outgoing-request hook: each request is
 * kept (its head and body, the last one's) and answered with `answer`, or,
 * while a sequence set by fake_api_seq lasts, with the next of `answers`. */
typedef struct {
    const char *answer; char req[16384];
    const char *answers[8]; int n, i, seq;  /* a sequence, how far it has got, and whether it runs */
    int status;                      /* the status sent: 0 for 200 */
    int statuses[8];                 /* one a step of the sequence; 0 for 200 */
    const char *retry_after;         /* a Retry-After header, when set */
    int served;                      /* exchanges answered so far */
} fake_api;

static int fake_api_hook(void *ctx, const ocd_https_req *rq, ocd_https_resp *r, char *err, size_t errcap) {
    (void)err; (void)errcap;
    fake_api *f = ctx;
    size_t hl = strlen(rq->head), bl = rq->body ? rq->body_len : 0;
    if (hl + bl >= sizeof f->req) bl = hl < sizeof f->req ? sizeof f->req - 1 - hl : 0;
    snprintf(f->req, sizeof f->req, "%s", rq->head);
    if (bl) memcpy(f->req + hl, rq->body, bl);
    f->req[hl + bl] = '\0';
    const char *answer = f->answer;
    int status = f->status;
    if (f->seq && f->i < f->n) {
        answer = f->answers[f->i];
        status = f->statuses[f->i];
        if (++f->i == f->n) {          /* the sequence over: its last answer, plainly, from now on */
            f->seq = 0;
            f->answer = answer;
            f->status = 0;
        }
    }
    char head[160] = "Content-Type: application/json\r\n";
    if (f->retry_after) snprintf(head + strlen(head), sizeof head - strlen(head), "Retry-After: %s\r\n", f->retry_after);
    f->served++;
    return ocd_https_resp_set(r, status ? status : 200, head, answer, strlen(answer));
}

/* Answer with `answer` from now on. */
static void fake_api_one(fake_api *f) { f->seq = 0; }
/* Answer the next `n` requests with `answers` in turn. */
static void fake_api_seq(fake_api *f) { f->i = 0; f->seq = 1; }
/* The JSON body of the request the fake API kept, parsed into `d`. */
static int req_json(const fake_api *f, oct_json *d) {
    const char *b = strstr(f->req, "\r\n\r\n");
    return b ? jparse(d, b + 4) : -1;
}
/* Every field of the request is one a standard chat-completions API reads. */
static int only_standard(const oct_json *d) {
    static const char *const STD[] = { "model", "messages", "stream", "temperature", "max_tokens" };
    if (d->n < 1 || d->t[0].type != JSMN_OBJECT) return 0;
    for (int k = 0, i = 1; k < d->t[0].size; k++) {
        char key[64];
        int known = 0;
        if (oct_json_str(d, i, key, sizeof key) != 0) return 0;
        for (size_t j = 0; j < sizeof STD / sizeof *STD; j++) known |= !strcmp(key, STD[j]);
        if (!known) return 0;
        i = oct_json_skip(d, i + 1);   /* past the key's value */
    }
    return 1;
}

#define PLAIN_OK "{\"choices\":[{\"message\":{\"content\":\"OK\"},\"finish_reason\":\"stop\"}]," \
                 "\"usage\":{\"completion_tokens\":1,\"completion_tokens_details\":{\"reasoning_tokens\":0}}}"
#define REASONED "{\"choices\":[{\"message\":{\"content\":\"\"},\"finish_reason\":\"length\"}]," \
                 "\"usage\":{\"completion_tokens\":16,\"completion_tokens_details\":{\"reasoning_tokens\":16}}}"

/* A gate that lets the run start, then says to stop. */
static int g_gate_asked;
static int gate_second(void *ctx) { (void)ctx; return g_gate_asked++ >= 1; }

/* A hosted model that takes the request and never answers (a loopback
 * listener nobody accepts on): the run ends as stopped when its gate says so
 * while it waits, not after the request's ten minutes. */
static void test_cloud_stopped(void) {
    int l = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    socklen_t al = sizeof a;
    CHECK(l >= 0 && bind(l, (struct sockaddr *)&a, sizeof a) == 0 && listen(l, 4) == 0 &&
          getsockname(l, (struct sockaddr *)&a, &al) == 0);
    char url[64], err[300] = "";
    snprintf(url, sizeof url, "http://127.0.0.1:%u/v1/", (unsigned)ntohs(a.sin_port));
    /* Opened over the fake API (its one-line prompt answered), then run
     * against the silent listener. */
    static fake_api f;
    ocd_https_seam_set_hook(fake_api_hook, &f);
    const ocd_sum_engine *e = ocd_sum_cloud_engine(url, "m-1", "");
    f.answer = PLAIN_OK;
    fake_api_one(&f);
    void *h = e->open(e->ctx, err, sizeof err);
    CHECK(h != NULL);
    ocd_https_seam_set_hook(NULL, NULL);
    char *out = NULL;
    ocd_sum_run_stats st;
    g_gate_asked = 0;
    int rc = h ? e->run(h, "sys", "user", NULL, 100, gate_second, NULL, &out, &st, err, sizeof err) : 0;
    CHECK(rc != 0 && st.fail == OCD_SUM_FAIL_STOPPED && !strcmp(err, "stopped") && g_gate_asked >= 2);
    free(out);
    if (h) e->close(h);
    close(l);
}

static void test_cloud(void) {
    static fake_api f;
    const char *url = "https://models.test/v1/";
    ocd_https_seam_set_hook(fake_api_hook, &f);
    const ocd_sum_engine *e = ocd_sum_cloud_engine(url, "m-1", "k-2");
    CHECK(!strcmp(e->version, "m-1"));

    /* Opening asks a one-line prompt. A model that answers it plainly is sent
     * standard fields only, and the second open asks nothing. */
    char err[300] = "";
    f.answer = PLAIN_OK;
    fake_api_one(&f);
    void *h = e->open(e->ctx, err, sizeof err);
    CHECK(h != NULL);
    {
        oct_json d;
        CHECK(req_json(&f, &d) == 0 && jlen(&d, "messages") == 2 && jprim(&d, "max_tokens", "16") && only_standard(&d));
        oct_json_free(&d);
    }
    CHECK(e->open(e->ctx, err, sizeof err) == h);

    /* An answer: its text, tokens and the server's own timings. */
    f.answer = "{\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":\"- [1] a | b\\nc\"},"
               "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":120,\"completion_tokens\":7},"
               "\"timings\":{\"prompt_n\":120,\"prompt_ms\":35.5,\"predicted_n\":7,\"predicted_ms\":410.25}}";
    fake_api_one(&f);
    char *out = NULL;
    ocd_sum_run_stats st;
    int rc = e->run(h, "sys \"q\"", "line one\nline two", "root ::= \"x\"", 300, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == 0);
    CHECK(out && !strcmp(out, "- [1] a | b\nc"));   /* contract: the fake API's answer, data in, data out */
    CHECK(st.prompt_tokens == 120 && st.output_tokens == 7 && st.read_ms == 35 && st.write_ms == 410);
    free(out);
    /* What was sent: the endpoint, the key, both prompts, the answer cap and
     * greedy decoding; nothing a standard API would not read, and no grammar. */
    /* contract: the request line and the bearer header, HTTP's own bytes */
    CHECK(!strncmp(f.req, "POST /v1/chat/completions HTTP/1.1\r\n", 36));
    CHECK(strstr(f.req, "Authorization: Bearer k-2\r\n") != NULL);   /* contract: HTTP header */
    {
        /* The body, read as JSON: the chat-completions fields and no others. */
        oct_json d;
        CHECK(req_json(&f, &d) == 0);
        CHECK(jis(&d, "model", "m-1"));
        CHECK(jlen(&d, "messages") == 2 && jis(&d, "messages[0].role", "system") &&
              jis(&d, "messages[0].content", "sys \"q\"") && jis(&d, "messages[1].role", "user") &&
              jis(&d, "messages[1].content", "line one\nline two"));
        CHECK(jprim(&d, "stream", "false") && jprim(&d, "temperature", "0") && jprim(&d, "max_tokens", "300"));
        CHECK(jlen(&d, "") == 5 && only_standard(&d));   /* model, messages, stream, temperature, max_tokens */
        oct_json_free(&d);
    }

    /* A thinking model's reasoning is dropped; the answer is what follows it. */
    f.answer = "{\"choices\":[{\"message\":{\"content\":\"<think>\\nhmm\\n</think>\\n\\n- [1] a | b\"},"
               "\"finish_reason\":\"stop\"}]}";
    fake_api_one(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 0, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == 0);
    CHECK(out && !strcmp(out, "- [1] a | b"));
    free(out);

    /* An answer that ran out of tokens fails as the local engine's does, its
     * text kept for the log. */
    f.answer = "{\"choices\":[{\"message\":{\"content\":\"- [1] a | b\"},\"finish_reason\":\"length\"}]}";
    fake_api_one(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 5, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == -1 && st.fail == OCD_SUM_FAIL_RUNAWAY);
    CHECK(out && !strcmp(out, "- [1] a | b"));
    {
        oct_json d;
        CHECK(req_json(&f, &d) == 0 && jprim(&d, "max_tokens", "5") && jtok(&d, "grammar") < 0);
        oct_json_free(&d);
    }
    free(out);

    /* A refusal is a reason, not an answer. */
    f.answer = "{\"error\":{\"message\":\"no such model\"}}";
    fake_api_one(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 5, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == -1 && out == NULL && st.fail == OCD_SUM_FAIL_NO_CHOICES);
    e->close(h);

    /* A model that reasons first: the one-line prompt comes back empty with
     * reasoning tokens in the usage. The fields for turning that off are tried
     * in turn, and the first the server honours is sent with every request. */
    e = ocd_sum_cloud_engine(url, "m-2", "");
    f.answers[0] = REASONED;   /* standard fields */
    f.answers[1] = REASONED;   /* reasoning_effort: ignored */
    f.answers[2] = PLAIN_OK;   /* reasoning: {enabled: false}: honoured */
    f.n = 3;
    fake_api_seq(&f);
    h = e->open(e->ctx, err, sizeof err);
    CHECK(h != NULL);
    {
        oct_json d;   /* the second field tried, honoured */
        CHECK(req_json(&f, &d) == 0 && jprim(&d, "reasoning.enabled", "false") && jtok(&d, "reasoning_effort") < 0);
        oct_json_free(&d);
    }
    f.answer = "{\"choices\":[{\"message\":{\"content\":\"- [1] a | b\"},\"finish_reason\":\"stop\"}]}";
    fake_api_one(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == 0 && out && !strcmp(out, "- [1] a | b"));
    {
        oct_json d;   /* and carried by every request from then on */
        CHECK(req_json(&f, &d) == 0 && jprim(&d, "max_tokens", "40") && jprim(&d, "reasoning.enabled", "false"));
        oct_json_free(&d);
    }
    free(out);
    e->close(h);

    /* One that reasons only on a prompt worth it: the open's line passes, the
     * first real request shows reasoning tokens, and is asked again with each
     * field until one is honoured; that answer is the call's. */
    e = ocd_sum_cloud_engine(url, "m-2b", "");
    f.answer = PLAIN_OK;
    fake_api_one(&f);
    h = e->open(e->ctx, err, sizeof err);
    CHECK(h != NULL);
    f.answers[0] = "{\"choices\":[{\"message\":{\"content\":\"\"},\"finish_reason\":\"length\"}],"
                   "\"usage\":{\"completion_tokens\":40,\"completion_tokens_details\":{\"reasoning_tokens\":40}}}";
    f.answers[1] = "{\"choices\":[{\"message\":{\"content\":\"- [1] a | b\"},\"finish_reason\":\"stop\"}],"
                   "\"usage\":{\"completion_tokens\":6,\"completion_tokens_details\":{\"reasoning_tokens\":0}}}";
    f.n = 2;
    fake_api_seq(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == 0 && out && !strcmp(out, "- [1] a | b"));
    CHECK(st.output_tokens == 6);
    {
        oct_json d;
        CHECK(req_json(&f, &d) == 0 && jprim(&d, "max_tokens", "40") && jis(&d, "reasoning_effort", "none"));
        oct_json_free(&d);
    }
    free(out);
    f.answer = "{\"choices\":[{\"message\":{\"content\":\"- [2] c | d\"},\"finish_reason\":\"stop\"}]}";
    fake_api_one(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    {
        oct_json d;
        CHECK(rc == 0 && req_json(&f, &d) == 0 && jis(&d, "reasoning_effort", "none"));
        oct_json_free(&d);
    }
    free(out);
    e->close(h);

    /* One that cannot be told not to: the open fails with that as the reason. */
    e = ocd_sum_cloud_engine(url, "m-3", "");
    for (int i = 0; i < 4; i++) f.answers[i] = REASONED;
    f.n = 4;
    fake_api_seq(&f);
    h = e->open(e->ctx, err, sizeof err);
    CHECK(h == NULL && ocd_sum_cloud_open_fail(e) == OCD_SUM_FAIL_REASONS && err[0]);

    /* A server that asks for a pause: the same request is sent again after
     * the wait it names, and the retry is counted. */
    e = ocd_sum_cloud_engine(url, "m-5", "");
    f.answer = PLAIN_OK;
    f.status = 0;
    fake_api_one(&f);
    h = e->open(e->ctx, err, sizeof err);
    CHECK(h != NULL);
    f.answers[0] = "{\"error\":{\"message\":\"slow down\"}}";
    f.statuses[0] = 429;
    f.answers[1] = "{\"choices\":[{\"message\":{\"content\":\"- [1] a | b\"},\"finish_reason\":\"stop\"}]}";
    f.statuses[1] = 0;
    f.n = 2;
    /* A second's pause, on the held clock: passed by moving it. */
    f.retry_after = "1";
    f.served = 0;
    fake_api_seq(&f);
    out = NULL;
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    uint64_t t0 = ocs_clock_mono_ms();
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == 0 && out && !strcmp(out, "- [1] a | b"));
    CHECK(st.retries == 1 && st.wait_ms == 1000 && f.served == 2);
    CHECK(ocs_clock_mono_ms() - t0 == 1000);                   /* the wait named was waited */
    free(out);
    /* A 503 the same way. */
    f.statuses[0] = 503;
    f.served = 0;
    fake_api_seq(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == 0 && st.retries == 1 && f.served == 2);
    ocs_clock_release();
    free(out);
    /* Still refused after every retry: the server's answer is the error, and
     * the request was sent six times in all. */
    for (int i = 0; i < 6; i++) { f.answers[i] = "{\"error\":{\"message\":\"slow down\"}}"; f.statuses[i] = 429; }
    f.n = 6;
    f.retry_after = "0";
    f.served = 0;
    fake_api_seq(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == -1 && st.fail == OCD_SUM_FAIL_STATUS && st.status == 429);
    CHECK(st.retries == 5 && f.served == 6);
    /* A 400 is not tried again. */
    f.answers[0] = "{\"error\":{\"message\":\"bad request\"}}";
    f.statuses[0] = 400;
    f.n = 1;
    f.served = 0;
    fake_api_seq(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == -1 && st.fail == OCD_SUM_FAIL_STATUS && st.status == 400 && st.retries == 0 && f.served == 1);
    f.retry_after = NULL;
    e->close(h);

    /* An answer with no text is a failure, not an empty summary. */
    e = ocd_sum_cloud_engine(url, "m-4", "");
    f.answer = PLAIN_OK;
    fake_api_one(&f);
    h = e->open(e->ctx, err, sizeof err);
    f.answer = "{\"choices\":[{\"message\":{\"content\":\"\"},\"finish_reason\":\"stop\"}]}";
    fake_api_one(&f);
    out = NULL;
    rc = e->run(h, "s", "u", NULL, 40, NULL, NULL, &out, &st, err, sizeof err);
    CHECK(rc == -1 && st.fail == OCD_SUM_FAIL_NO_TEXT);
    free(out);
    e->close(h);
    ocd_https_seam_set_hook(NULL, NULL);
}

int run_summary_tests(void) {
    CHECK(oc_test_mkdtemp("summary", g_dir, sizeof g_dir) == 0);
    test_cut();
    test_parse();
    test_split();
    test_model_fetch();
    test_model_fetch_harness();
    test_store();
    test_gate();
    test_build();
    test_recursion();
    test_queue();
    test_remote_ungated();
    test_requeue_at_start();
    test_notice_prune();
    test_client_body();
    test_call_notes();
    test_cloud();
    test_cloud_stopped();
    oc_test_rmtree(g_dir);
    return failures;
}
