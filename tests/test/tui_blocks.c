/* The terminal client's blocks (libs/octui/src/ocui/blocks.h): a message's
 * blocks as their text form, and what can be acted on as choices -- each
 * button pressed, an overflow's options, a select's menu, a checkbox toggled,
 * a radio button chosen, a picker or an input typed at a prompt -- with the
 * typed value checked and put as the app reads it. */
#include "check.h"
#include "ocui/blocks.h"

#include <stdlib.h>
#include <string.h>

static const char MSG[] =
    "[{\"type\":\"header\",\"text\":{\"type\":\"plain_text\",\"text\":\"Standup\"}},"
    "{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Ready?\"},\"accessory\":{\"type\":\"button\",\"action_id\":\"go\","
      "\"text\":{\"type\":\"plain_text\",\"text\":\"Approve\"}}},"
    "{\"type\":\"actions\",\"elements\":["
      "{\"type\":\"button\",\"action_id\":\"doc\",\"url\":\"https://example.com\",\"text\":{\"type\":\"plain_text\",\"text\":\"Docs\"}},"
      "{\"type\":\"static_select\",\"action_id\":\"team\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Team\"},\"options\":["
        "{\"text\":{\"type\":\"plain_text\",\"text\":\"Web\"},\"value\":\"w\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"Core\"},\"value\":\"c\"}]},"
      "{\"type\":\"overflow\",\"action_id\":\"more\",\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Edit\"},\"value\":\"e\"},"
        "{\"text\":{\"type\":\"plain_text\",\"text\":\"Delete\"},\"value\":\"d\"}]},"
      "{\"type\":\"datepicker\",\"action_id\":\"day\",\"initial_date\":\"2026-12-18\"},"
      "{\"type\":\"users_select\",\"action_id\":\"who\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Owner\"}}]},"
    "{\"type\":\"section\",\"text\":{\"type\":\"plain_text\",\"text\":\"Which?\"},\"accessory\":{\"type\":\"checkboxes\",\"action_id\":\"which\",\"options\":["
      "{\"text\":{\"type\":\"plain_text\",\"text\":\"Tests\"},\"value\":\"t\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"Docs\"},\"value\":\"d\"}],"
      "\"initial_options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Tests\"},\"value\":\"t\"}]}},"
    "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Size\"},\"element\":{\"type\":\"radio_buttons\",\"action_id\":\"size\",\"options\":["
      "{\"text\":{\"type\":\"plain_text\",\"text\":\"S\"},\"value\":\"s\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"L\"},\"value\":\"l\"}]}},"
    "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Note\"},\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"note\",\"max_length\":5}}]";

/* A person's values: block 2's select chose Core. */
static const char *vals(void *ctx, size_t block, int el) {
    (void)ctx;
    return block == 2 && el == 1 ? "c" : NULL;
}

static void test_text(void) {
    char *t = ocui_blocks_text(MSG);
    CHECK(t && !strcmp(t, "Standup\nReady?\n[Approve]\n[Docs] [Team v] [...] [date: 2026-12-18] [Owner v]\nWhich?\n[x] Tests\n[ ] Docs\n"
                         "Size: \n( ) S\n( ) L\nNote: []"));
    if (t && strcmp(t, "Standup\nReady?\n[Approve]\n[Docs] [Team v] [...] [date: 2026-12-18] [Owner v]\nWhich?\n[x] Tests\n[ ] Docs\n"
                       "Size: \n( ) S\n( ) L\nNote: []")) fprintf(stderr, "  got [%s]\n", t);
    free(t);
    /* None to show: the message's own text. */
    CHECK(ocui_blocks_text(NULL) == NULL && ocui_blocks_text("") == NULL && ocui_blocks_text("[]") == NULL && ocui_blocks_text("not json") == NULL);
    /* A block this client does not know: its words. */
    t = ocui_blocks_text("[{\"type\":\"slideshow\",\"text\":{\"type\":\"plain_text\",\"text\":\"Slides\"}}]");
    CHECK(t && !strcmp(t, "Slides"));
    free(t);
}

