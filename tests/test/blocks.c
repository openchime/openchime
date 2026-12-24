/* Block Kit's one reader (libs/octext/src/oct/blocks.c, docs/details/APPS.md
 * §7): what the daemon accepts and refuses, with the place named; what a
 * client keeps of a block it does not know; each block's text form; and the
 * elements a person can act on, in order. */

#include "oct/blocks.h"
#include "oct/bkview.h"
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
    CHECK(refused("[{\"type\":\"slideshow\"}]", "blocks[0]: slideshow is not a block this workspace knows"));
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
    CHECK(refused("not json", "blocks: not JSON"));
    CHECK(refused("[{\"type\":", "blocks: not JSON"));
    /* Text jsmn tokenizes that is not JSON: never read past what it holds. */
    CHECK(refused("[{\"type\"}]", "blocks: not JSON"));
    CHECK(refused("[{\"type\":\"divider\",\"block_id\"}]", "blocks: not JSON"));
    CHECK(refused("[\"type\":\"divider\"]", "blocks: not JSON"));
    CHECK(refused("[{\"type\":\"divider\"}] [{\"type\":\"divider\"}]", "blocks: not JSON"));
    CHECK(refused("[{type:\"divider\"}]", "blocks: not JSON"));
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
    const char *js = "[{\"type\":\"slideshow\",\"text\":{\"type\":\"plain_text\",\"text\":\"Swipe these\"}},{\"type\":\"hologram\"},"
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

/* ---- the newer blocks (Slack's layout, card, alert, carousel, container,
 * context_actions, data_table, data_visualization, plan, task_card) ---------- */

#define PT(s) "{\"type\":\"plain_text\",\"text\":\"" s "\"}"
#define BTN(id, label, val) "{\"type\":\"button\",\"action_id\":\"" id "\",\"text\":" PT(label) ",\"value\":\"" val "\"}"
#define SEC(s) "{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"" s "\"}}"
#define CARD(t) "{\"type\":\"card\",\"title\":" PT(t) "}"

static int parse_on(const char *js, int surface, oct_bk_doc *d, char *err, size_t cap) {
    return oct_blocks_parse(js, strlen(js), surface, 1, d, err, cap);
}
static int accepted_on(const char *js, int surface) {
    oct_bk_doc d;
    char err[300] = "";
    if (parse_on(js, surface, &d, err, sizeof err) != 0) { fprintf(stderr, "  refused on %d: %s\n", surface, err); return 0; }
    oct_blocks_free(&d);
    return 1;
}
static int refused_on(const char *js, int surface, const char *want) {
    oct_bk_doc d;
    char err[300] = "";
    if (parse_on(js, surface, &d, err, sizeof err) == 0) { oct_blocks_free(&d); fprintf(stderr, "  accepted on %d: %s\n", surface, js); return 0; }
    if (!strstr(err, want)) { fprintf(stderr, "  said [%s], wanted [%s]\n", err, want); return 0; }
    return 1;
}

/* A string of n 'x's, in a static buffer of its own each call site gives. */
static const char *xs(char *buf, size_t n) { memset(buf, 'x', n); buf[n] = '\0'; return buf; }

/* Each block on the surfaces Slack allows it, and refused on the others. */
static void test_new_surfaces(void) {
    static const struct { const char *js; int msg, modal, home; } T[] = {
        { "[{\"type\":\"alert\",\"text\":" PT("Heads up") ",\"level\":\"warning\"}]", 0, 1, 1 },
        { "[" CARD("Hi") "]", 1, 1, 1 },
        { "[{\"type\":\"carousel\",\"elements\":[" CARD("A") "," CARD("B") "]}]", 1, 0, 1 },
        { "[{\"type\":\"container\",\"title\":" PT("Box") ",\"child_blocks\":[" SEC("in") "]}]", 1, 0, 1 },
        { "[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":" SEC("a") "}]}]}]", 1, 1, 1 },
        { "[{\"type\":\"context_actions\",\"elements\":[{\"type\":\"icon_button\",\"icon\":\"trash\",\"text\":" PT("Delete") ",\"action_id\":\"del\"}]}]", 1, 0, 0 },
        { "[{\"type\":\"data_table\",\"caption\":\"C\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"h\"}],[{\"type\":\"raw_text\",\"text\":\"v\"}]]}]", 1, 0, 1 },
        { "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"a\",\"value\":1}]}}]", 1, 0, 1 },
        { "[{\"type\":\"plan\",\"title\":\"P\",\"tasks\":[{\"task_id\":\"1\",\"title\":\"t\",\"status\":\"complete\"}]}]", 1, 0, 0 },
        { "[{\"type\":\"task_card\",\"task_id\":\"1\",\"title\":\"t\",\"status\":\"in_progress\"}]", 1, 0, 0 },
    };
    for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
        int want[3] = { T[i].msg, T[i].modal, T[i].home };
        for (int s = 0; s < 3; s++) {
            if (want[s]) CHECK(accepted_on(T[i].js, s));
            else CHECK(refused_on(T[i].js, s, "is not allowed in"));
        }
    }
    /* The elements' surfaces: a rich text input in a modal and Home only, feedback buttons in a message only. */
    const char *rti = "[{\"type\":\"input\",\"label\":" PT("Notes") ",\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"n\"}}]";
    CHECK(accepted_on(rti, OCT_BK_SURFACE_MODAL));
    CHECK(accepted_on(rti, OCT_BK_SURFACE_HOME));
    CHECK(refused_on(rti, OCT_BK_SURFACE_MESSAGE, "rich_text_input is not allowed in a message"));
    CHECK(refused_on("[{\"type\":\"input\",\"label\":" PT("Notes") ",\"element\":{\"type\":\"rich_text_input\"}}]", OCT_BK_SURFACE_MODAL,
                     "element.action_id: is required"));
}

