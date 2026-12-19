/* Block Kit's one reader (libs/octext/src/oct/blocks.c, docs/details/APPS.md
 * §7): what the daemon accepts and refuses, with the place named; what a
 * client keeps of a block it does not know; each block's text form; and the
 * elements a person can act on, in order. */

#include "oct/blocks.h"
#include "check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int parse(const char *js, int strict, oct_bk_doc *d, char *err, size_t cap) {
    return oct_blocks_parse(js, strlen(js), OCT_BK_SURFACE_MESSAGE, strict, d, err, cap);
}

/* The text form of `js`, read strictly, compared whole. */
static int text_is(const char *js, const char *want) {
    oct_bk_doc d;
    char err[300];
    if (parse(js, 1, &d, err, sizeof err) != 0) { fprintf(stderr, "  refused: %s\n", err); return 0; }
    char *t = oct_blocks_text(&d);
    int ok = t && !strcmp(t, want);
    if (!ok) fprintf(stderr, "  text form: [%s]\n  wanted:    [%s]\n", t ? t : "(null)", want);
    free(t);
    oct_blocks_free(&d);
    return ok;
}

/* Refused, saying `want` somewhere in the message. */
static int refused(const char *js, const char *want) {
    oct_bk_doc d;
    char err[300] = "";
    int rc = parse(js, 1, &d, err, sizeof err);
    if (rc == 0) { oct_blocks_free(&d); fprintf(stderr, "  accepted: %s\n", js); return 0; }
    if (!strstr(err, want)) { fprintf(stderr, "  said [%s], wanted [%s]\n", err, want); return 0; }
    return 1;
}