static void test_choices(void) {
    oct_bk_doc d; char err[160];
    CHECK(oct_blocks_parse(MSG, strlen(MSG), OCT_BK_SURFACE_MESSAGE, 1, &d, err, sizeof err) == 0);
    ocui_bk_choice c[32];
    int n = ocui_blocks_choices(&d, vals, NULL, 0, c, 32);
    static const struct { size_t b; int el, opt; uint8_t kind; const char *label; } W[] = {
        { 1, -1, -1, OCUI_BK_PRESS,  "Approve" },
        { 2,  0, -1, OCUI_BK_LINK,   "Docs (opens a link)" },
        { 2,  1, -1, OCUI_BK_PICK,   "Team: Core" },
        { 2,  2,  0, OCUI_BK_PRESS,  "\xE2\x8B\xAF Edit" },
        { 2,  2,  1, OCUI_BK_PRESS,  "\xE2\x8B\xAF Delete" },
        { 2,  3, -1, OCUI_BK_PROMPT, "Date: 2026-12-18" },
        { 2,  4, -1, OCUI_BK_PROMPT, "Owner: (empty)" },
        { 3, -1,  0, OCUI_BK_TOGGLE, "Which?: [x] Tests" },
        { 3, -1,  1, OCUI_BK_TOGGLE, "Which?: [ ] Docs" },
        { 4,  0,  0, OCUI_BK_CHOOSE, "Size: ( ) S" },
        { 4,  0,  1, OCUI_BK_CHOOSE, "Size: ( ) L" },
        { 5,  0, -1, OCUI_BK_PROMPT, "Note: (empty)" },
    };
    CHECK(n == (int)(sizeof W / sizeof W[0]));
    for (int i = 0; i < n && i < (int)(sizeof W / sizeof W[0]); i++) {
        int ok = c[i].block == W[i].b && c[i].el == W[i].el && c[i].opt == W[i].opt && c[i].kind == W[i].kind && !strcmp(c[i].label, W[i].label);
        CHECK(ok);
        if (!ok) fprintf(stderr, "  choice %d: %zu %d %d %u [%s]\n", i, c[i].block, c[i].el, c[i].opt, (unsigned)c[i].kind, c[i].label);
    }
    /* At most `cap`. */
    CHECK(ocui_blocks_choices(&d, NULL, NULL, 0, c, 3) == 3);

    /* The select's menu; picking one is that value. */
    const oct_bk_el *team = &d.b[2].els[1];
    char rows[8][160];
    CHECK(ocui_blocks_options(team, "c", rows, 8) == 2 && !strcmp(rows[0], "( ) Web") && !strcmp(rows[1], "(*) Core"));
    char *v = oct_blocks_toggle(team, "c", 0);
    CHECK(v && !strcmp(v, "w"));
    free(v);
    /* Checkboxes: taken away, added, in the options' order. */
    const oct_bk_el *which = d.b[3].accessory;
    v = oct_blocks_toggle(which, NULL, 1);
    CHECK(v && !strcmp(v, "t\nd"));
    char *v2 = oct_blocks_toggle(which, v, 0);
    CHECK(v2 && !strcmp(v2, "d"));
    free(v); free(v2);

    /* Prompts: what each asks, and the typed value checked. */
    const oct_bk_el *day = &d.b[2].els[3], *note = &d.b[5].els[0];
    CHECK(!strcmp(oct_blocks_prompt(day), "Date (YYYY-MM-DD)") && !strcmp(oct_blocks_prompt(note), "Text") &&
          !strcmp(oct_blocks_prompt(&d.b[2].els[4]), "Person's name"));
    char out[64], why[96];
    CHECK(oct_blocks_answer(day, " 2027-02-28 ", 0, out, sizeof out, why, sizeof why) == 0 && !strcmp(out, "2027-02-28"));
    CHECK(oct_blocks_answer(day, "2027-02-29", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "a date is written YYYY-MM-DD"));
    CHECK(oct_blocks_answer(day, "18/12/2026", 0, out, sizeof out, why, sizeof why) == -1);
    CHECK(oct_blocks_answer(note, "hello", 0, out, sizeof out, why, sizeof why) == 0 && !strcmp(out, "hello"));
    CHECK(oct_blocks_answer(note, "hello!", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "at most 5 characters"));
    oct_blocks_free(&d);
}