/* Each block's limits: at them, and one past. */
static void test_new_limits(void) {
    char a[400], b[400], js[16384];
    /* alert: text at most 200; level one of five. */
    snprintf(js, sizeof js, "[{\"type\":\"alert\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"%s\"}}]", xs(a, 200));
    CHECK(accepted_on(js, OCT_BK_SURFACE_MODAL));
    snprintf(js, sizeof js, "[{\"type\":\"alert\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"%s\"}}]", xs(a, 201));
    CHECK(refused_on(js, OCT_BK_SURFACE_MODAL, "blocks[0].text.text: at most 200 characters"));
    CHECK(refused_on("[{\"type\":\"alert\",\"text\":" PT("x") ",\"level\":\"loud\"}]", OCT_BK_SURFACE_MODAL, "level: is not one of its values"));
    /* card: title and subtitle 150, body and subtext 200, three buttons, something to show. */
    snprintf(js, sizeof js, "[{\"type\":\"card\",\"title\":" PT("%s") ",\"subtitle\":" PT("%s") ",\"body\":{\"type\":\"mrkdwn\",\"text\":\"%s\"},"
             "\"subtext\":" PT("%s") ",\"slack_icon\":{\"type\":\"icon\",\"name\":\"rocket\"},"
             "\"hero_image\":{\"type\":\"image\",\"image_url\":\"https://x.example/h.png\",\"alt_text\":\"hero\"},"
             "\"actions\":[" BTN("a1", "One", "1") "," BTN("a2", "Two", "2") "," BTN("a3", "Three", "3") "]}]",
             xs(a, 150), xs(b, 150), "body", "sub");
    CHECK(accepted_on(js, OCT_BK_SURFACE_MESSAGE));
    snprintf(js, sizeof js, "[{\"type\":\"card\",\"title\":" PT("%s") "}]", xs(a, 151));
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "title.text: at most 150 characters"));
    snprintf(js, sizeof js, "[{\"type\":\"card\",\"body\":" PT("%s") "}]", xs(a, 201));
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "body.text: at most 200 characters"));
    CHECK(refused_on("[{\"type\":\"card\",\"actions\":[" BTN("a1", "1", "1") "," BTN("a2", "2", "2") "," BTN("a3", "3", "3") "," BTN("a4", "4", "4") "]}]",
                     OCT_BK_SURFACE_MESSAGE, "actions: at most 3 buttons"));
    CHECK(refused_on("[{\"type\":\"card\",\"subtitle\":" PT("only") "}]", OCT_BK_SURFACE_MESSAGE, "needs a hero_image, title, body or actions"));
    CHECK(refused_on("[{\"type\":\"card\",\"title\":" PT("t") ",\"slack_icon\":{\"type\":\"icon\",\"name\":\"unicorn\"}}]", OCT_BK_SURFACE_MESSAGE,
                     "unicorn is not a Slack icon"));
    /* carousel: 1 to 10 cards, and only cards. */
    size_t n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"carousel\",\"elements\":[");
    for (int k = 0; k < 11; k++) n += (size_t)snprintf(js + n, sizeof js - n, "%s" CARD("c"), k ? "," : "");
    snprintf(js + n, sizeof js - n, "]}]");
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "needs 1 to 10 blocks"));
    CHECK(refused_on("[{\"type\":\"carousel\",\"elements\":[" SEC("no") "]}]", OCT_BK_SURFACE_MESSAGE, "section is not allowed here"));
    /* container: up to 10 children, of the kinds it may hold. */
    n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"container\",\"title\":" PT("t") ",\"width\":\"wide\",\"child_blocks\":[");
    for (int k = 0; k < 10; k++) n += (size_t)snprintf(js + n, sizeof js - n, "%s" SEC("c"), k ? "," : "");
    snprintf(js + n, sizeof js - n, "]}]");
    CHECK(accepted_on(js, OCT_BK_SURFACE_MESSAGE));
    snprintf(js + n, sizeof js - n, "," SEC("c") "]}]");
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "needs 1 to 10 blocks"));
    CHECK(refused_on("[{\"type\":\"container\",\"title\":" PT("t") ",\"child_blocks\":[" CARD("no") "]}]", OCT_BK_SURFACE_MESSAGE,
                     "child_blocks[0]: card is not allowed here"));
    CHECK(refused_on("[{\"type\":\"container\",\"title\":" PT("t") ",\"width\":\"huge\",\"child_blocks\":[" SEC("c") "]}]", OCT_BK_SURFACE_MESSAGE,
                     "width: is not one of its values"));
    /* Ids, as Slack: a block_id is unique in the whole message, nested blocks
     * included; an action_id among the elements of the block holding it. */
    {
        const int M = OCT_BK_SURFACE_MESSAGE;
#define ACTS(bid, a, b) "{\"type\":\"actions\"" bid ",\"elements\":[" a b "]}"
        CHECK(accepted_on("[" ACTS(",\"block_id\":\"go\"", BTN("go", "Go", "1"), "") "]", M));      /* a block_id equal to an action_id */
        CHECK(accepted_on("[" ACTS("", BTN("go", "Go", "1"), "") "," ACTS("", BTN("go", "Go", "2"), "") "]", M));   /* one action_id, two blocks */
        CHECK(accepted_on("[{\"type\":\"container\",\"title\":" PT("t") ",\"child_blocks\":[" ACTS("", BTN("go", "Go", "1"), "") "]},"
                          ACTS("", BTN("go", "Go", "2"), "") "]", M));                                          /* nested, and beside it */
        CHECK(refused_on("[{\"type\":\"container\",\"title\":" PT("t") ",\"child_blocks\":["
                         ACTS("", BTN("go", "Go", "1"), "," BTN("go", "Go", "2")) "]}]", M, "action_id \"go\" is used twice"));
        CHECK(refused_on("[{\"type\":\"container\",\"block_id\":\"k\",\"title\":" PT("t") ",\"child_blocks\":["
                         "{\"type\":\"divider\",\"block_id\":\"k\"}]}]", M, "block_id \"k\" is used twice"));
        CHECK(refused_on("[{\"type\":\"container\",\"title\":" PT("t") ",\"child_blocks\":[{\"type\":\"divider\",\"block_id\":\"k\"}]},"
                         "{\"type\":\"divider\",\"block_id\":\"k\"}]", M, "block_id \"k\" is used twice"));
        /* An element read after a nested block counts among its own block's again. */
        CHECK(refused_on("[" ACTS("", BTN("go", "Go", "1"), "," BTN("go", "Go", "2")) "]", M, "action_id \"go\" is used twice"));
#undef ACTS
    }
    /* context_actions: up to five feedback or icon buttons. */
    const char *fb = "{\"type\":\"feedback_buttons\",\"action_id\":\"fb%d\",\"positive_button\":{\"text\":" PT("Good") ",\"value\":\"up\"},"
                     "\"negative_button\":{\"text\":" PT("Bad") ",\"value\":\"down\"}}";
    for (int total = 5; total <= 6; total++) {
        n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"context_actions\",\"elements\":[");
        for (int k = 0; k < total; k++) { if (k) js[n++] = ','; n += (size_t)snprintf(js + n, sizeof js - n, fb, k); }
        snprintf(js + n, sizeof js - n, "]}]");
        if (total == 5) CHECK(accepted_on(js, OCT_BK_SURFACE_MESSAGE));
        else CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "needs 1 to 5 elements"));
    }
    CHECK(refused_on("[{\"type\":\"context_actions\",\"elements\":[" BTN("b", "b", "b") "]}]", OCT_BK_SURFACE_MESSAGE, "button is not allowed here"));
    /* feedback buttons: a value at most 2000; an icon button only "trash". */
    snprintf(js, sizeof js, "[{\"type\":\"context_actions\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"f\","
             "\"positive_button\":{\"text\":" PT("Good") ",\"value\":\"%s\"},\"negative_button\":{\"text\":" PT("Bad") ",\"value\":\"d\"}}]}]",
             "up");
    CHECK(accepted_on(js, OCT_BK_SURFACE_MESSAGE));
    CHECK(refused_on("[{\"type\":\"context_actions\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"f\","
                     "\"positive_button\":{\"text\":" PT("Good") ",\"value\":\"u\"}}]}]", OCT_BK_SURFACE_MESSAGE, "negative_button: is required"));
    CHECK(refused_on("[{\"type\":\"context_actions\",\"elements\":[{\"type\":\"icon_button\",\"icon\":\"star\",\"text\":" PT("S") ",\"action_id\":\"s\"}]}]",
                     OCT_BK_SURFACE_MESSAGE, "icon must be trash"));
    /* data_table: a caption, a header and 1 to 200 rows, 1 to 20 columns alike. */
    CHECK(refused_on("[{\"type\":\"data_table\",\"caption\":\"C\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"h\"}]]}]", OCT_BK_SURFACE_MESSAGE,
                     "needs a header row and 1 to 200 rows"));
    CHECK(refused_on("[{\"type\":\"data_table\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"h\"}],[{\"type\":\"raw_text\",\"text\":\"v\"}]]}]",
                     OCT_BK_SURFACE_MESSAGE, "caption: is required"));
    CHECK(refused_on("[{\"type\":\"data_table\",\"caption\":\"C\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"h\"},{\"type\":\"raw_text\",\"text\":\"i\"}],"
                     "[{\"type\":\"raw_text\",\"text\":\"v\"}]]}]", OCT_BK_SURFACE_MESSAGE, "as many cells as the header"));
    CHECK(refused_on("[{\"type\":\"data_table\",\"caption\":\"C\",\"rows\":[[{\"type\":\"rich_text\",\"elements\":[]}],[{\"type\":\"raw_text\",\"text\":\"v\"}]]}]",
                     OCT_BK_SURFACE_MESSAGE, "rich_text is not a cell here"));
    CHECK(refused_on("[{\"type\":\"data_table\",\"caption\":\"C\",\"page_size\":101,\"rows\":[[{\"type\":\"raw_text\",\"text\":\"h\"}],[{\"type\":\"raw_text\",\"text\":\"v\"}]]}]",
                     OCT_BK_SURFACE_MESSAGE, "page_size"));
    {
        static char big[200000];
        for (int total = 201; total <= 202; total++) {
            n = (size_t)snprintf(big, sizeof big, "[{\"type\":\"data_table\",\"caption\":\"C\",\"rows\":[");
            for (int k = 0; k < total; k++)
                n += (size_t)snprintf(big + n, sizeof big - n, "%s[{\"type\":\"raw_number\",\"value\":%d,\"text\":\"%d\"}]", k ? "," : "", k, k);
            snprintf(big + n, sizeof big - n, "]}]");
            oct_bk_doc d;
            char err[300] = "";
            int rc = oct_blocks_parse(big, strlen(big), OCT_BK_SURFACE_MESSAGE, 1, &d, err, sizeof err);
            CHECK((rc == 0) == (total == 201));
            if (rc == 0) {
                CHECK(d.b[0].rows == 201 && d.b[0].cols == 1 && d.b[0].page_size == 5);
                CHECK(d.b[0].has_num[200] && d.b[0].nums[200] == 200.0);
                oct_blocks_free(&d);
            }
        }
        n = (size_t)snprintf(big, sizeof big, "[{\"type\":\"data_table\",\"caption\":\"C\",\"rows\":[");
        for (int row = 0; row < 2; row++) {
            n += (size_t)snprintf(big + n, sizeof big - n, "%s[", row ? "," : "");
            for (int k = 0; k < 21; k++) n += (size_t)snprintf(big + n, sizeof big - n, "%s{\"type\":\"raw_text\",\"text\":\"c\"}", k ? "," : "");
            big[n++] = ']';
        }
        snprintf(big + n, sizeof big - n, "]}]");
        CHECK(refused_on(big, OCT_BK_SURFACE_MESSAGE, "needs 1 to 20 cells in a row"));
    }
    /* data_visualization: title 50; pie 1 to 12 segments, more than 0, labels 20; series unique, a point for each category. */
    snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"%s\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"a\",\"value\":1}]}}]", xs(a, 51));
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "title: at most 50 characters"));
    CHECK(refused_on("[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"a\",\"value\":0}]}}]",
                     OCT_BK_SURFACE_MESSAGE, "value must be more than 0"));
    snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"%s\",\"value\":1}]}}]", xs(a, 21));
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "label: at most 20 characters"));
    n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":[");
    for (int k = 0; k < 13; k++) n += (size_t)snprintf(js + n, sizeof js - n, "%s{\"label\":\"s%d\",\"value\":1}", k ? "," : "", k);
    snprintf(js + n, sizeof js - n, "]}}]");
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "needs 1 to 12 segments"));
    const char *axis = "\"axis_config\":{\"categories\":[\"Mon\",\"Tue\"],\"x_label\":\"Day\",\"y_label\":\"ms\"}";
    snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"line\",%s,\"series\":["
             "{\"name\":\"p50\",\"data\":[{\"label\":\"Mon\",\"value\":3},{\"label\":\"Tue\",\"value\":-1.5}]}]}}]", axis);
    CHECK(accepted_on(js, OCT_BK_SURFACE_MESSAGE));
    snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"bar\",%s,\"series\":["
             "{\"name\":\"p50\",\"data\":[{\"label\":\"Mon\",\"value\":3},{\"label\":\"Tue\",\"value\":1}]},"
             "{\"name\":\"p50\",\"data\":[{\"label\":\"Mon\",\"value\":3},{\"label\":\"Tue\",\"value\":1}]}]}}]", axis);
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "series \"p50\" is named twice"));
    snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"area\",%s,\"series\":["
             "{\"name\":\"p50\",\"data\":[{\"label\":\"Mon\",\"value\":3}]}]}}]", axis);
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "needs a point for \"Tue\""));
    snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"area\",%s,\"series\":["
             "{\"name\":\"p50\",\"data\":[{\"label\":\"Wed\",\"value\":3}]}]}}]", axis);
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "\"Wed\" is not one of the categories"));
    CHECK(refused_on("[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"scatter\"}}]", OCT_BK_SURFACE_MESSAGE,
                     "type must be pie, bar, area or line"));
    /* plan: up to 50 tasks, each task_id once; a task's status one of three. */
    for (int total = 50; total <= 51; total++) {
        n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"plan\",\"title\":\"P\",\"tasks\":[");
        for (int k = 0; k < total; k++)
            n += (size_t)snprintf(js + n, sizeof js - n, "%s{\"task_id\":\"t%d\",\"title\":\"x\",\"status\":\"complete\"}", k ? "," : "", k);
        snprintf(js + n, sizeof js - n, "]}]");
        if (total == 50) CHECK(accepted_on(js, OCT_BK_SURFACE_MESSAGE));
        else CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "needs 1 to 50 tasks"));
    }
    CHECK(refused_on("[{\"type\":\"plan\",\"title\":\"P\",\"tasks\":[{\"task_id\":\"a\",\"title\":\"x\",\"status\":\"complete\"},"
                     "{\"task_id\":\"a\",\"title\":\"y\",\"status\":\"error\"}]}]", OCT_BK_SURFACE_MESSAGE, "task_id \"a\" is used twice"));
    CHECK(refused_on("[{\"type\":\"task_card\",\"task_id\":\"1\",\"title\":\"t\",\"status\":\"waiting\"}]", OCT_BK_SURFACE_MESSAGE,
                     "status: is not one of its values"));
    CHECK(refused_on("[{\"type\":\"task_card\",\"task_id\":\"1\",\"title\":\"t\"}]", OCT_BK_SURFACE_MESSAGE, "status: is required"));
    CHECK(refused_on("[{\"type\":\"task_card\",\"task_id\":\"1\",\"title\":\"t\",\"status\":\"complete\",\"sources\":[{\"type\":\"url_source\","
                     "\"url\":\"http://x.example\",\"text\":\"x\"}]}]", OCT_BK_SURFACE_MESSAGE, "url must be https"));
    /* rich text input: lines 1 to 100. */
    CHECK(refused_on("[{\"type\":\"input\",\"label\":" PT("N") ",\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"n\",\"max_lines\":101}}]",
                     OCT_BK_SURFACE_MODAL, "max_lines"));
}