/* Every block of the published set, and its text form. */
static void test_text_forms(void) {
    CHECK(text_is("[{\"type\":\"header\",\"text\":{\"type\":\"plain_text\",\"text\":\"Daily standup\"}}]", "Daily standup\n"));
    CHECK(text_is("[{\"type\":\"divider\"}]", "----\n"));
    CHECK(text_is("[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"*Ship* it?\"},"
                  "\"fields\":[{\"type\":\"plain_text\",\"text\":\"Owner: Dana\"},{\"type\":\"mrkdwn\",\"text\":\"Due: Friday\"}],"
                  "\"accessory\":{\"type\":\"button\",\"action_id\":\"go\",\"text\":{\"type\":\"plain_text\",\"text\":\"Approve\"},\"style\":\"primary\"}}]",
                  "*Ship* it?\nOwner: Dana\nDue: Friday\n[Approve]\n"));
    CHECK(text_is("[{\"type\":\"context\",\"elements\":[{\"type\":\"mrkdwn\",\"text\":\"by Dana\"},"
                  "{\"type\":\"image\",\"image_url\":\"https://x.example/a.png\",\"alt_text\":\"avatar\"}]}]",
                  "by Dana | [image: avatar]\n"));
    CHECK(text_is("[{\"type\":\"actions\",\"elements\":["
                  "{\"type\":\"button\",\"action_id\":\"a\",\"text\":{\"type\":\"plain_text\",\"text\":\"Yes\"}},"
                  "{\"type\":\"static_select\",\"action_id\":\"b\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Pick one\"},"
                  " \"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Red\"},\"value\":\"r\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"Blue\"},\"value\":\"b\"}]},"
                  "{\"type\":\"static_select\",\"action_id\":\"c\",\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Red\"},\"value\":\"r\"}],"
                  " \"initial_option\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Red\"},\"value\":\"r\"}},"
                  "{\"type\":\"overflow\",\"action_id\":\"d\",\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Edit\"},\"value\":\"e\"}]},"
                  "{\"type\":\"datepicker\",\"action_id\":\"e\",\"initial_date\":\"2026-12-18\"},"
                  "{\"type\":\"timepicker\",\"action_id\":\"f\",\"initial_time\":\"09:30\"},"
                  "{\"type\":\"users_select\",\"action_id\":\"g\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"Who\"}}]}]",
                  "[Yes] [Pick one v] [Red v] [...] [date: 2026-12-18] [time: 09:30] [Who v]\n"));
    CHECK(text_is("[{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Topping\"},\"optional\":true,"
                  "\"element\":{\"type\":\"checkboxes\",\"action_id\":\"t\",\"options\":["
                  "{\"text\":{\"type\":\"plain_text\",\"text\":\"Cheese\"},\"value\":\"c\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"Olives\"},\"value\":\"o\"}],"
                  "\"initial_options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Olives\"},\"value\":\"o\"}]},"
                  "\"hint\":{\"type\":\"plain_text\",\"text\":\"Any you like.\"}}]",
                  "Topping (optional): \n[ ] Cheese\n[x] Olives\nAny you like.\n"));
    CHECK(text_is("[{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Size\"},\"element\":{\"type\":\"radio_buttons\",\"action_id\":\"s\","
                  "\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Small\"},\"value\":\"s\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"Large\"},\"value\":\"l\"}],"
                  "\"initial_option\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Large\"},\"value\":\"l\"}}}]",
                  "Size: \n( ) Small\n(*) Large\n"));
    CHECK(text_is("[{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Email\"},\"element\":{\"type\":\"email_text_input\",\"action_id\":\"m\","
                  "\"placeholder\":{\"type\":\"plain_text\",\"text\":\"you@example.com\"}}},"
                  "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Count\"},\"element\":{\"type\":\"number_input\",\"action_id\":\"n\","
                  "\"is_decimal_allowed\":false,\"min_value\":\"1\",\"initial_value\":\"3\"}},"
                  "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Site\"},\"element\":{\"type\":\"url_text_input\",\"action_id\":\"u\"}},"
                  "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Notes\"},\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"p\",\"multiline\":true}},"
                  "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"Proof\"},\"element\":{\"type\":\"file_input\",\"action_id\":\"f\",\"max_files\":2}},"
                  "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"When\"},\"element\":{\"type\":\"datetimepicker\",\"action_id\":\"w\",\"initial_date_time\":1800000000}}]",
                  "Email: [you@example.com]\nCount: [3]\nSite: []\nNotes: []\nProof: [file]\nWhen: [date and time: 2027-01-15 08:00 UTC]\n"));
    CHECK(text_is("[{\"type\":\"image\",\"image_url\":\"https://x.example/chart.png\",\"alt_text\":\"Sales by week\","
                  "\"title\":{\"type\":\"plain_text\",\"text\":\"Q4\"}}]", "[image: Sales by week] Q4\n"));
    CHECK(text_is("[{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":["
                  "{\"type\":\"text\",\"text\":\"Hi \"},{\"type\":\"user\",\"user_id\":\"U7\"},{\"type\":\"text\",\"text\":\", see \"},"
                  "{\"type\":\"link\",\"url\":\"https://x.example\",\"text\":\"this\"},{\"type\":\"emoji\",\"name\":\"tada\"}]},"
                  "{\"type\":\"rich_text_list\",\"style\":\"ordered\",\"elements\":["
                  "{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"one\"}]},"
                  "{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"two\"}]}]},"
                  "{\"type\":\"rich_text_quote\",\"elements\":[{\"type\":\"text\",\"text\":\"quoted\"}]}]}]",
                  "Hi <@U7>, see this:tada:\n1. one\n2. two\n> quoted\n"));
    CHECK(text_is("[{\"type\":\"markdown\",\"text\":\"**Done** today\"}]", "**Done** today\n"));
    CHECK(text_is("[{\"type\":\"table\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Name\"},{\"type\":\"raw_text\",\"text\":\"Count\"}],"
                  "[{\"type\":\"raw_text\",\"text\":\"Apples\"},{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\","
                  "\"elements\":[{\"type\":\"text\",\"text\":\"3\"}]}]}],[{\"type\":\"raw_text\",\"text\":\"Pears\"}]]}]",
                  "Name | Count\nApples | 3\nPears | \n"));
    CHECK(text_is("[{\"type\":\"file\",\"external_id\":\"F1\",\"source\":\"remote\"}]", "[file]\n"));
    CHECK(text_is("[{\"type\":\"video\",\"title\":{\"type\":\"plain_text\",\"text\":\"Demo\"},\"video_url\":\"https://v.example/1\","
                  "\"thumbnail_url\":\"https://v.example/1.jpg\",\"alt_text\":\"A demo\"}]", "[video: Demo] https://v.example/1\n"));
    /* Several, in order. */
    CHECK(text_is("[{\"type\":\"header\",\"text\":{\"type\":\"plain_text\",\"text\":\"A\"}},{\"type\":\"divider\"},"
                  "{\"type\":\"section\",\"text\":{\"type\":\"plain_text\",\"text\":\"B\"}}]", "A\n----\nB\n"));
    CHECK(text_is("[]", ""));
}

/* What the daemon refuses, naming the place. */
static void test_refused(void) {
    CHECK(refused("{\"type\":\"divider\"}", "blocks: must be an array"));
    CHECK(refused("[{\"type\":\"carousel\"}]", "blocks[0]: carousel is not a block this workspace knows"));
    CHECK(refused("[{\"text\":\"x\"}]", "blocks[0]: needs a type"));
    CHECK(refused("[{\"type\":\"section\"}]", "blocks[0]: needs text or fields"));
    CHECK(refused("[{\"type\":\"header\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"x\"}}]", "blocks[0].text: must be plain_text"));
    CHECK(refused("[{\"type\":\"divider\"},{\"type\":\"actions\",\"elements\":[{\"type\":\"button\",\"text\":{\"type\":\"plain_text\","
                  "\"text\":\"0123456789012345678901234567890123456789012345678901234567890123456789012345\"}}]}]",
                  "blocks[1].elements[0].text.text: at most 75 characters"));
    CHECK(refused("[{\"type\":\"actions\",\"elements\":[{\"type\":\"plain_text_input\",\"action_id\":\"x\"}]}]",
                  "blocks[0].elements[0]: plain_text_input is not allowed here"));
    CHECK(refused("[{\"type\":\"actions\",\"elements\":[]}]", "blocks[0].elements: needs 1 to 25 elements"));
    CHECK(refused("[{\"type\":\"actions\",\"elements\":[{\"type\":\"button\",\"action_id\":\"a\",\"text\":{\"type\":\"plain_text\",\"text\":\"x\"}},"
                  "{\"type\":\"button\",\"action_id\":\"a\",\"text\":{\"type\":\"plain_text\",\"text\":\"y\"}}]}]", "action_id \"a\" is used twice"));
    CHECK(refused("[{\"type\":\"divider\",\"block_id\":\"k\"},{\"type\":\"divider\",\"block_id\":\"k\"}]", "block_id \"k\" is used twice"));
    CHECK(refused("[{\"type\":\"image\",\"image_url\":\"http://x.example/a.png\",\"alt_text\":\"a\"}]", "image_url must be https"));
    CHECK(refused("[{\"type\":\"image\",\"image_url\":\"https://x.example/a.png\"}]", "blocks[0].alt_text: is required"));
    CHECK(refused("[{\"type\":\"actions\",\"elements\":[{\"type\":\"datepicker\",\"initial_date\":\"18/12/2026\"}]}]", "initial_date must be YYYY-MM-DD"));
    CHECK(refused("[{\"type\":\"actions\",\"elements\":[{\"type\":\"timepicker\",\"initial_time\":\"25:00\"}]}]", "initial_time must be HH:mm"));
    CHECK(refused("[{\"type\":\"actions\",\"elements\":[{\"type\":\"static_select\",\"options\":[]}]}]", "needs 1 to 100 options"));
    CHECK(refused("[{\"type\":\"actions\",\"elements\":[{\"type\":\"static_select\",\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"A\"},"
                  "\"value\":\"a\"}],\"initial_option\":{\"text\":{\"type\":\"plain_text\",\"text\":\"B\"},\"value\":\"b\"}}]}]",
                  "an initial option is not one of its options"));
    CHECK(refused("[{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"N\"},\"element\":{\"type\":\"number_input\"}}]",
                  "blocks[0].element.is_decimal_allowed: is required"));
    CHECK(refused("[{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"N\"},\"element\":{\"type\":\"button\",\"text\":"
                  "{\"type\":\"plain_text\",\"text\":\"x\"}}}]", "blocks[0].element: button is not allowed here"));
    CHECK(refused("[{\"type\":\"section\",\"text\":{\"type\":\"plain_text\",\"text\":\"x\"},\"accessory\":{\"type\":\"button\",\"text\":"
                  "{\"type\":\"plain_text\",\"text\":\"x\"},\"style\":\"loud\"}}]", "style must be primary or danger"));
    CHECK(refused("not json", "blocks: must be an array"));
    CHECK(refused("[{\"type\":", "blocks: not JSON"));
    /* Fifty in a message, a hundred in a view. */
    {
        char js[51 * 24 + 8];
        size_t n = 0;
        js[n++] = '[';
        for (int i = 0; i < 51; i++) n += (size_t)snprintf(js + n, sizeof js - n, "%s{\"type\":\"divider\"}", i ? "," : "");
        js[n++] = ']'; js[n] = '\0';
        CHECK(refused(js, "blocks: at most 50 blocks"));
        oct_bk_doc d;
        CHECK(oct_blocks_parse(js, n, OCT_BK_SURFACE_MODAL, 1, &d, NULL, 0) == 0 && d.n == 51);
        oct_blocks_free(&d);
    }
}

/* A client keeps a block it does not know, shown by its text, and an element
 * it does not know is left out. */
static void test_lenient(void) {
    oct_bk_doc d;
    char err[200];
    const char *js = "[{\"type\":\"carousel\",\"text\":{\"type\":\"plain_text\",\"text\":\"Swipe these\"}},{\"type\":\"hologram\"},"
                     "{\"type\":\"actions\",\"elements\":[{\"type\":\"teleport\"},{\"type\":\"button\",\"action_id\":\"ok\","
                     "\"text\":{\"type\":\"plain_text\",\"text\":\"OK\"}}]}]";
    CHECK(parse(js, 0, &d, err, sizeof err) == 0 && d.n == 3);
    CHECK(d.n == 3 && d.b[0].type == OCT_BK_UNKNOWN && d.b[1].type == OCT_BK_UNKNOWN && d.b[2].n_els == 1);
    char *t = oct_blocks_text(&d);
    CHECK(t && !strcmp(t, "Swipe these\n[hologram block]\n[OK]\n"));
    free(t);
    oct_blocks_free(&d);
    CHECK(parse(js, 1, &d, err, sizeof err) != 0);
}

/* What a person can act on, in order: an accessory, then each actions or
 * input element; text and images are not. */
static void test_choices(void) {
    oct_bk_doc d;
    const char *js = "[{\"type\":\"section\",\"text\":{\"type\":\"plain_text\",\"text\":\"Pick\"},\"accessory\":{\"type\":\"overflow\",\"action_id\":\"o\","
                     "\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"A\"},\"value\":\"a\"}]}},"
                     "{\"type\":\"context\",\"elements\":[{\"type\":\"plain_text\",\"text\":\"note\"}]},"
                     "{\"type\":\"actions\",\"block_id\":\"acts\",\"elements\":[{\"type\":\"button\",\"action_id\":\"b1\",\"value\":\"v1\","
                     "\"text\":{\"type\":\"plain_text\",\"text\":\"One\"},\"confirm\":{\"title\":{\"type\":\"plain_text\",\"text\":\"Sure?\"},"
                     "\"text\":{\"type\":\"plain_text\",\"text\":\"It cannot be undone.\"},\"confirm\":{\"type\":\"plain_text\",\"text\":\"Do it\"},"
                     "\"deny\":{\"type\":\"plain_text\",\"text\":\"Stop\"},\"style\":\"danger\"}},"
                     "{\"type\":\"conversations_select\",\"action_id\":\"c1\",\"filter\":{\"include\":[\"public\",\"im\"]}}]},"
                     "{\"type\":\"input\",\"block_id\":\"in\",\"label\":{\"type\":\"plain_text\",\"text\":\"Why\"},"
                     "\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"why\",\"min_length\":2,\"max_length\":40}}]";
    char err[200];
    CHECK(oct_blocks_parse(js, strlen(js), OCT_BK_SURFACE_MODAL, 1, &d, err, sizeof err) == 0);
    oct_bk_choice c[8];
    size_t n = oct_blocks_choices(&d, c, 8);
    CHECK(n == 4);
    if (n == 4) {
        CHECK(c[0].block == 0 && c[0].el == -1 && c[0].e->type == OCT_EL_OVERFLOW);
        CHECK(c[1].block == 2 && c[1].el == 0 && !strcmp(c[1].e->action_id, "b1") && !strcmp(c[1].e->value, "v1") &&
              c[1].e->confirm && c[1].e->confirm->danger && !strcmp(c[1].e->confirm->deny, "Stop"));
        CHECK(c[2].e->type == OCT_EL_CONVERSATIONS_SELECT && c[2].e->conversation_filter == (1 | 4));
        CHECK(c[3].block == 3 && c[3].e->type == OCT_EL_PLAIN_TEXT_INPUT && c[3].e->min_length == 2 && c[3].e->max_length == 40);
    }
    CHECK(!strcmp(d.b[2].block_id, "acts") && !strcmp(oct_blocks_el_name(&d.b[2].els[1]), "conversations_select"));
    CHECK(!strcmp(oct_blocks_type_name(d.b[3].type), "input"));
    oct_blocks_free(&d);
    /* Option groups are one list; a multi select keeps its multi. */
    js = "[{\"type\":\"actions\",\"elements\":[{\"type\":\"multi_static_select\",\"action_id\":\"m\",\"option_groups\":["
         "{\"label\":{\"type\":\"plain_text\",\"text\":\"G1\"},\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"A\"},\"value\":\"a\"}]},"
         "{\"label\":{\"type\":\"plain_text\",\"text\":\"G2\"},\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"B\"},\"value\":\"b\"},"
         "{\"text\":{\"type\":\"plain_text\",\"text\":\"C\"},\"value\":\"c\"}]}],"
         "\"initial_options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"A\"},\"value\":\"a\"},{\"text\":{\"type\":\"plain_text\",\"text\":\"C\"},\"value\":\"c\"}]}]}]";
    CHECK(parse(js, 1, &d, err, sizeof err) == 0 && d.n == 1);
    if (d.n == 1) {
        const oct_bk_el *e = &d.b[0].els[0];
        CHECK(e->multi && e->n_opts == 3 && !strcmp(e->opts[2].value, "c") && e->n_initial == 2 &&
              !strcmp(oct_blocks_el_name(e), "multi_static_select"));
        char *t = oct_blocks_el_text(e);
        CHECK(t && !strcmp(t, "[A, C v]"));
        free(t);
    }
    oct_blocks_free(&d);
}

/* A view: a modal's title, buttons and blocks, and the Home tab. */
static void test_views(void) {
    oct_bk_view v;
    char err[200];
    const char *m = "{\"type\":\"modal\",\"callback_id\":\"standup\",\"title\":{\"type\":\"plain_text\",\"text\":\"Standup\"},"
                    "\"submit\":{\"type\":\"plain_text\",\"text\":\"Post\"},\"close\":{\"type\":\"plain_text\",\"text\":\"Cancel\"},"
                    "\"private_metadata\":\"C42\",\"notify_on_close\":true,\"blocks\":[{\"type\":\"input\",\"block_id\":\"y\","
                    "\"label\":{\"type\":\"plain_text\",\"text\":\"Yesterday\"},\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"t\"}}]}";
    CHECK(oct_blocks_view_parse(m, strlen(m), 1, &v, err, sizeof err) == 0);
    CHECK(v.type == OCT_BK_VIEW_MODAL && !strcmp(v.title, "Standup") && !strcmp(v.submit, "Post") && !strcmp(v.close, "Cancel") &&
          !strcmp(v.callback_id, "standup") && !strcmp(v.private_metadata, "C42") && v.notify_on_close && v.doc.n == 1);
    oct_blocks_view_free(&v);
    const char *nosubmit = "{\"type\":\"modal\",\"title\":{\"type\":\"plain_text\",\"text\":\"X\"},\"blocks\":[{\"type\":\"input\","
                           "\"label\":{\"type\":\"plain_text\",\"text\":\"Y\"},\"element\":{\"type\":\"plain_text_input\"}}]}";
    CHECK(oct_blocks_view_parse(nosubmit, strlen(nosubmit), 1, &v, err, sizeof err) != 0 && strstr(err, "needs submit"));
    const char *longtitle = "{\"type\":\"modal\",\"title\":{\"type\":\"plain_text\",\"text\":\"A title that is far too long\"},\"blocks\":[]}";
    CHECK(oct_blocks_view_parse(longtitle, strlen(longtitle), 1, &v, err, sizeof err) != 0 && strstr(err, "view.title.text: at most 24"));
    const char *bad = "{\"type\":\"modal\",\"title\":{\"type\":\"plain_text\",\"text\":\"X\"},\"blocks\":[{\"type\":\"carousel\"}]}";
    CHECK(oct_blocks_view_parse(bad, strlen(bad), 1, &v, err, sizeof err) != 0 && strstr(err, "view.blocks[0]: carousel"));
    const char *home = "{\"type\":\"home\",\"blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Welcome\"}}]}";
    CHECK(oct_blocks_view_parse(home, strlen(home), 1, &v, err, sizeof err) == 0 && v.type == OCT_BK_VIEW_HOME && v.doc.n == 1 && !v.title);
    oct_blocks_view_free(&v);
    CHECK(oct_blocks_view_parse("{\"type\":\"page\"}", 16, 1, &v, err, sizeof err) != 0 && strstr(err, "type must be modal or home"));
    /* Its errors, by the input's label; the key "" the whole view's; an unknown block's by its message alone. */
    CHECK(oct_blocks_view_parse(m, strlen(m), 1, &v, err, sizeof err) == 0);
    char lines[4][200];
    int n = oct_blocks_errors("{\"y\":\"Say more\",\"\":\"Try again\",\"zz\":\"Odd\"}", &v.doc, lines, 4);
    CHECK(n == 3 && !strcmp(lines[0], "Yesterday: Say more") && !strcmp(lines[1], "Try again") && !strcmp(lines[2], "Odd"));
    CHECK(oct_blocks_errors("not json", &v.doc, lines, 4) == 0 && oct_blocks_errors(NULL, &v.doc, lines, 4) == 0);
    oct_blocks_view_free(&v);
}

/* Slack's mrkdwn in the message format. */
static void test_mrkdwn(void) {
    static const struct { const char *in, *out; } C[] = {
        { "see <https://x.example/a|the plan>", "see [the plan](https://x.example/a)" },
        { "<https://x.example>", "https://x.example" },
        { "<!here> and <!channel> and <!everyone>", "@here and @channel and @everyone" },
        { "hi <@U42>", "hi <@U42>" },
        { "in <#C7|general>", "in #general" },
        { "a &lt;b&gt; &amp; c", "a <b> & c" },
        { "x < y > z", "x < y > z" },
        { "*bold* _it_ ~st~", "*bold* _it_ ~st~" },
    };
    for (size_t i = 0; i < sizeof C / sizeof *C; i++) {
        char *o = oct_blocks_mrkdwn(C[i].in);
        CHECK(o && !strcmp(o, C[i].out));
        if (o && strcmp(o, C[i].out)) fprintf(stderr, "  [%s] -> [%s]\n", C[i].in, o);
        free(o);
    }
}

/* A section's fields keep each its own text type. */
static void test_field_types(void) {
    static const char js[] = "[{\"type\":\"section\",\"fields\":[{\"type\":\"mrkdwn\",\"text\":\"*Owner*\"},"
                             "{\"type\":\"plain_text\",\"text\":\"*not bold*\"},{\"type\":\"mrkdwn\",\"text\":\"_Due_\"}]}]";
    oct_bk_doc d; char err[160];
    CHECK(oct_blocks_parse(js, strlen(js), OCT_BK_SURFACE_MESSAGE, 1, &d, err, sizeof err) == 0);
    CHECK(d.n == 1 && d.b[0].n_fields == 3 && d.b[0].fields_mrkdwn == 5u);
    oct_blocks_free(&d);
}

/* An external select: its options come from its app, as a block_suggestion's
 * answer; it asks for three characters unless it says otherwise. */
static void test_external_options(void) {
    oct_bk_doc d; char err[200];
    const char *js = "[{\"type\":\"actions\",\"elements\":[{\"type\":\"external_select\",\"action_id\":\"e1\"},"
                     "{\"type\":\"external_select\",\"action_id\":\"e2\",\"min_query_length\":0},"
                     "{\"type\":\"multi_external_select\",\"action_id\":\"e3\",\"min_query_length\":1}]}]";
    CHECK(parse(js, 1, &d, err, sizeof err) == 0 && d.n == 1 && d.b[0].n_els == 3);
    if (d.n == 1 && d.b[0].n_els == 3) {
        CHECK(d.b[0].els[0].type == OCT_EL_EXTERNAL_SELECT && d.b[0].els[0].min_length == 3 && !d.b[0].els[0].n_opts);
        CHECK(d.b[0].els[1].min_length == 0);
        CHECK(d.b[0].els[2].multi && d.b[0].els[2].min_length == 1);
    }
    oct_blocks_free(&d);

    oct_bk_el e;
    const char *opts = "{\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"Apple\"},\"value\":\"a\"},"
                       "{\"text\":{\"type\":\"plain_text\",\"text\":\"Apricot\"},\"value\":\"ap\"}]}";
    CHECK(oct_blocks_options_parse(opts, strlen(opts), 1, &e, err, sizeof err) == 0);
    CHECK(e.n_opts == 2 && !strcmp(e.opts[0].text, "Apple") && !strcmp(e.opts[1].value, "ap"));
    oct_blocks_el_free(&e);
    const char *groups = "{\"option_groups\":[{\"label\":{\"type\":\"plain_text\",\"text\":\"G\"},\"options\":["
                         "{\"text\":{\"type\":\"plain_text\",\"text\":\"B\"},\"value\":\"b\"}]}]}";
    CHECK(oct_blocks_options_parse(groups, strlen(groups), 1, &e, err, sizeof err) == 0 && e.n_opts == 1 && !strcmp(e.opts[0].value, "b"));
    oct_blocks_el_free(&e);
    CHECK(oct_blocks_options_parse("{\"options\":[]}", 14, 1, &e, err, sizeof err) == 0 && e.n_opts == 0);
    oct_blocks_el_free(&e);
    /* Not options: refused, saying why. */
    CHECK(oct_blocks_options_parse("{\"text\":\"hi\"}", 13, 1, &e, err, sizeof err) != 0 && err[0]);
    CHECK(oct_blocks_options_parse("[1]", 3, 1, &e, err, sizeof err) != 0);
    CHECK(oct_blocks_options_parse("{\"options\":[{\"value\":\"a\"}]}", 27, 1, &e, err, sizeof err) != 0);
    /* At most 100, whether as options or across groups. */
    {
        static char many[16384];
        static const char ONE[] = "{\"text\":{\"type\":\"plain_text\",\"text\":\"x\"},\"value\":\"v%d\"}";
        for (int total = 100; total <= 101; total++) {
            size_t at = (size_t)snprintf(many, sizeof many, "{\"options\":[");
            for (int k = 0; k < total; k++) {
                if (k) many[at++] = ',';
                at += (size_t)snprintf(many + at, sizeof many - at, ONE, k);
            }
            at += (size_t)snprintf(many + at, sizeof many - at, "]}");
            CHECK((oct_blocks_options_parse(many, at, 1, &e, err, sizeof err) == 0) == (total == 100));
            if (total == 100) CHECK(e.n_opts == 100);
            else CHECK(strstr(err, "0 to 100") != NULL);
            oct_blocks_el_free(&e);
            /* The same, as two groups. */
            at = (size_t)snprintf(many, sizeof many, "{\"option_groups\":[");
            for (int g = 0; g < 2; g++) {
                at += (size_t)snprintf(many + at, sizeof many - at, "%s{\"label\":{\"type\":\"plain_text\",\"text\":\"G\"},\"options\":[", g ? "," : "");
                for (int k = g ? 50 : 0; k < (g ? total : 50); k++) {
                    if (k != (g ? 50 : 0)) many[at++] = ',';
                    at += (size_t)snprintf(many + at, sizeof many - at, ONE, k);
                }
                at += (size_t)snprintf(many + at, sizeof many - at, "]}");
            }
            at += (size_t)snprintf(many + at, sizeof many - at, "]}");
            CHECK((oct_blocks_options_parse(many, at, 1, &e, err, sizeof err) == 0) == (total == 100));
            oct_blocks_el_free(&e);
        }
    }
}

int run_blocks_tests(void) {
    test_external_options();
    test_field_types();
    test_mrkdwn();
    test_text_forms();
    test_refused();
    test_lenient();
    test_choices();
    test_views();
    return failures;
}