/* The typed kinds on their own: time, date and time in the reader's zone, numbers, email, addresses. */
static void test_answers(void) {
    static const char js[] = "[{\"type\":\"actions\",\"elements\":["
        "{\"type\":\"timepicker\",\"action_id\":\"t\"},{\"type\":\"datetimepicker\",\"action_id\":\"dt\"}]},"
        "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"N\"},\"element\":{\"type\":\"number_input\",\"action_id\":\"n\",\"is_decimal_allowed\":false,\"min_value\":\"1\",\"max_value\":\"10\"}},"
        "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"E\"},\"element\":{\"type\":\"email_text_input\",\"action_id\":\"e\"}},"
        "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"U\"},\"element\":{\"type\":\"url_text_input\",\"action_id\":\"u\"}}]";
    oct_bk_doc d; char err[160], out[64], why[96];
    CHECK(oct_blocks_parse(js, strlen(js), OCT_BK_SURFACE_MODAL, 1, &d, err, sizeof err) == 0);
    if (d.n != 4) { oct_blocks_free(&d); return; }
    const oct_bk_el *t = &d.b[0].els[0], *dt = &d.b[0].els[1], *n = &d.b[1].els[0], *e = &d.b[2].els[0], *u = &d.b[3].els[0];
    CHECK(oct_blocks_answer(t, "09:30", 0, out, sizeof out, why, sizeof why) == 0 && !strcmp(out, "09:30"));
    CHECK(oct_blocks_answer(t, "24:00", 0, out, sizeof out, why, sizeof why) == -1);
    /* 2027-01-15 09:00 at UTC+1 is 08:00 UTC. */
    CHECK(oct_blocks_answer(dt, "2027-01-15 09:00", 60, out, sizeof out, why, sizeof why) == 0 && !strcmp(out, "1800000000"));
    CHECK(oct_blocks_answer(dt, "2027-01-15", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "a date and time is written YYYY-MM-DD HH:MM"));
    CHECK(oct_blocks_answer(n, "4", 0, out, sizeof out, why, sizeof why) == 0 && !strcmp(out, "4"));
    CHECK(oct_blocks_answer(n, "2.5", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "a whole number"));
    CHECK(oct_blocks_answer(n, "11", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "at most 10"));
    CHECK(oct_blocks_answer(n, "0", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "at least 1"));
    CHECK(oct_blocks_answer(n, "four", 0, out, sizeof out, why, sizeof why) == -1);
    CHECK(oct_blocks_answer(e, "ada@example.com", 0, out, sizeof out, why, sizeof why) == 0);
    CHECK(oct_blocks_answer(e, "ada", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "an email address, like ada@example.com"));
    CHECK(oct_blocks_answer(u, "https://example.com/a", 0, out, sizeof out, why, sizeof why) == 0);
    CHECK(oct_blocks_answer(u, "example.com", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "an address starting https://"));
    /* A file input takes files already shared, by id. */
    oct_bk_el f; memset(&f, 0, sizeof f); f.type = OCT_EL_FILE_INPUT; f.max_files = 2;
    CHECK(oct_blocks_answer(&f, "F12, F7", 0, out, sizeof out, why, sizeof why) == 0 && !strcmp(out, "F12\nF7"));
    CHECK(oct_blocks_answer(&f, "F1,F2,F3", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "at most 2 files"));
    CHECK(oct_blocks_answer(&f, "report.pdf", 0, out, sizeof out, why, sizeof why) == -1 && !strcmp(why, "a file's id is F and its number"));
    oct_blocks_free(&d);
}

/* What the person sets is kept by its place until its view goes; a view reads
 * as its errors, then its text form, a line each. */