/* A layout's rows and items, the rule for wide blocks, nesting two deep,
 * and blocks inside others counted toward the limit. */
static void test_new_layout(void) {
    oct_bk_doc d;
    char err[300] = "", js[16384];
    const char *ok = "[{\"type\":\"layout\",\"label\":\"Board\",\"is_label_visible\":true,\"grid_lines\":\"rows\",\"rows\":["
                     "{\"items\":[{\"block\":" SEC("left") ",\"width\":\"narrow\",\"horizontal_alignment\":\"center\"},"
                     "{\"block\":{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"a\",\"value\":1}]}},\"width\":\"wide\"}]},"
                     "{\"items\":[{\"block\":" CARD("mid") "},{\"block\":{\"type\":\"divider\"}}]}],"
                     "\"fallback\":[" SEC("Board, as text") "]}]";
    CHECK(parse_on(ok, OCT_BK_SURFACE_MESSAGE, &d, err, sizeof err) == 0);
    if (!err[0]) {
        const oct_bk_block *b = &d.b[0];
        CHECK(b->type == OCT_BK_LAYOUT && b->n_kids == 4 && b->label_visible && b->grid_lines == OCT_BK_GRID_ROWS);
        CHECK(b->kids[0].width == OCT_BK_WIDTH_NARROW && b->kids[0].align == OCT_BK_ALIGN_CENTER && b->kids[1].width == OCT_BK_WIDTH_WIDE);
        CHECK(b->kids[1].row == 0 && b->kids[2].row == 1 && b->kids[2].type == OCT_BK_CARD && b->kids[3].type == OCT_BK_DIVIDER);
        oct_blocks_free(&d);
    } else fprintf(stderr, "  %s\n", err);
    /* A chart with half its row, or with a carousel beside it. */
    CHECK(refused_on("[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":["
                     "{\"block\":{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"a\",\"value\":1}]}}},"
                     "{\"block\":" SEC("x") "}]}]}]", OCT_BK_SURFACE_MESSAGE, "a chart needs more than half of its row"));
    CHECK(refused_on("[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":["
                     "{\"block\":{\"type\":\"data_table\",\"caption\":\"C\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"h\"}],[{\"type\":\"raw_text\",\"text\":\"v\"}]]}},"
                     "{\"block\":{\"type\":\"carousel\",\"elements\":[" CARD("c") "]}}]}]}]", OCT_BK_SURFACE_MESSAGE, "cannot share a row"));
    CHECK(refused_on("[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"markdown\",\"text\":\"x\"}}]}]}]",
                     OCT_BK_SURFACE_MESSAGE, "markdown is not allowed here"));
    CHECK(refused_on("[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":" SEC("a") "},{\"block\":" SEC("b") "},"
                     "{\"block\":" SEC("c") "},{\"block\":" SEC("d") "}]}]}]", OCT_BK_SURFACE_MESSAGE, "needs 1 to 3 items"));
    size_t n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[");
    for (int k = 0; k < 6; k++) n += (size_t)snprintf(js + n, sizeof js - n, "%s{\"items\":[{\"block\":" SEC("r") "}]}", k ? "," : "");
    snprintf(js + n, sizeof js - n, "]}]");
    CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "needs 1 to 5 rows"));
    CHECK(refused_on("[{\"type\":\"layout\",\"rows\":[{\"items\":[{\"block\":" SEC("a") "}]}]}]", OCT_BK_SURFACE_MESSAGE, "label: is required"));
    /* The fallback: stable blocks only. */
    CHECK(refused_on("[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":" SEC("a") "}]}],\"fallback\":[" CARD("no") "]}]",
                     OCT_BK_SURFACE_MESSAGE, "fallback[0]: card is not allowed here"));
    /* Two deep, not three. */
    const char *two = "[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":"
                      "{\"type\":\"container\",\"title\":" PT("C") ",\"child_blocks\":[" SEC("in") "]}}]}]}]";
    CHECK(accepted_on(two, OCT_BK_SURFACE_MESSAGE));
    CHECK(refused_on("[{\"type\":\"container\",\"title\":" PT("C") ",\"child_blocks\":[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":"
                     "{\"type\":\"container\",\"title\":" PT("D") ",\"child_blocks\":[" SEC("in") "]}}]}]}]}]",
                     OCT_BK_SURFACE_MESSAGE, "nest at most two deep"));
    /* Counting: a container of four and 46 sections make 51 in a message. */
    for (int top = 46; top <= 47; top++) {
        n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"container\",\"title\":" PT("C") ",\"child_blocks\":[" SEC("a") "," SEC("b") "," SEC("c") "," SEC("d") "]}");
        for (int k = 0; k < top - 1; k++) n += (size_t)snprintf(js + n, sizeof js - n, "," SEC("s"));
        snprintf(js + n, sizeof js - n, "]");
        if (top == 46) CHECK(accepted_on(js, OCT_BK_SURFACE_MESSAGE));   /* the container, its four, 45 more: 50 */
        else CHECK(refused_on(js, OCT_BK_SURFACE_MESSAGE, "at most 50 blocks, counting those inside others"));
    }
}