static void test_values_and_views(void) {
    uint64_t msg = 42, view = 7 | (1ull << 63);
    CHECK(ocui_blocks_value(&msg, 0, -1) == NULL);
    ocui_blocks_value_set(msg, 0, -1, "w");
    ocui_blocks_value_set(view, 1, 0, "hi");
    ocui_blocks_value_set(view, 1, 0, "hello");
    CHECK(!strcmp(ocui_blocks_value(&msg, 0, -1), "w") && !strcmp(ocui_blocks_value(&view, 1, 0), "hello") &&
          ocui_blocks_value(&view, 1, -1) == NULL && ocui_blocks_value(NULL, 1, 0) == NULL);
    ocui_blocks_values_drop(view);
    CHECK(ocui_blocks_value(&view, 1, 0) == NULL && ocui_blocks_value(&msg, 0, -1) != NULL);
    ocui_blocks_values_drop(msg);
    /* The choices see the value set, not the initial one. */
    static const char js[] = "[{\"type\":\"actions\",\"elements\":[{\"type\":\"static_select\",\"action_id\":\"s\","
        "\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Team\"},\"options\":["
        "{\"text\":{\"type\":\"plain_text\",\"text\":\"Web\"},\"value\":\"w\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"Core\"},\"value\":\"c\"}]}]}]";
    oct_bk_doc d; char err[160];
    CHECK(oct_blocks_parse(js, strlen(js), OCT_BK_SURFACE_MESSAGE, 1, &d, err, sizeof err) == 0);
    ocui_blocks_value_set(msg, 0, 0, "c");
    ocui_bk_choice ch[4];
    CHECK(ocui_blocks_choices(&d, ocui_blocks_value, &msg, 0, ch, 4) == 1 && strstr(ch[0].label, "Core"));
    ocui_blocks_values_drop(msg);
    oct_blocks_free(&d);

    static const char vj[] = "{\"type\":\"modal\",\"title\":{\"type\":\"plain_text\",\"text\":\"Note\"},"
        "\"submit\":{\"type\":\"plain_text\",\"text\":\"Save\"},\"blocks\":["
        "{\"type\":\"section\",\"text\":{\"type\":\"plain_text\",\"text\":\"First line\\nSecond line\"}},"
        "{\"type\":\"input\",\"block_id\":\"n\",\"label\":{\"type\":\"plain_text\",\"text\":\"Note\"},"
        "\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"t\"}}]}";
    oct_bk_view v;
    CHECK(oct_blocks_view_parse(vj, strlen(vj), 1, &v, err, sizeof err) == 0);
    char lines[8][160];
    int n = ocui_blocks_view_lines(&v, "{\"n\":\"Say more\"}", lines, 8);
    CHECK(n >= 3 && !strcmp(lines[0], "! Note: Say more") && !strcmp(lines[1], "First line") && !strcmp(lines[2], "Second line"));
    CHECK(ocui_blocks_view_lines(&v, NULL, lines, 8) == n - 1 && ocui_blocks_view_lines(&v, NULL, lines, 1) == 1);
    oct_blocks_view_free(&v);
}

/* An external select (APPS.md §7.4): a search at a prompt until its app's
 * options come; then those are its menu, and the one picked is its value. */
static void test_external(void) {
    static const char EXT[] = "[{\"type\":\"actions\",\"elements\":["
        "{\"type\":\"external_select\",\"action_id\":\"fruit\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Fruit\"}},"
        "{\"type\":\"multi_external_select\",\"action_id\":\"fruits\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Fruits\"}}]}]";
    oct_bk_doc d; char err[160];
    CHECK(oct_blocks_parse(EXT, strlen(EXT), OCT_BK_SURFACE_MESSAGE, 1, &d, err, sizeof err) == 0);
    ocui_bk_choice c[8];
    int n = ocui_blocks_choices(&d, NULL, NULL, 0, c, 8);
    CHECK(n == 2 && c[0].kind == OCUI_BK_PROMPT && !strcmp(c[0].label, "Fruit: (empty)") && c[1].kind == OCUI_BK_PROMPT);
    static const char OPTS[] = "{\"option_groups\":["
        "{\"label\":{\"type\":\"plain_text\",\"text\":\"Tree\"},\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Apple\"},\"value\":\"apple\"}]},"
        "{\"label\":{\"type\":\"plain_text\",\"text\":\"Vine\"},\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Grape\"},\"value\":\"grape\"}]}]}";
    oct_bk_el got;
    CHECK(oct_blocks_options_parse(OPTS, strlen(OPTS), 0, &got, err, sizeof err) == 0 && got.n_opts == 2);
    char rows[8][160];
    CHECK(ocui_blocks_options(&got, NULL, rows, 8) == 2 && !strcmp(rows[0], "( ) Apple") && !strcmp(rows[1], "( ) Grape"));
    char *v = oct_blocks_toggle(&got, NULL, 1);
    CHECK(v && !strcmp(v, "grape"));
    CHECK(ocui_blocks_options(&got, v, rows, 8) == 2 && !strcmp(rows[1], "(*) Grape"));
    free(v);
    /* The multi one: each picked is added. */
    got.multi = 1;
    v = oct_blocks_toggle(&got, "apple", 1);
    CHECK(v && !strcmp(v, "apple\ngrape"));
    free(v);
    oct_blocks_el_free(&got);
    oct_blocks_free(&d);
}

/* The newer blocks (APPS.md §7.1): a card's buttons inside a carousel, by
 * their count there; feedback buttons as two presses; an icon button only
 * for the people it names; a rich text input at a prompt; and their text. */
static void test_newer(void) {
    static const char MSG[] = "[{\"type\":\"carousel\",\"elements\":["
        "{\"type\":\"card\",\"title\":{\"type\":\"plain_text\",\"text\":\"One\"},\"actions\":[{\"type\":\"button\",\"action_id\":\"a\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open one\"}}]},"
        "{\"type\":\"card\",\"title\":{\"type\":\"plain_text\",\"text\":\"Two\"},\"actions\":[{\"type\":\"button\",\"action_id\":\"b\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open two\"}}]}]},"
        "{\"type\":\"context_actions\",\"elements\":["
        "{\"type\":\"feedback_buttons\",\"action_id\":\"f\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Good\"},\"value\":\"up\"},"
        " \"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Bad\"},\"value\":\"down\"}},"
        "{\"type\":\"icon_button\",\"action_id\":\"d\",\"icon\":\"trash\",\"text\":{\"type\":\"plain_text\",\"text\":\"Delete\"},\"visible_to_user_ids\":[\"U7\"]}]}]";
    oct_bk_doc d; char err[160];
    CHECK(oct_blocks_parse(MSG, strlen(MSG), OCT_BK_SURFACE_MESSAGE, 1, &d, err, sizeof err) == 0);
    ocui_bk_choice c[8];
    /* For U7: both cards' buttons, the two feedback presses, Delete. */
    int n = ocui_blocks_choices(&d, NULL, NULL, 7, c, 8);
    CHECK(n == 5);
    if (n == 5) {
        CHECK(c[0].block == 0 && c[0].el == 0 && c[0].kind == OCUI_BK_PRESS && !strcmp(c[0].label, "Open one"));
        CHECK(c[1].block == 0 && c[1].el == 1 && !strcmp(c[1].label, "Open two"));
        CHECK(c[2].block == 1 && c[2].el == 0 && c[2].opt == 0 && c[2].kind == OCUI_BK_PRESS && !strcmp(c[2].label, "\xF0\x9F\x91\x8D Good"));
        CHECK(c[3].opt == 1 && !strcmp(c[3].label, "\xF0\x9F\x91\x8E Bad"));
        CHECK(c[4].block == 1 && c[4].el == 1 && !strcmp(c[4].label, "Delete"));
        const oct_bk_el *e = oct_blocks_el_at(&d, c[1].block, c[1].el, NULL);
        CHECK(e && !strcmp(e->action_id, "b"));
    }
    /* For anyone else: no Delete. */
    n = ocui_blocks_choices(&d, NULL, NULL, 8, c, 8);
    CHECK(n == 4 && strcmp(c[3].label, "Delete") != 0);
    char *t = ocui_blocks_text(MSG);
    CHECK(t && !strcmp(t, "One\n[Open one]\nTwo\n[Open two]\n[+ Good] [- Bad] [Delete]"));
    if (t && strcmp(t, "One\n[Open one]\nTwo\n[Open two]\n[+ Good] [- Bad] [Delete]")) fprintf(stderr, "  got [%s]\n", t);
    free(t);
    oct_blocks_free(&d);
    /* A rich text input in a modal: typed at a prompt, its spaces kept. */
    static const char FORM[] = "[{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Notes\"},"
        "\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"n\"}}]";
    CHECK(oct_blocks_parse(FORM, strlen(FORM), OCT_BK_SURFACE_MODAL, 1, &d, err, sizeof err) == 0);
    n = ocui_blocks_choices(&d, NULL, NULL, 7, c, 8);
    CHECK(n == 1 && c[0].kind == OCUI_BK_PROMPT && !strcmp(c[0].label, "Notes: (empty)"));
    CHECK(ocui_blocks_has_input(&d));
    char out[200], why[200];
    CHECK(oct_blocks_answer(&d.b[0].els[0], "  two  spaces ", 0, out, sizeof out, why, sizeof why) == 0 && !strcmp(out, "  two  spaces "));
    oct_blocks_free(&d);
}

int run_tui_blocks_tests(void) {
    test_external();
    test_text();
    test_choices();
    test_answers();
    test_values_and_views();
    test_newer();
    return failures;
}