/* Every rich-text element Slack lists gives words, none dropped. */
static void test_rich_text_words(void) {
    CHECK(text_is("[{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":["
                  "{\"type\":\"citation\",\"url\":\"https://x.example\",\"text\":\"1\",\"details\":{}},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"tag\",\"text\":\"urgent\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"team\",\"team_id\":\"T1\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"message_mention\",\"channel_id\":\"C1\",\"message_ts\":\"1.2\",\"text\":\"that message\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"file\",\"file_id\":\"F1\",\"text\":\"plan.pdf\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"canvas\",\"file_id\":\"F2\",\"label\":\"Roadmap\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"list_record\",\"file_id\":\"F3\",\"text\":\"Row 4\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"workflow_mention\",\"workflow_id\":\"W1\",\"function_trigger_id\":\"Ft1\",\"text\":\"Onboard\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"work_object_mention\",\"entity_id\":\"E1\",\"app_id\":\"A1\",\"text\":\"Ticket 9\",\"url\":\"https://x.example/9\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"attachment_mention\",\"url\":\"https://x.example/a\"},{\"type\":\"text\",\"text\":\" \"},"
                  "{\"type\":\"salesforce_data_field\",\"salesforce_record_id\":\"R1\",\"salesforce_field_label\":\"Stage\"}"
                  "]}]}]",
                  "[1] urgent <team T1> that message plan.pdf Roadmap Row 4 Onboard Ticket 9 https://x.example/a Stage\n"));
}

/* Elements inside blocks inside others, found by one index in reading order. */
static void test_nested_elements(void) {
    oct_bk_doc d;
    char err[300] = "";
    const char *doc = "[{\"type\":\"carousel\",\"elements\":["
                      "{\"type\":\"card\",\"block_id\":\"c1\",\"title\":" PT("One") ",\"actions\":[" BTN("open1", "Open", "1") "]},"
                      "{\"type\":\"card\",\"block_id\":\"c2\",\"title\":" PT("Two") ",\"actions\":[" BTN("open2", "Open", "2") "," BTN("skip2", "Skip", "s") "]}]},"
                      "{\"type\":\"section\",\"text\":" PT("x") ",\"accessory\":" BTN("acc", "Go", "g") "}]";
    CHECK(parse(doc, 1, &d, err, sizeof err) == 0);
    if (err[0]) { fprintf(stderr, "  %s\n", err); return; }
    const oct_bk_block *h = NULL;
    CHECK(oct_blocks_n_els(&d.b[0]) == 3);
    const oct_bk_el *e = oct_blocks_el_at(&d, 0, 2, &h);
    CHECK(e && !strcmp(e->action_id, "skip2") && h && !strcmp(h->block_id, "c2"));
    e = oct_blocks_el_at(&d, 0, 0, &h);
    CHECK(e && !strcmp(e->action_id, "open1") && h && !strcmp(h->block_id, "c1"));
    CHECK(oct_blocks_el_at(&d, 0, 3, &h) == NULL && h == NULL);
    CHECK(oct_blocks_el_at(&d, 0, -1, NULL) == NULL);
    e = oct_blocks_el_at(&d, 1, -1, &h);
    CHECK(e && !strcmp(e->action_id, "acc") && h == &d.b[1]);
    oct_blocks_free(&d);
}

/* Each newer block's text form. */
static void test_new_text_forms(void) {
    CHECK(text_is("[{\"type\":\"card\",\"hero_image\":{\"type\":\"image\",\"image_url\":\"https://x.example/h.png\",\"alt_text\":\"a lake\"},"
                  "\"title\":" PT("Trip") ",\"subtitle\":" PT("June") ",\"body\":{\"type\":\"mrkdwn\",\"text\":\"*Two* nights\"},\"subtext\":" PT("Booked") ","
                  "\"actions\":[" BTN("ok", "Confirm", "y") "," BTN("no", "Cancel", "n") "]}]",
                  "[image: a lake]\nTrip\nJune\n*Two* nights\nBooked\n[Confirm] [Cancel]\n"));
    oct_bk_doc d;
    char err[300];
    CHECK(parse_on("[{\"type\":\"alert\",\"text\":" PT("Disk almost full") ",\"level\":\"warning\"},{\"type\":\"alert\",\"text\":" PT("Plain") "}]",
                   OCT_BK_SURFACE_MODAL, &d, err, sizeof err) == 0);
    char *t = oct_blocks_text(&d);
    CHECK(t && !strcmp(t, "Warning: Disk almost full\nPlain\n"));
    free(t);
    oct_blocks_free(&d);
    CHECK(text_is("[{\"type\":\"carousel\",\"elements\":[" CARD("First") "," CARD("Second") "]}]", "First\nSecond\n"));
    CHECK(text_is("[{\"type\":\"container\",\"title\":" PT("Details") ",\"subtitle\":" PT("more") ",\"is_collapsible\":true,"
                  "\"child_blocks\":[" SEC("Inside") ",{\"type\":\"divider\"}]}]", "Details\nmore\nInside\n----\n"));
    CHECK(text_is("[{\"type\":\"container\",\"title\":" PT("Details") ",\"is_collapsible\":true,\"default_collapsed\":true,"
                  "\"child_blocks\":[" SEC("Inside") "]}]", "Details\n"));
    CHECK(text_is("[{\"type\":\"layout\",\"label\":\"Board\",\"is_label_visible\":true,\"rows\":["
                  "{\"items\":[{\"block\":" SEC("one") "},{\"block\":" SEC("two") "}]},{\"items\":[{\"block\":" SEC("three") "}]}]}]",
                  "Board\none\ntwo\nthree\n"));
    CHECK(text_is("[{\"type\":\"layout\",\"label\":\"Hidden\",\"rows\":[{\"items\":[{\"block\":" SEC("only") "}]}]}]", "only\n"));
    CHECK(text_is("[{\"type\":\"context_actions\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"f\","
                  "\"positive_button\":{\"text\":" PT("Good") ",\"value\":\"up\"},\"negative_button\":{\"text\":" PT("Bad") ",\"value\":\"down\"}},"
                  "{\"type\":\"icon_button\",\"icon\":\"trash\",\"text\":" PT("Delete") ",\"action_id\":\"del\"}]}]",
                  "[+ Good] [- Bad] [Delete]\n"));
    CHECK(text_is("[{\"type\":\"data_table\",\"caption\":\"Sales\",\"rows\":["
                  "[{\"type\":\"raw_text\",\"text\":\"Region\"},{\"type\":\"raw_text\",\"text\":\"Total\"},{\"type\":\"raw_text\",\"text\":\"Act\"}],"
                  "[{\"type\":\"raw_text\",\"text\":\"North\"},{\"type\":\"raw_number\",\"value\":1200,\"text\":\"$1,200\"},"
                  " {\"type\":\"action_cell\",\"element\":" BTN("open", "Open", "north") "}],"
                  "[{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"South\"}]}]},"
                  " {\"type\":\"raw_number\",\"value\":900,\"text\":\"$900\"},{\"type\":\"raw_text\",\"text\":\"-\"}]]}]",
                  "Sales\nRegion | Total | Act\nNorth | $1,200 | [Open]\nSouth | $900 | -\n"));
    CHECK(text_is("[{\"type\":\"data_visualization\",\"title\":\"Share\",\"chart\":{\"type\":\"pie\",\"segments\":["
                  "{\"label\":\"Mac\",\"value\":3},{\"label\":\"PC\",\"value\":1}]}}]",
                  "Share\nMac: 3 (75%)\nPC: 1 (25%)\n"));
    CHECK(text_is("[{\"type\":\"data_visualization\",\"title\":\"Latency\",\"chart\":{\"type\":\"line\","
                  "\"axis_config\":{\"categories\":[\"Mon\",\"Tue\"],\"x_label\":\"Day\",\"y_label\":\"ms\"},\"series\":["
                  "{\"name\":\"p50\",\"data\":[{\"label\":\"Tue\",\"value\":4},{\"label\":\"Mon\",\"value\":3.5}]},"
                  "{\"name\":\"p99\",\"data\":[{\"label\":\"Mon\",\"value\":20},{\"label\":\"Tue\",\"value\":-2}]}]}}]",
                  "Latency\nms by Day\np50: Mon 3.5, Tue 4\np99: Mon 20, Tue -2\n"));
    CHECK(text_is("[{\"type\":\"plan\",\"title\":\"Release\",\"tasks\":["
                  "{\"task_id\":\"1\",\"title\":\"Build\",\"status\":\"complete\",\"output\":{\"type\":\"rich_text\",\"elements\":["
                  " {\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"42 files\"}]}]}},"
                  "{\"task_id\":\"2\",\"title\":\"Test\",\"status\":\"in_progress\"},"
                  "{\"task_id\":\"3\",\"title\":\"Ship\",\"status\":\"error\",\"sources\":[{\"type\":\"url_source\",\"url\":\"https://x.example/log\",\"text\":\"log\"}]}]}]",
                  "Release\n[complete] Build\n  42 files\n[in progress] Test\n[error] Ship\n  source: log (https://x.example/log)\n"));
    CHECK(text_is("[{\"type\":\"task_card\",\"task_id\":\"1\",\"title\":\"Index\",\"status\":\"in_progress\",\"icon\":{\"type\":\"icon\",\"name\":\"gear\"},"
                  "\"details\":{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"step 2 of 3\"}]}]}}]",
                  "[in progress] Index\n  step 2 of 3\n"));
    /* A rich text input, its initial words; in a modal. */
    CHECK(parse_on("[{\"type\":\"input\",\"label\":" PT("Notes") ",\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"n\","
                   "\"initial_value\":{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"Hello\"}]}]}}}]",
                   OCT_BK_SURFACE_MODAL, &d, err, sizeof err) == 0);
    t = oct_blocks_text(&d);
    CHECK(t && !strcmp(t, "Notes: [Hello]\n"));
    free(t);
    oct_bk_choice ch[4];
    CHECK(oct_blocks_choices(&d, ch, 4) == 1 && ch[0].e->type == OCT_EL_RICH_TEXT_INPUT);
    oct_blocks_free(&d);
}

/* What a person can act on among the newer blocks, in reading order. */
static void test_new_choices(void) {
    oct_bk_doc d;
    char err[300];
    const char *js = "[{\"type\":\"carousel\",\"elements\":[{\"type\":\"card\",\"title\":" PT("A") ",\"actions\":[" BTN("a1", "Go", "1") "]},"
                     "{\"type\":\"card\",\"title\":" PT("B") ",\"actions\":[" BTN("b1", "Go", "2") "]}]},"
                     "{\"type\":\"context_actions\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"f\","
                     "\"positive_button\":{\"text\":" PT("Good") ",\"value\":\"up\"},\"negative_button\":{\"text\":" PT("Bad") ",\"value\":\"down\"}},"
                     "{\"type\":\"icon_button\",\"icon\":\"trash\",\"text\":" PT("Delete") ",\"action_id\":\"del\",\"disabled\":true}]},"
                     "{\"type\":\"container\",\"title\":" PT("C") ",\"child_blocks\":[{\"type\":\"context\",\"elements\":[{\"type\":\"mrkdwn\",\"text\":\"x\"}]},"
                     "{\"type\":\"actions\",\"elements\":[" BTN("c1", "In", "3") "]}]}]";
    CHECK(parse(js, 1, &d, err, sizeof err) == 0);
    oct_bk_choice ch[8];
    size_t n = oct_blocks_choices(&d, ch, 8);
    CHECK(n == 4);
    if (n == 4) {
        CHECK(ch[0].block == 0 && ch[0].el == 0 && !strcmp(ch[0].e->action_id, "a1"));
        CHECK(ch[1].block == 0 && ch[1].el == 1 && !strcmp(ch[1].e->action_id, "b1"));
        CHECK(ch[2].block == 1 && ch[2].el == 0 && ch[2].e->type == OCT_EL_FEEDBACK_BUTTONS);   /* the disabled icon button is not one */
        CHECK(ch[3].block == 2 && ch[3].el == 1 && !strcmp(ch[3].e->action_id, "c1"));          /* the context's words are el 0 */
    }
    oct_blocks_free(&d);
}

/* A data table's pages, sorting and filter. */
static void test_table_view(void) {
    oct_bk_doc d;
    char err[300];
    const char *js = "[{\"type\":\"data_table\",\"caption\":\"Teams\",\"page_size\":2,\"rows\":["
                     "[{\"type\":\"raw_text\",\"text\":\"Name\"},{\"type\":\"raw_text\",\"text\":\"Score\"},{\"type\":\"raw_text\",\"text\":\"Mixed\"}],"
                     "[{\"type\":\"raw_text\",\"text\":\"delta\"},{\"type\":\"raw_number\",\"value\":10,\"text\":\"10\"},{\"type\":\"raw_number\",\"value\":5,\"text\":\"5\"}],"
                     "[{\"type\":\"raw_text\",\"text\":\"Alpha\"},{\"type\":\"raw_number\",\"value\":9,\"text\":\"9\"},{\"type\":\"raw_text\",\"text\":\"40\"}],"
                     "[{\"type\":\"raw_text\",\"text\":\"charlie\"},{\"type\":\"raw_number\",\"value\":100,\"text\":\"100\"},{\"type\":\"raw_number\",\"value\":3,\"text\":\"3\"}],"
                     "[{\"type\":\"raw_text\",\"text\":\"Bravo\"},{\"type\":\"raw_number\",\"value\":9,\"text\":\"9\"},{\"type\":\"raw_number\",\"value\":1,\"text\":\"1\"}]]}]";
    CHECK(parse(js, 1, &d, err, sizeof err) == 0);
    const oct_bk_block *b = &d.b[0];
    size_t r[8], m = 0, pages = 0;
    /* As sent, a page at a time. */
    CHECK(oct_bk_table_view(b, NULL, -1, 0, 0, r, 8, &m, &pages) == 2 && r[0] == 1 && r[1] == 2 && m == 4 && pages == 2);
    CHECK(oct_bk_table_view(b, NULL, -1, 0, 1, r, 8, NULL, NULL) == 2 && r[0] == 3 && r[1] == 4);
    CHECK(oct_bk_table_view(b, NULL, -1, 0, 2, r, 8, NULL, NULL) == 0);
    /* By number: 9 (Alpha), 9 (Bravo), 10, 100 -- not "10" < "100" < "9"; equal ones as sent. */
    CHECK(oct_bk_table_numeric(b, 1) && !oct_bk_table_numeric(b, 2) && !oct_bk_table_numeric(b, 0));
    oct_bk_block wide = *b;
    wide.page_size = 10;
    CHECK(oct_bk_table_view(&wide, NULL, 1, 0, 0, r, 8, NULL, NULL) == 4 && r[0] == 2 && r[1] == 4 && r[2] == 1 && r[3] == 3);
    CHECK(oct_bk_table_view(&wide, NULL, 1, 1, 0, r, 8, NULL, NULL) == 4 && r[0] == 3 && r[1] == 1 && r[2] == 2 && r[3] == 4);
    /* By words, ignoring case: Alpha, Bravo, charlie, delta. A column not all numbers sorts by its words: "1" "3" "40" "5". */
    CHECK(oct_bk_table_view(&wide, NULL, 0, 0, 0, r, 8, NULL, NULL) == 4 && r[0] == 2 && r[1] == 4 && r[2] == 3 && r[3] == 1);
    CHECK(oct_bk_table_view(&wide, NULL, 2, 0, 0, r, 8, NULL, NULL) == 4 && r[0] == 4 && r[1] == 3 && r[2] == 2 && r[3] == 1);
    /* Filtered, ignoring case, over every cell; then paged. */
    CHECK(oct_bk_table_view(b, "LIE", -1, 0, 0, r, 8, &m, &pages) == 1 && r[0] == 3 && m == 1 && pages == 1);
    CHECK(oct_bk_table_view(b, "9", 0, 0, 0, r, 8, &m, NULL) == 2 && r[0] == 2 && r[1] == 4 && m == 2);
    CHECK(oct_bk_table_view(b, "zzz", -1, 0, 0, r, 8, &m, &pages) == 0 && m == 0 && pages == 0);
    oct_blocks_free(&d);
}

/* Where a chart's bars, points and slices go. */
static void test_chart_geometry(void) {
    oct_bk_doc d;
    char err[300];
    oct_bk_box box = { 0, 0, 200, 100 };
    /* A bar chart from -50 to 150: the zero line a quarter of the way up. */
    CHECK(parse("[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"bar\",\"axis_config\":{\"categories\":[\"a\",\"b\"]},\"series\":["
                "{\"name\":\"x\",\"data\":[{\"label\":\"a\",\"value\":150},{\"label\":\"b\",\"value\":-50}]},"
                "{\"name\":\"y\",\"data\":[{\"label\":\"a\",\"value\":50},{\"label\":\"b\",\"value\":0}]}]}}]", 1, &d, err, sizeof err) == 0);
    const oct_bk_chart *c = d.b[0].chart;
    double lo, hi;
    oct_bk_chart_range(c, &lo, &hi);
    CHECK(lo == -50 && hi == 150);
    CHECK(oct_bk_chart_zero(c, box) == 75.0f);
    oct_bk_box bar;
    CHECK(oct_bk_chart_bar(c, 0, 0, box, &bar) == 0 && bar.x == 10.0f && bar.w == 40.0f && bar.y == 0.0f && bar.h == 75.0f);
    CHECK(oct_bk_chart_bar(c, 1, 0, box, &bar) == 0 && bar.x == 50.0f && bar.y == 50.0f && bar.h == 25.0f);
    CHECK(oct_bk_chart_bar(c, 0, 1, box, &bar) == 0 && bar.x == 110.0f && bar.y == 75.0f && bar.h == 25.0f);   /* below the line */
    CHECK(oct_bk_chart_bar(c, 2, 0, box, &bar) == -1);
    float x, y;
    CHECK(oct_bk_chart_point(c, 0, 0, box, &x, &y) == -1);   /* a bar chart has no points */
    oct_blocks_free(&d);
    /* A line and an area chart: each category's middle; all positive, so 0 is the bottom. */
    static const char *const KIND[] = { "line", "area" };
    for (int q = 0; q < 2; q++) {
        char js[600];
        snprintf(js, sizeof js, "[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"%s\",\"axis_config\":{\"categories\":[\"a\",\"b\",\"c\",\"d\"]},"
                 "\"series\":[{\"name\":\"x\",\"data\":[{\"label\":\"a\",\"value\":0},{\"label\":\"b\",\"value\":10},{\"label\":\"c\",\"value\":20},{\"label\":\"d\",\"value\":5}]}]}}]",
                 KIND[q]);
        CHECK(parse(js, 1, &d, err, sizeof err) == 0);
        c = d.b[0].chart;
        CHECK(oct_bk_chart_zero(c, box) == 100.0f);
        CHECK(oct_bk_chart_point(c, 0, 0, box, &x, &y) == 0 && x == 25.0f && y == 100.0f);
        CHECK(oct_bk_chart_point(c, 0, 2, box, &x, &y) == 0 && x == 125.0f && y == 0.0f);
        CHECK(oct_bk_chart_point(c, 0, 3, box, &x, &y) == 0 && x == 175.0f && y == 75.0f);
        CHECK(oct_bk_chart_point(c, 1, 0, box, &x, &y) == -1);
        oct_blocks_free(&d);
    }
    /* A pie: fractions of a turn from the top, in order, summing to one. */
    CHECK(parse("[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":["
                "{\"label\":\"a\",\"value\":1},{\"label\":\"b\",\"value\":2},{\"label\":\"c\",\"value\":1}]}}]", 1, &d, err, sizeof err) == 0);
    double st[4], sw[4];
    CHECK(oct_bk_pie_slices(d.b[0].chart, st, sw, 4) == 3);
    CHECK(st[0] == 0 && sw[0] == 0.25 && st[1] == 0.25 && sw[1] == 0.5 && st[2] == 0.75 && sw[2] == 0.25);
    oct_bk_box none;
    CHECK(oct_bk_chart_bar(d.b[0].chart, 0, 0, box, &none) == -1);
    oct_blocks_free(&d);
}

/* What an app is told it was pressed, for every newer place an element can
 * sit: inside a container inside a layout, in a data table's action cells,
 * among context actions; one index per top-level block, in reading order,
 * with the block that holds it (its block_id what block_actions names). */
static void test_newer_element_index(void) {
    oct_bk_doc d;
    char err[300] = "";
    const char *js = "[{\"type\":\"layout\",\"block_id\":\"lay\",\"label\":\"L\",\"rows\":[{\"items\":["
                     "{\"block\":{\"type\":\"container\",\"block_id\":\"box\",\"title\":" PT("Box") ",\"child_blocks\":["
                     "{\"type\":\"section\",\"block_id\":\"top\",\"text\":" PT("x") ",\"accessory\":" BTN("acc", "Go", "g") "},"
                     "{\"type\":\"actions\",\"block_id\":\"deep\",\"elements\":[" BTN("deep_go", "Promote", "promote") "]}]}},"
                     "{\"block\":{\"type\":\"data_table\",\"block_id\":\"tbl\",\"caption\":\"Hosts\",\"rows\":["
                     "[{\"type\":\"raw_text\",\"text\":\"Host\"},{\"type\":\"raw_text\",\"text\":\"Act\"}],"
                     "[{\"type\":\"raw_text\",\"text\":\"web1\"},{\"type\":\"action_cell\",\"element\":" BTN("row_open", "Open", "web1") "}],"
                     "[{\"type\":\"raw_text\",\"text\":\"web2\"},{\"type\":\"action_cell\",\"element\":" BTN("row_open2", "Open", "web2") "}]]}}]}]},"
                     "{\"type\":\"context_actions\",\"block_id\":\"fb\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"rate\","
                     "\"positive_button\":{\"text\":" PT("Helpful") ",\"value\":\"up\"},\"negative_button\":{\"text\":" PT("Not helpful") ",\"value\":\"down\"}},"
                     "{\"type\":\"icon_button\",\"icon\":\"trash\",\"text\":" PT("Delete") ",\"action_id\":\"del\",\"value\":\"d1\","
                     "\"visible_to_user_ids\":[\"U7\",\"U9\"]}]}]";
    CHECK(parse(js, 1, &d, err, sizeof err) == 0);
    if (err[0]) { fprintf(stderr, "  %s\n", err); return; }
    /* The layout: the container's accessory, then its button, then each action cell. */
    static const struct { int el; const char *aid, *holder, *value; } L[] = {
        { 0, "acc", "top", "g" }, { 1, "deep_go", "deep", "promote" }, { 2, "row_open", "tbl", "web1" }, { 3, "row_open2", "tbl", "web2" },
    };
    CHECK(oct_blocks_n_els(&d.b[0]) == 4);
    for (size_t i = 0; i < sizeof L / sizeof *L; i++) {
        const oct_bk_block *h = NULL;
        const oct_bk_el *e = oct_blocks_el_at(&d, 0, L[i].el, &h);
        CHECK(e && !strcmp(e->action_id, L[i].aid) && !strcmp(e->value, L[i].value) && h && h->block_id && !strcmp(h->block_id, L[i].holder));
        CHECK(e && !strcmp(oct_blocks_el_name(e), "button") && oct_blocks_el_interactive(e));
    }
    const oct_bk_block *h = &d.b[0];
    CHECK(oct_blocks_el_at(&d, 0, 4, &h) == NULL && h == NULL);
    /* Context actions: the feedback buttons' two values; the icon button, its icon and whom it shows to. */
    CHECK(oct_blocks_n_els(&d.b[1]) == 2);
    const oct_bk_el *f = oct_blocks_el_at(&d, 1, 0, &h);
    CHECK(f && f->type == OCT_EL_FEEDBACK_BUTTONS && !strcmp(oct_blocks_el_name(f), "feedback_buttons") && h == &d.b[1]);
    CHECK(f && f->n_opts == 2 && !strcmp(f->opts[0].value, "up") && !strcmp(f->opts[0].text, "Helpful") &&
          !strcmp(f->opts[1].value, "down") && !strcmp(f->opts[1].text, "Not helpful"));
    const oct_bk_el *ib = oct_blocks_el_at(&d, 1, 1, NULL);
    CHECK(ib && ib->type == OCT_EL_ICON_BUTTON && !strcmp(oct_blocks_el_name(ib), "icon_button") && !strcmp(ib->icon, "trash") &&
          !strcmp(ib->value, "d1") && ib->n_visible == 2 && !strcmp(ib->visible[0], "U7") && !strcmp(ib->visible[1], "U9"));
    /* What a person can act on, in the same order and numbering. */
    oct_bk_choice ch[8];
    size_t n = oct_blocks_choices(&d, ch, 8);
    CHECK(n == 6);
    if (n == 6) {
        static const struct { size_t block; int el; } W[] = { { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 0 }, { 1, 1 } };
        for (size_t i = 0; i < 6; i++) CHECK(ch[i].block == W[i].block && ch[i].el == W[i].el && ch[i].e == oct_blocks_el_at(&d, W[i].block, W[i].el, NULL));
    }
    oct_blocks_free(&d);
}

/* Newer blocks given back: a layout, wherever it sits, with "fallback":[]
 * when it had none, the rest as sent. */
static void test_newer_read_back(void) {
    const char *in = "[{\"type\":\"layout\",\"label\":\"L\",\"rows\":[{\"items\":[{\"block\":" SEC("a") "}]}]},"
                     "{\"type\":\"layout\",\"label\":\"M\",\"rows\":[{\"items\":[{\"block\":" SEC("b") "}]}],\"fallback\":[" SEC("as text") "]},"
                     "{\"type\":\"task_card\",\"task_id\":\"1\",\"title\":\"t\",\"status\":\"complete\"}]";
    char *out = oct_blocks_read_back(in, strlen(in));
    CHECK(out != NULL);
    if (out) {
        oct_bk_doc d;
        char err[300] = "";
        CHECK(parse(out, 1, &d, err, sizeof err) == 0);   /* still blocks, as sent */
        if (!err[0]) { CHECK(d.n == 3 && d.b[2].type == OCT_BK_TASK_CARD); oct_blocks_free(&d); }
        const char *first = strstr(out, "\"label\":\"L\""), *second = strstr(out, "\"label\":\"M\"");
        CHECK(first && second && strstr(first, "\"fallback\":[]") && strstr(first, "\"fallback\":[]") < second);
        CHECK(second && strstr(second, "as text") && !strstr(second, "\"fallback\":[]"));
        CHECK(strstr(out, "\"status\":\"complete\""));
        free(out);
    }
    CHECK(oct_blocks_read_back("[{\"type\":", 9) == NULL);
}

/* Views holding newer blocks, and the reasons the server gives an app for
 * one it refuses, word for word (views.publish's response_metadata). */
static void test_newer_views(void) {
    oct_bk_view v;
    char err[300] = "";
    const char *home = "{\"type\":\"home\",\"blocks\":["
                       "{\"type\":\"alert\",\"text\":" PT("Maintenance") ",\"level\":\"warning\"},"
                       "{\"type\":\"layout\",\"label\":\"Status\",\"is_label_visible\":true,\"rows\":[{\"items\":["
                       "{\"block\":{\"type\":\"container\",\"title\":" PT("Services") ",\"is_collapsible\":true,\"child_blocks\":["
                       "{\"type\":\"actions\",\"block_id\":\"svc\",\"elements\":[" BTN("refresh", "Refresh", "r") "]}]}},"
                       "{\"block\":{\"type\":\"data_table\",\"caption\":\"Queues\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Q\"}],[{\"type\":\"raw_text\",\"text\":\"mail\"}]]}}]}]},"
                       "{\"type\":\"carousel\",\"elements\":[{\"type\":\"card\",\"block_id\":\"rb\",\"title\":" PT("Runbook") ",\"actions\":[" BTN("open_runbook", "Open", "rb") "]}]},"
                       "{\"type\":\"data_visualization\",\"title\":\"Deploys\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"ok\",\"value\":3}]}}]}";
    CHECK(oct_blocks_view_parse(home, strlen(home), 1, &v, err, sizeof err) == 0);
    if (!err[0]) {
        CHECK(v.type == OCT_BK_VIEW_HOME && v.doc.n == 4 && v.doc.b[0].type == OCT_BK_ALERT && v.doc.b[1].type == OCT_BK_LAYOUT);
        const oct_bk_block *h = NULL;
        const oct_bk_el *e = oct_blocks_el_at(&v.doc, 1, 0, &h);
        CHECK(e && !strcmp(e->action_id, "refresh") && h && !strcmp(h->block_id, "svc"));
        e = oct_blocks_el_at(&v.doc, 2, 0, &h);
        CHECK(e && !strcmp(e->action_id, "open_runbook") && h && !strcmp(h->block_id, "rb"));
        oct_blocks_view_free(&v);
    }
    static const struct { const char *view, *why; } BAD[] = {
        { "{\"type\":\"home\",\"blocks\":[{\"type\":\"plan\",\"title\":\"P\",\"tasks\":[{\"task_id\":\"1\",\"title\":\"t\",\"status\":\"complete\"}]}]}",
          "view.blocks[0]: plan is not allowed in the Home tab" },
        { "{\"type\":\"modal\",\"title\":" PT("M") ",\"blocks\":[{\"type\":\"carousel\",\"elements\":[" CARD("A") "]}]}",
          "view.blocks[0]: carousel is not allowed in a modal" },
        { "{\"type\":\"home\",\"blocks\":[{\"type\":\"context_actions\",\"elements\":[{\"type\":\"icon_button\",\"icon\":\"trash\",\"text\":" PT("D") ",\"action_id\":\"d\"}]}]}",
          "view.blocks[0]: context_actions is not allowed in the Home tab" },
    };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        err[0] = '\0';
        int rc = oct_blocks_view_parse(BAD[i].view, strlen(BAD[i].view), 1, &v, err, sizeof err);
        if (rc == 0) oct_blocks_view_free(&v);
        if (rc == 0 || strcmp(err, BAD[i].why) != 0) fprintf(stderr, "  view %zu said [%s]\n", i, err);
        CHECK(rc != 0 && !strcmp(err, BAD[i].why));
    }
    /* A modal with an alert and a rich text input: the input is what it asks for. */
    const char *note = "{\"type\":\"modal\",\"title\":" PT("Note") ",\"submit\":" PT("Save") ",\"blocks\":["
                       "{\"type\":\"alert\",\"text\":" PT("Posted in general") "},"
                       "{\"type\":\"input\",\"block_id\":\"note\",\"label\":" PT("Note") ",\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"rt\"}}]}";
    CHECK(oct_blocks_view_parse(note, strlen(note), 1, &v, err, sizeof err) == 0);
    if (v.doc.n) {
        oct_bk_choice ch[4];
        CHECK(oct_blocks_choices(&v.doc, ch, 4) == 1 && ch[0].block == 1 && !strcmp(oct_blocks_el_name(ch[0].e), "rich_text_input") &&
              !strcmp(ch[0].e->action_id, "rt"));
        oct_blocks_view_free(&v);
    }
}

/* The table a person sees after filtering and sorting together, paged: the
 * rows holding the words, by the column, a page at a time. */
static void test_table_filter_sort_page(void) {
    static const int LOAD[] = { 42, 7, 63, 18, 91, 5, 30, 77, 12, 55, 26, 88 };
    char js[8192];
    size_t n = (size_t)snprintf(js, sizeof js, "[{\"type\":\"data_table\",\"caption\":\"Fleet\",\"page_size\":5,\"rows\":["
                                "[{\"type\":\"raw_text\",\"text\":\"Host\"},{\"type\":\"raw_text\",\"text\":\"Region\"},{\"type\":\"raw_text\",\"text\":\"Load\"}]");
    for (int i = 0; i < 12; i++)
        n += (size_t)snprintf(js + n, sizeof js - n, ",[{\"type\":\"raw_text\",\"text\":\"web%d\"},{\"type\":\"raw_text\",\"text\":\"%s\"},"
                              "{\"type\":\"raw_number\",\"value\":%d,\"text\":\"%d\"}]", i + 1, i % 2 ? "eu" : "us", LOAD[i], LOAD[i]);
    snprintf(js + n, sizeof js - n, "]}]");
    oct_bk_doc d;
    char err[300] = "";
    CHECK(parse(js, 1, &d, err, sizeof err) == 0);
    if (err[0]) return;
    const oct_bk_block *b = &d.b[0];
    size_t r[8], m = 0, pages = 0;
    /* Every row, by load ascending: 5 (web6), 7, 12, 18, 26; then descending, the third page the last two. */
    CHECK(oct_bk_table_view(b, NULL, 2, 0, 0, r, 8, &m, &pages) == 5 && m == 12 && pages == 3 &&
          r[0] == 6 && r[1] == 2 && r[2] == 9 && r[3] == 4 && r[4] == 11);
    CHECK(oct_bk_table_view(b, NULL, 2, 1, 2, r, 8, NULL, NULL) == 2 && r[0] == 2 && r[1] == 6);
    /* "EU" (any case), by load descending: 88, 77, 55, 18, 7, then 5 on the second page. */
    CHECK(oct_bk_table_view(b, "EU", 2, 1, 0, r, 8, &m, &pages) == 5 && m == 6 && pages == 2 &&
          r[0] == 12 && r[1] == 8 && r[2] == 10 && r[3] == 4 && r[4] == 2);
    CHECK(oct_bk_table_view(b, "EU", 2, 1, 1, r, 8, NULL, NULL) == 1 && r[0] == 6);
    CHECK(oct_bk_table_view(b, "EU", 2, 1, 2, r, 8, NULL, NULL) == 0);
    oct_blocks_free(&d);
}

/* A line or area chart whose values cross zero: the zero line inside the
 * box, points either side of it, as the desktop client splits an area's band. */
static void test_chart_across_zero(void) {
    oct_bk_doc d;
    char err[300] = "";
    oct_bk_box box = { 10, 20, 200, 100 };
    CHECK(parse("[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"area\",\"axis_config\":{\"categories\":[\"a\",\"b\"]},"
                "\"series\":[{\"name\":\"x\",\"data\":[{\"label\":\"a\",\"value\":-10},{\"label\":\"b\",\"value\":30}]}]}}]", 1, &d, err, sizeof err) == 0);
    if (err[0]) return;
    const oct_bk_chart *c = d.b[0].chart;
    double lo, hi;
    oct_bk_chart_range(c, &lo, &hi);
    CHECK(lo == -10 && hi == 30);
    float z = oct_bk_chart_zero(c, box), x0, y0, x1, y1;
    CHECK(z == 95.0f);   /* 20 + 100 * 30/40 */
    CHECK(oct_bk_chart_point(c, 0, 0, box, &x0, &y0) == 0 && x0 == 60.0f && y0 == 120.0f);
    CHECK(oct_bk_chart_point(c, 0, 1, box, &x1, &y1) == 0 && x1 == 160.0f && y1 == 20.0f);
    CHECK((y0 - z) * (y1 - z) < 0);   /* either side */
    float mx = x0 + (x1 - x0) * (z - y0) / (y1 - y0);
    CHECK(mx == 85.0f);               /* a quarter of the way: where -10 becomes 30 passes 0 */
    oct_blocks_free(&d);
    /* One slice: the whole turn. */
    CHECK(parse("[{\"type\":\"data_visualization\",\"title\":\"T\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"all\",\"value\":7}]}}]",
                1, &d, err, sizeof err) == 0);
    double st[2], sw[2];
    CHECK(oct_bk_pie_slices(d.b[0].chart, st, sw, 2) == 1 && st[0] == 0 && sw[0] == 1.0);
    oct_blocks_free(&d);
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
    test_new_surfaces();
    test_new_limits();
    test_new_layout();
    test_rich_text_words();
    test_nested_elements();
    test_new_text_forms();
    test_new_choices();
    test_table_view();
    test_chart_geometry();
    test_newer_element_index();
    test_newer_read_back();
    test_newer_views();
    test_table_filter_sort_page();
    test_chart_across_zero();
    return failures;
}
