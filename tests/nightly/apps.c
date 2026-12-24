/* Apps and Block Kit (docs/details/FEATURES.md): an app's blocks as the
 * desktop client draws them and as a person uses them, through the harness
 * daemon and the harness client, one flow per feature, each asserting the
 * behaviours its comment lists on what the app was sent and posted, what the
 * daemon stored, the client's tree or the frame's pixels
 * (docs/details/TESTING.md §2.2c). The app is an in-workspace one in
 * JavaScript, or in WebAssembly, installed over the wire (appkit.h); the
 * console that installs one is the admin suite's. */
#include "check.h"
#include "driver.h"
#include "flowkit.h"
#include "roomkit.h"
#include "appkit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocw/protocol.h"

/* ---- the app ------------------------------------------------------------------ */

/* Every newer block a message may carry (docs/details/APPS.md §7.1), alice's
 * id in the icon button's list: a layout holding a collapsible container with
 * a button and a data table with a button a row; a carousel of two cards;
 * feedback and icon buttons; a plan and a task card. */
static const char NEWER_FMT[] = "[{\"type\":\"layout\",\"block_id\":\"lay\",\"label\":\"Deploy overview\",\"rows\":[{\"items\":[{\"block\":{\"type\":\"container\",\"block_id\":\"box\",\"title\":{\"type\":\"plain_text\",\"text\":\"Deploy 42\"},\"subtitle\":{\"type\":\"plain_text\",\"text\":\"main, 3 commits\"},\"is_collapsible\":true,\"child_blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"All *checks* passed\"}},{\"type\":\"actions\",\"block_id\":\"deep\",\"elements\":[{\"type\":\"button\",\"action_id\":\"deep_go\",\"value\":\"promote\",\"text\":{\"type\":\"plain_text\",\"text\":\"Promote\"}}]}]}},{\"block\":{\"type\":\"data_table\",\"block_id\":\"tbl\",\"caption\":\"Hosts\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Host\"},{\"type\":\"raw_text\",\"text\":\"Load\"},{\"type\":\"raw_text\",\"text\":\"Action\"}],[{\"type\":\"raw_text\",\"text\":\"web1\"},{\"type\":\"raw_number\",\"value\":42,\"text\":\"42\"},{\"type\":\"action_cell\",\"element\":{\"type\":\"button\",\"action_id\":\"row_open\",\"value\":\"web1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}}],[{\"type\":\"raw_text\",\"text\":\"web2\"},{\"type\":\"raw_number\",\"value\":7,\"text\":\"7\"},{\"type\":\"action_cell\",\"element\":{\"type\":\"button\",\"action_id\":\"row_open2\",\"value\":\"web2\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}}]]}}]}]},{\"type\":\"carousel\",\"block_id\":\"cards\",\"elements\":[{\"type\":\"card\",\"block_id\":\"printer\",\"title\":{\"type\":\"plain_text\",\"text\":\"Printer\"},\"subtitle\":{\"type\":\"plain_text\",\"text\":\"Floor 2\"},\"body\":{\"type\":\"mrkdwn\",\"text\":\"Out of *toner*\"},\"actions\":[{\"type\":\"button\",\"action_id\":\"card_a\",\"value\":\"printer\",\"text\":{\"type\":\"plain_text\",\"text\":\"Order toner\"}}]},{\"type\":\"card\",\"block_id\":\"scanner\",\"title\":{\"type\":\"plain_text\",\"text\":\"Scanner\"},\"subtitle\":{\"type\":\"plain_text\",\"text\":\"Floor 3\"},\"body\":{\"type\":\"mrkdwn\",\"text\":\"Working\"},\"actions\":[{\"type\":\"button\",\"action_id\":\"card_b\",\"value\":\"scanner\",\"text\":{\"type\":\"plain_text\",\"text\":\"Book\"}}]}]},{\"type\":\"context_actions\",\"block_id\":\"fb\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"rate\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Helpful\"},\"value\":\"up\"},\"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Not helpful\"},\"value\":\"down\"}},{\"type\":\"icon_button\",\"action_id\":\"del\",\"icon\":\"trash\",\"value\":\"d1\",\"text\":{\"type\":\"plain_text\",\"text\":\"Delete\"},\"visible_to_user_ids\":[\"U%llu\"]}]},{\"type\":\"plan\",\"block_id\":\"plan\",\"title\":\"Rollout\",\"tasks\":[{\"task_id\":\"1\",\"title\":\"Build\",\"status\":\"complete\",\"details\":{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"12 targets\"}]}]}},{\"task_id\":\"2\",\"title\":\"Canary\",\"status\":\"in_progress\"},{\"task_id\":\"3\",\"title\":\"Everywhere\",\"status\":\"in_progress\"}]},{\"type\":\"task_card\",\"block_id\":\"tc\",\"task_id\":\"9\",\"title\":\"Notify on-call\",\"status\":\"error\",\"output\":{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"Pager unreachable\"}]}]}}]";

/* A data table of twelve hosts, five a page: its host, region and load. */
static const char TABLE[] = "[{\"type\":\"data_table\",\"block_id\":\"hosts\",\"caption\":\"Fleet\",\"page_size\":5,\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Host\"},{\"type\":\"raw_text\",\"text\":\"Region\"},{\"type\":\"raw_text\",\"text\":\"Load\"}],[{\"type\":\"raw_text\",\"text\":\"web1\"},{\"type\":\"raw_text\",\"text\":\"us\"},{\"type\":\"raw_number\",\"value\":42,\"text\":\"42\"}],[{\"type\":\"raw_text\",\"text\":\"web2\"},{\"type\":\"raw_text\",\"text\":\"eu\"},{\"type\":\"raw_number\",\"value\":7,\"text\":\"7\"}],[{\"type\":\"raw_text\",\"text\":\"web3\"},{\"type\":\"raw_text\",\"text\":\"us\"},{\"type\":\"raw_number\",\"value\":63,\"text\":\"63\"}],[{\"type\":\"raw_text\",\"text\":\"web4\"},{\"type\":\"raw_text\",\"text\":\"eu\"},{\"type\":\"raw_number\",\"value\":18,\"text\":\"18\"}],[{\"type\":\"raw_text\",\"text\":\"web5\"},{\"type\":\"raw_text\",\"text\":\"us\"},{\"type\":\"raw_number\",\"value\":91,\"text\":\"91\"}],[{\"type\":\"raw_text\",\"text\":\"web6\"},{\"type\":\"raw_text\",\"text\":\"eu\"},{\"type\":\"raw_number\",\"value\":5,\"text\":\"5\"}],[{\"type\":\"raw_text\",\"text\":\"web7\"},{\"type\":\"raw_text\",\"text\":\"us\"},{\"type\":\"raw_number\",\"value\":30,\"text\":\"30\"}],[{\"type\":\"raw_text\",\"text\":\"web8\"},{\"type\":\"raw_text\",\"text\":\"eu\"},{\"type\":\"raw_number\",\"value\":77,\"text\":\"77\"}],[{\"type\":\"raw_text\",\"text\":\"web9\"},{\"type\":\"raw_text\",\"text\":\"us\"},{\"type\":\"raw_number\",\"value\":12,\"text\":\"12\"}],[{\"type\":\"raw_text\",\"text\":\"web10\"},{\"type\":\"raw_text\",\"text\":\"eu\"},{\"type\":\"raw_number\",\"value\":55,\"text\":\"55\"}],[{\"type\":\"raw_text\",\"text\":\"web11\"},{\"type\":\"raw_text\",\"text\":\"us\"},{\"type\":\"raw_number\",\"value\":26,\"text\":\"26\"}],[{\"type\":\"raw_text\",\"text\":\"web12\"},{\"type\":\"raw_text\",\"text\":\"eu\"},{\"type\":\"raw_number\",\"value\":88,\"text\":\"88\"}]]}]";

/* Four charts: bar, line and area over five days, each with its axes' names,
 * and a pie. */
static const char CHARTS[] = "[{\"type\":\"data_visualization\",\"title\":\"Latency by day\",\"chart\":{\"type\":\"bar\",\"axis_config\":{\"categories\":[\"Mon\",\"Tue\",\"Wed\",\"Thu\",\"Fri\"],\"x_label\":\"Day\",\"y_label\":\"ms\"},\"series\":[{\"name\":\"p50\",\"data\":[{\"label\":\"Mon\",\"value\":3.5},{\"label\":\"Tue\",\"value\":4},{\"label\":\"Wed\",\"value\":3},{\"label\":\"Thu\",\"value\":5},{\"label\":\"Fri\",\"value\":4.5}]},{\"name\":\"p95\",\"data\":[{\"label\":\"Mon\",\"value\":9},{\"label\":\"Tue\",\"value\":11},{\"label\":\"Wed\",\"value\":8},{\"label\":\"Thu\",\"value\":14},{\"label\":\"Fri\",\"value\":10}]}]}},{\"type\":\"data_visualization\",\"title\":\"Errors\",\"chart\":{\"type\":\"line\",\"axis_config\":{\"categories\":[\"Mon\",\"Tue\",\"Wed\",\"Thu\",\"Fri\"],\"x_label\":\"Day\",\"y_label\":\"count\"},\"series\":[{\"name\":\"api\",\"data\":[{\"label\":\"Mon\",\"value\":2},{\"label\":\"Tue\",\"value\":0},{\"label\":\"Wed\",\"value\":5},{\"label\":\"Thu\",\"value\":1},{\"label\":\"Fri\",\"value\":3}]},{\"name\":\"web\",\"data\":[{\"label\":\"Mon\",\"value\":1},{\"label\":\"Tue\",\"value\":1},{\"label\":\"Wed\",\"value\":2},{\"label\":\"Thu\",\"value\":0},{\"label\":\"Fri\",\"value\":4}]}]}},{\"type\":\"data_visualization\",\"title\":\"Requests\",\"chart\":{\"type\":\"area\",\"axis_config\":{\"categories\":[\"Mon\",\"Tue\",\"Wed\",\"Thu\",\"Fri\"],\"x_label\":\"Day\",\"y_label\":\"thousands\"},\"series\":[{\"name\":\"total\",\"data\":[{\"label\":\"Mon\",\"value\":120},{\"label\":\"Tue\",\"value\":150},{\"label\":\"Wed\",\"value\":90},{\"label\":\"Thu\",\"value\":200},{\"label\":\"Fri\",\"value\":170}]}]}},{\"type\":\"data_visualization\",\"title\":\"Clients\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"Mac\",\"value\":3},{\"label\":\"Windows\",\"value\":2},{\"label\":\"Linux\",\"value\":1}]}}]";

/* A modal: an alert over a rich text input. */
static const char NOTE[] = "{\"type\":\"modal\",\"callback_id\":\"note_modal\",\"title\":{\"type\":\"plain_text\",\"text\":\"Note\"},\"submit\":{\"type\":\"plain_text\",\"text\":\"Save\"},\"close\":{\"type\":\"plain_text\",\"text\":\"Cancel\"},\"blocks\":[{\"type\":\"alert\",\"text\":{\"type\":\"plain_text\",\"text\":\"Notes are posted in #general\"},\"level\":\"info\"},{\"type\":\"input\",\"block_id\":\"note\",\"label\":{\"type\":\"plain_text\",\"text\":\"Note\"},\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"rt\",\"placeholder\":{\"type\":\"plain_text\",\"text\":\"What happened?\"}}}]}";

/* The app's Home tab: an alert; a layout with its label shown, holding a
 * container with a button and a data table; a carousel; a chart. */
static const char HOME[] = "{\"type\":\"home\",\"blocks\":[{\"type\":\"alert\",\"text\":{\"type\":\"plain_text\",\"text\":\"Maintenance tonight at 22:00\"},\"level\":\"warning\"},{\"type\":\"layout\",\"label\":\"Status\",\"is_label_visible\":true,\"rows\":[{\"items\":[{\"block\":{\"type\":\"container\",\"block_id\":\"svc\",\"title\":{\"type\":\"plain_text\",\"text\":\"Services\"},\"is_collapsible\":true,\"child_blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"API *up*, web *up*\"}},{\"type\":\"actions\",\"block_id\":\"svc_act\",\"elements\":[{\"type\":\"button\",\"action_id\":\"refresh\",\"value\":\"r\",\"text\":{\"type\":\"plain_text\",\"text\":\"Refresh\"}}]}]}},{\"block\":{\"type\":\"data_table\",\"block_id\":\"queues\",\"caption\":\"Queues\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Queue\"},{\"type\":\"raw_text\",\"text\":\"Depth\"}],[{\"type\":\"raw_text\",\"text\":\"mail\"},{\"type\":\"raw_number\",\"value\":3,\"text\":\"3\"}],[{\"type\":\"raw_text\",\"text\":\"jobs\"},{\"type\":\"raw_number\",\"value\":12,\"text\":\"12\"}]]}}]}]},{\"type\":\"carousel\",\"block_id\":\"runbooks\",\"elements\":[{\"type\":\"card\",\"title\":{\"type\":\"plain_text\",\"text\":\"Runbook\"},\"body\":{\"type\":\"mrkdwn\",\"text\":\"How to *restart*\"},\"block_id\":\"runbook\",\"actions\":[{\"type\":\"button\",\"action_id\":\"open_runbook\",\"value\":\"rb\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}]}]},{\"type\":\"data_visualization\",\"title\":\"Deploys\",\"chart\":{\"type\":\"bar\",\"axis_config\":{\"categories\":[\"Mon\",\"Tue\",\"Wed\",\"Thu\",\"Fri\"],\"x_label\":\"Day\",\"y_label\":\"deploys\"},\"series\":[{\"name\":\"count\",\"data\":[{\"label\":\"Mon\",\"value\":1},{\"label\":\"Tue\",\"value\":2},{\"label\":\"Wed\",\"value\":0},{\"label\":\"Thu\",\"value\":3},{\"label\":\"Fri\",\"value\":1}]}]}}]}";

/* The app: /newer posts NEWER; whatever is pressed is said back, as
 * "Pressed <action> <block> <value>". */
static const char JS_FMT[] =
    "const NEWER = %s;\n"
    "const TABLE = %s;\n"
    "const CHARTS = %s;\n"
    "const NOTE = %s;\n"
    "const HOME = %s;\n"
    "app.command('/table', async ({ ack, say }) => { await ack(); await say({ text: 'Fleet table', blocks: TABLE }); });\n"
    "app.command('/charts', async ({ ack, say }) => { await ack(); await say({ text: 'Charts', blocks: CHARTS }); });\n"
    "app.command('/note', async ({ ack, command, client }) => { await ack(); await client.views.open({ trigger_id: command.trigger_id, view: NOTE }); });\n"
    "app.view('note_modal', async ({ ack, view, client }) => {\n"
    "  await ack();\n"
    "  const r = view.state.values.note.rt.rich_text_value;\n"
    "  const words = r.elements.map(s => s.elements.map(e => e.text).join('')).join(' / ');\n"
    "  await client.chat.postMessage({ channel: '%s', text: 'Note: ' + words });\n"
    "});\n"
    "app.event('app_home_opened', async ({ event, client }) => { await client.views.publish({ user_id: event.user, view: HOME }); });\n"
    "app.command('/newer', async ({ ack, say }) => { await ack(); await say({ text: 'Newer blocks', blocks: NEWER }); });\n"
    "const pressed = async ({ ack, action, say }) => { await ack(); await say('Pressed ' + action.action_id + ' ' + action.block_id + ' ' + action.value); };\n"
    "for (const a of ['deep_go', 'row_open', 'row_open2', 'card_a', 'card_b', 'rate', 'del']) app.action(a, pressed);\n"
    "const home = async ({ ack, action, body, client }) => {\n"
    "  await ack();\n"
    "  await client.chat.postMessage({ channel: '%s', text: 'Home ' + action.action_id + ' ' + action.block_id + ' ' + body.container.type });\n"
    "};\n"
    "app.action('refresh', home);\n"
    "app.action('open_runbook', home);\n";

static const char MF[] = "{\"schema\":1,\"id\":\"board\",\"name\":\"Board\",\"description\":\"Shows the newer blocks.\","
    "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\","
    "\"entry\":\"main.js\",\"scopes\":[\"chat:write\",\"commands\"],\"events\":[\"app_home_opened\"],"
    "\"commands\":[{\"name\":\"newer\",\"description\":\"Show the newer blocks\",\"scope\":\"workspace\"},"
    "{\"name\":\"table\",\"description\":\"Show the fleet\",\"scope\":\"workspace\"},"
    "{\"name\":\"charts\",\"description\":\"Show the charts\",\"scope\":\"workspace\"},"
    "{\"name\":\"note\",\"description\":\"Leave a note\",\"scope\":\"workspace\"}]}";

typedef struct { uint64_t install, bot, general; } app_t;

/* The app installed and asked into #general. 0, or -1. */
static int board_in(room *r, app_t *a) {
    static char js[65536];
    char newer[8192], chs[32];
    snprintf(newer, sizeof newer, NEWER_FMT, (unsigned long long)r->alice.id);
    a->general = (uint64_t)ui_db_int(r->f.d, "SELECT id FROM channels WHERE name='general'");
    snprintf(chs, sizeof chs, "C%llu", (unsigned long long)a->general);
    snprintf(js, sizeof js, JS_FMT, newer, TABLE, CHARTS, NOTE, HOME, chs, chs);
    return a->general && app_install(r, MF, "main.js", js, strlen(js), &a->install, &a->bot, NULL, 0) == 0 &&
           app_into(r, a->general, a->bot) == 0 ? 0 : -1;
}

/* The WebAssembly app, built from tests/nightly/data/poc_wasm.c (tools/make/tests.mk; the admin suite holds it). */
extern const unsigned char oc_poc_wasm[];
extern const size_t oc_poc_wasm_len;

static const char WASM_MF[] = "{\"schema\":1,\"id\":\"builds\",\"name\":\"Builds\",\"description\":\"Shows a build board.\","
    "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\","
    "\"entry\":\"main.wasm\",\"scopes\":[\"chat:write\",\"commands\"],"
    "\"commands\":[{\"name\":\"board\",\"description\":\"Show the build board\",\"scope\":\"workspace\"},"
    "{\"name\":\"ping\",\"description\":\"Ask for a pong\",\"scope\":\"workspace\"}]}";

/* The WebAssembly app installed and in #general. */
static int builds_in(room *r, app_t *a) {
    a->general = (uint64_t)ui_db_int(r->f.d, "SELECT id FROM channels WHERE name='general'");
    return a->general && app_install(r, WASM_MF, "main.wasm", oc_poc_wasm, oc_poc_wasm_len, &a->install, &a->bot, NULL, 0) == 0 &&
           app_into(r, a->general, a->bot) == 0 ? 0 : -1;
}

/* Whether the app said `text` in #general, `c`'s clock stepped meanwhile. */
static int app_said(room *r, ui_client *c, const app_t *a, const char *text) {
    char q[400];
    snprintf(q, sizeof q, "SELECT COUNT(*) FROM messages WHERE channel_id=%llu AND author_id=%llu AND CAST(body AS TEXT)='%s'",
             (unsigned long long)a->general, (unsigned long long)a->bot, text);
    for (int k = 0; k < 200; k++) {
        if (ui_db_int(r->f.d, q) > 0) return 1;
        ui_clock_advance(c, 100);
        ui_sync(c);
    }
    return 0;
}

/* The app's newest message in general has reached `c`: on its screen, or general
 * marked unread in its sidebar. `app_said` finds a message in the database, which
 * is before it reaches a client; a frame taken between the two catches either. */
static int app_reached(room *r, ui_client *c, const app_t *a) {
    char q[200], conv[48], nm[160];
    snprintf(q, sizeof q, "SELECT MAX(id) FROM messages WHERE channel_id=%llu AND author_id=%llu",
             (unsigned long long)a->general, (unsigned long long)a->bot);
    uint64_t mid = (uint64_t)ui_db_int(r->f.d, q);
    snprintf(conv, sizeof conv, "conv.%llu", (unsigned long long)a->general);
    for (int k = 0; k < 40; k++) {
        if (on_screen(c, mid) || (ui_tree_has(c, conv, nm, sizeof nm) && strstr(nm, "unread"))) return ui_sync(c) == 0;
        ui_sync(c);
        ui_clock_advance(c, 0);
    }
    return 0;
}

/* A control of message `mid`'s blocks: block `b`, element `el`, and option `opt` (or -1). */
static const char *bk_id(char *out, size_t cap, uint64_t mid, int b, int el, int opt) {
    if (opt >= 0) snprintf(out, cap, "blocks.%llu.%d.%d.%d", (unsigned long long)mid, b, el, opt);
    else snprintf(out, cap, "blocks.%llu.%d.%d", (unsigned long long)mid, b, el);
    return out;
}

/* The timeline of `c` scrolled until control `id` is on its screen: 1 when it is. */
static int in_view(ui_client *c, const char *id) {
    for (int dir = 0; dir < 2; dir++)
        for (int k = 0; k < 30; k++) {
            if (ui_tree_has(c, id, NULL, 0)) return 1;
            ui_wheel(c, 560, 400, dir ? -2 : 2);
            ui_sync(c);
            ui_clock_advance(c, 0);
        }
    return ui_tree_has(c, id, NULL, 0);
}

/* newer_blocks_app:
 * - A message's newer blocks are drawn: a layout's items side by side, a container with its title, a data table with its caption, header and rows, a carousel's cards, feedback and icon buttons, a plan's tasks and a task card. (Desktop)
 * - Every control inside a layout, a container, a data table or a carousel is a control of its own, pressed by its name. (Desktop)
 * - Pressing one sends the app block_actions naming the element, the block holding it and its value. (Desktop)
 * - Feedback buttons send the value of the one pressed. (Desktop)
 * - An icon button shown only to some people is drawn only for them. (Desktop) */
static void test_newer_blocks_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    CHECK(board_in(&r, &a) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot) {
        CHECK(open_conv(c, a.general) == 0);
        CHECK(app_command(&r, a.general, "/newer") == 0);
        uint64_t mid = app_posted(r.f.d, c, a.general, a.bot, "Newer blocks");
        CHECK(mid > 0);
        CHECK(lands_soon(c, mid, 40));
        CHECK(ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        /* Drawn: every block's words, every control by its name. */
        static const char *const WORDS[] = { "Deploy 42", "main, 3 commits", "Hosts", "Host", "Load", "web1", "42", "web2", "Printer",
                                             "Floor 2", "Scanner", "Floor 3", "Rollout", "Build", "12 targets", "Canary", "Everywhere",
                                             "Notify on-call", "Pager unreachable" };
        int seen[sizeof WORDS / sizeof WORDS[0]] = { 0 };
        for (int pass = 0; pass < 2; pass++) {
            for (int k = 0; k < 8; k++) { ui_wheel(c, 560, 400, pass ? -3 : 3); ui_sync(c); }
            for (size_t k = 0; k < sizeof WORDS / sizeof WORDS[0]; k++) seen[k] |= ui_shows(c, WORDS[k]);
        }
        int all = 1;
        for (size_t k = 0; k < sizeof WORDS / sizeof WORDS[0]; k++) { all = all && seen[k]; if (!seen[k]) printf("    not drawn: %s\n", WORDS[k]); }
        CHECK_SCREEN(c, all);
        static const struct { int b, el, opt; const char *name, *said; } CTL[] = {
            { 0, 0, -1, "Promote",     "Pressed deep_go deep promote" },
            { 0, 1, -1, "Open",        "Pressed row_open tbl web1" },
            { 0, 2, -1, "Open",        "Pressed row_open2 tbl web2" },
            { 1, 0, -1, "Order toner", "Pressed card_a printer printer" },
            { 1, 1, -1, "Book",        "Pressed card_b scanner scanner" },
            { 2, 0, 0,  "Helpful",     "Pressed rate fb up" },
            { 2, 0, 1,  "Not helpful", "Pressed rate fb down" },
            { 2, 1, -1, "Delete",      "Pressed del fb d1" },
        };
        char id[96], nm[160];
        for (size_t k = 0; k < sizeof CTL / sizeof CTL[0]; k++) {
            CHECK(in_view(c, bk_id(id, sizeof id, mid, CTL[k].b, CTL[k].el, CTL[k].opt)));
            CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, CTL[k].name));
        }
        /* A layout's own controls: the container closed and opened, the table filtered and sorted. */
        CHECK(in_view(c, bk_id(id, sizeof id, mid, 0, -17, 0)));
        CHECK_SCREEN(c, ui_tree_has(c, id, nm, sizeof nm) && !strcmp(nm, "Close Deploy 42"));
        CHECK_SCREEN(c, ui_tree_has(c, bk_id(id, sizeof id, mid, 0, -20, 3), nm, sizeof nm) && !strcmp(nm, "Filter the table"));
        CHECK_SCREEN(c, ui_tree_has(c, bk_id(id, sizeof id, mid, 0, -20, 101), nm, sizeof nm) && !strcmp(nm, "Sort by Load"));
        for (int k = 0; k < 6; k++) { ui_wheel(c, 560, 400, 3); ui_sync(c); }
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "newer_blocks_top", &UI_DEFAULT) == 0);
        for (int k = 0; k < 6; k++) { ui_wheel(c, 560, 400, -3); ui_sync(c); }
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "newer_blocks", &UI_DEFAULT) == 0);

        /* Each pressed: the app is told which, in which block, with its value. */
        for (size_t k = 0; k < sizeof CTL / sizeof CTL[0]; k++) {
            CHECK(in_view(c, bk_id(id, sizeof id, mid, CTL[k].b, CTL[k].el, CTL[k].opt)));
            CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK(app_said(&r, c, &a, CTL[k].said));
        }
        /* The last answer in Alice's client, read or unread, before anything more is drawn:
         * both her frames and Bob's (who sees whether she has read it) depend on it. Her
         * clock is then put at the same moment on every run, however long `app_said`
         * stepped it, so whatever it times (a read sent) has happened or not alike. */
        CHECK(app_reached(&r, c, &a));
        CHECK(ui_clock_upto(c, 300000) == 0 && ui_sync(c) == 0);

        /* The container closed: its title stays, what is inside goes; opened again, back. */
        CHECK(in_view(c, bk_id(id, sizeof id, mid, 0, -17, 0)));
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, bk_id(id, sizeof id, mid, 0, -17, 0), nm, sizeof nm) && !strcmp(nm, "Open Deploy 42") &&
                        ui_shows(c, "Deploy 42") && !ui_tree_has(c, bk_id(id, sizeof id, mid, 0, 0, -1), NULL, 0) && !ui_shows(c, "All checks"));
        CHECK(ui_check(c, "apps", "newer_blocks_closed", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, bk_id(id, sizeof id, mid, 0, -17, 0)) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_tree_has(c, bk_id(id, sizeof id, mid, 0, 0, -1), NULL, 0));
    }
    /* bob is not among those the icon button is for: everything else, not it. */
    ui_client *b = app_as(&r, "bob");
    CHECK(b != NULL);
    if (b && a.bot) {
        uint64_t mid = app_posted(r.f.d, b, a.general, a.bot, "Newer blocks");
        char id[96];
        CHECK(open_conv(b, a.general) == 0 && ui_click_id(b, "header.members") == 0 && ui_sync(b) == 0 && lands_soon(b, mid, 40));
        CHECK(in_view(b, bk_id(id, sizeof id, mid, 2, 0, 0)));
        CHECK_SCREEN(b, ui_tree_has(b, bk_id(id, sizeof id, mid, 2, 0, 0), NULL, 0) && ui_tree_has(b, bk_id(id, sizeof id, mid, 2, 0, 1), NULL, 0) &&
                        !ui_tree_has(b, bk_id(id, sizeof id, mid, 2, 1, -1), NULL, 0));
        ui_move(b, 200, 500);
        CHECK(ui_sync(b) == 0 && ui_check(b, "apps", "newer_blocks_bob", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check(c, "apps", "newer_blocks_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* The control of message `mid`'s data table (its top-level block `b`, its
 * place `ord` among that block's own) doing `op` (OCG_BK_DO_*). */
static const char *tb_id(char *out, size_t cap, uint64_t mid, int b, int ord, int op) {
    snprintf(out, cap, "blocks.%llu.%d.%d.%d", (unsigned long long)mid, b, -16 - ord, op);
    return out;
}

/* The hosts `c` shows in the table, in the order drawn, as "web3,web5,...". */
static const char *hosts_shown(ui_client *c, char *out, size_t cap) {
    char *t = ui_tree(c);
    out[0] = '\0';
    int top[16] = { 0 }, n = 0;
    char names[16][8];
    for (const char *q = t ? strstr(t, "\"name\":\"web") : NULL; q && n < 16; q = strstr(q + 1, "\"name\":\"web")) {
        int k = 0;
        for (const char *z = q + 8; *z && *z != '"' && k < 7; z++) names[n][k++] = *z;
        names[n][k] = '\0';
        const char *tp = strstr(q, "\"t\":");
        top[n] = tp ? atoi(tp + 4) : 0;
        n++;
    }
    for (int i = 0; i < n; i++)                         /* by where each is drawn */
        for (int j = i + 1; j < n; j++)
            if (top[j] < top[i]) { int tt = top[i]; top[i] = top[j]; top[j] = tt; char nn[8]; memcpy(nn, names[i], 8); memcpy(names[i], names[j], 8); memcpy(names[j], nn, 8); }
    size_t at = 0;
    for (int i = 0; i < n && at < cap; i++) at += (size_t)snprintf(out + at, cap - at, "%s%s", i ? "," : "", names[i]);
    free(t);
    return out;
}

/* table_app:
 * - A data table shows its caption, a header row and a page of rows, with "Page <n> of <m> (<rows> rows)" when there are more. (Desktop)
 * - Pressing a column's header sorts by it, numbers as numbers; pressing it again reverses the order. (Desktop)
 * - Previous and next pages; the first has no previous, the last no next. (Desktop)
 * - Filter asks for words and keeps the rows holding them, from the first page; "Nothing matches." when none does. (Desktop) */
static void test_table_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    CHECK(board_in(&r, &a) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot) {
        CHECK(open_conv(c, a.general) == 0 && ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        CHECK(app_command(&r, a.general, "/table") == 0);
        uint64_t mid = app_posted(r.f.d, c, a.general, a.bot, "Fleet table");
        CHECK(mid > 0 && lands_soon(c, mid, 40));
        char id[96], nm[160], hs[200];
        CHECK(in_view(c, tb_id(id, sizeof id, mid, 0, 0, 100)));
        /* The first page, as given. */
        CHECK_SCREEN(c, ui_shows(c, "Fleet") && ui_shows(c, "Page 1 of 3 (12 rows)") && !strcmp(hosts_shown(c, hs, sizeof hs), "web1,web2,web3,web4,web5") &&
                        ui_tree_has(c, tb_id(id, sizeof id, mid, 0, 0, 2), nm, sizeof nm) && !strcmp(nm, "Next page") &&
                        !ui_tree_has(c, tb_id(id, sizeof id, mid, 0, 0, 1), NULL, 0));
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "table", &UI_DEFAULT) == 0);
        /* Sorted by load, as numbers: 5, 7, 12, 18, 26; again, 91 first. */
        CHECK(ui_click_id(c, tb_id(id, sizeof id, mid, 0, 0, 102)) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !strcmp(hosts_shown(c, hs, sizeof hs), "web6,web2,web9,web4,web11") && ui_tree_has(c, id, nm, sizeof nm));
        CHECK(ui_click_id(c, tb_id(id, sizeof id, mid, 0, 0, 102)) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, !strcmp(hosts_shown(c, hs, sizeof hs), "web5,web12,web8,web3,web10"));
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "table_sorted", &UI_DEFAULT) == 0);
        /* The next pages, to the last, which has no next; back once. */
        CHECK(ui_click_id(c, tb_id(id, sizeof id, mid, 0, 0, 2)) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Page 2 of 3 (12 rows)") && !strcmp(hosts_shown(c, hs, sizeof hs), "web1,web7,web11,web4,web9"));
        CHECK(ui_click_id(c, tb_id(id, sizeof id, mid, 0, 0, 2)) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Page 3 of 3 (12 rows)") && !strcmp(hosts_shown(c, hs, sizeof hs), "web2,web6") &&
                        !ui_tree_has(c, tb_id(id, sizeof id, mid, 0, 0, 2), NULL, 0) && ui_tree_has(c, tb_id(id, sizeof id, mid, 0, 0, 1), NULL, 0));
        CHECK(ui_click_id(c, tb_id(id, sizeof id, mid, 0, 0, 1)) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Page 2 of 3 (12 rows)"));
        /* Filtered: the rows holding "eu", from the first page; then words nothing holds. */
        CHECK(ui_click_id(c, tb_id(id, sizeof id, mid, 0, 0, 3)) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Filter the table") && ui_shows(c, "Rows holding"));
        CHECK(field_type(c, "eu") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Page 1 of 2 (6 rows)") && !strcmp(hosts_shown(c, hs, sizeof hs), "web12,web8,web10,web4,web2"));
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "table_filtered", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, tb_id(id, sizeof id, mid, 0, 0, 3)) == 0 && ui_sync(c) == 0);
        CHECK(field_type(c, "mars") == 0 && ui_key(c, "Return", 0, 0) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Nothing matches.") && !strcmp(hosts_shown(c, hs, sizeof hs), ""));
    }
    if (c) CHECK(ui_check(c, "apps", "table_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* charts_app:
 * - A chart is drawn under its title: bars, lines or filled areas against its axes, named, or a pie, with a legend of its series or slices. (Desktop)
 * - A chart's numbers are also given as words to whoever cannot see it: each slice's share, each series' points. (Desktop) */
static void test_charts_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    CHECK(board_in(&r, &a) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot) {
        CHECK(open_conv(c, a.general) == 0 && ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        CHECK(app_command(&r, a.general, "/charts") == 0);
        uint64_t mid = app_posted(r.f.d, c, a.general, a.bot, "Charts");
        CHECK(mid > 0 && lands_soon(c, mid, 40));
        static const char *const TOP[] = { "Latency by day", "p50", "p95", "Errors", "api", "web" };
        static const char *const BOTTOM[] = { "Requests", "total", "Clients", "Mac: 3 (50%)", "Windows: 2 (33%)", "Linux: 1 (17%)" };
        for (int k = 0; k < 30; k++) { ui_wheel(c, 560, 400, 3); ui_sync(c); }
        int all = 1;
        for (size_t k = 0; k < sizeof TOP / sizeof TOP[0]; k++) { int has = ui_shows(c, TOP[k]); all = all && has; if (!has) printf("    not drawn: %s\n", TOP[k]); }
        CHECK_SCREEN(c, all);
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "charts_top", &UI_DEFAULT) == 0);
        for (int k = 0; k < 30; k++) { ui_wheel(c, 560, 400, -3); ui_sync(c); }
        all = 1;
        for (size_t k = 0; k < sizeof BOTTOM / sizeof BOTTOM[0]; k++) { int has = ui_shows(c, BOTTOM[k]); all = all && has; if (!has) printf("    not drawn: %s\n", BOTTOM[k]); }
        CHECK_SCREEN(c, all);
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "charts", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check(c, "apps", "charts_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* modal_app:
 * - An app's modal shows an alert and a rich text input among its blocks. (Desktop)
 * - What is typed in a rich text input, its line breaks kept, reaches the app as rich_text_value, as the common chat platform gives it. (Desktop) */
static void test_modal_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    CHECK(board_in(&r, &a) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot) {
        CHECK(open_conv(c, a.general) == 0 && ui_sync(c) == 0);
        CHECK(app_command(&r, a.general, "/note") == 0);
        CHECK_SCREEN(c, shows_soon(c, "Notes are posted in #general", 200) && ui_shows(c, "Note") && ui_tree_has(c, "appview.submit", NULL, 0));
        char *t = ui_tree(c);
        const char *in = t ? strstr(t, "\"id\":\"blocks.") : NULL;
        char id[96] = "";
        if (in) { int k = 0; for (const char *z = in + 6; *z && *z != '"' && k < 95; z++) id[k++] = *z; id[k] = '\0'; }
        free(t);
        CHECK(id[0] != '\0');
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "modal", &UI_DEFAULT) == 0);
        CHECK(ui_click_id(c, id) == 0 && ui_sync(c) == 0);
        CHECK(field_type(c, "Printer is jammed") == 0 && ui_key(c, "Return", 0, 1) == 0 && ui_text(c, "on floor 2") == 0);
        CHECK(ui_click_id(c, "modal.button.ok") == 0 && ui_sync(c) == 0);
        CHECK(ui_click_id(c, "appview.submit") == 0 && ui_sync(c) == 0);
        CHECK(app_said(&r, c, &a, "Note: Printer is jammed\non floor 2"));
        int closed = 0;   /* the post shown, and the modal gone once the app has answered */
        for (int k = 0; k < 100 && !closed; k++) {
            closed = ui_shows(c, "Note: Printer is jammed\\non floor 2") && !ui_shows(c, "Notes are posted in #general");
            if (!closed) { ui_clock_advance(c, 100); ui_sync(c); }
        }
        CHECK_SCREEN(c, closed);
    }
    if (c) CHECK(ui_check(c, "apps", "modal_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* home_app:
 * - An app's Home tab, opened from its bot's direct message, shows what the app publishes there: alerts, layouts with their label, containers, data tables, carousels and charts. (Desktop)
 * - A button inside a layout or a carousel on the Home tab reaches the app as block_actions from the view. (Desktop)
 * - A container on the Home tab closes, its title kept and its controls hidden. (Desktop) */
static void test_home_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    CHECK(board_in(&r, &a) == 0);
    ocw_channel_info dm;
    memset(&dm, 0, sizeof dm);
    CHECK(dm_with(&r.alice, a.bot, &dm) == 0 && dm.channel_id);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot && dm.channel_id) {
        char id[48];
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)dm.channel_id);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(conv_menu(c, dm.channel_id) == 0 && ui_sync(c) == 0);
        char nm[160];
        CHECK_SCREEN(c, ui_tree_has(c, "menu.94", nm, sizeof nm));
        CHECK(ui_click_id(c, "menu.94") == 0 && ui_sync(c) == 0);
        /* app_home_opened goes out with the deliveries' worker, a second at a time; the app answers with views.publish. */
        for (int k = 0; k < 10 && !ui_db_int(r.f.d, "SELECT COUNT(*) FROM app_views WHERE type='home'"); k++) { ui_sync(c); ui_daemon_clock(r.f.d, 1000); }
        CHECK_SCREEN(c, shows_soon(c, "Maintenance tonight at 22:00", 200) && ui_shows(c, "Status") && ui_shows(c, "Services") &&
                        ui_shows(c, "Queues") && ui_shows(c, "Runbook") && ui_shows(c, "Deploys"));
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "home", &UI_DEFAULT) == 0);
        /* Its buttons: from the view. */
        char *t = ui_tree(c);
        char refresh[96] = "", runbook[96] = "", toggle[96] = "";
        for (const char *q = t ? strstr(t, "\"id\":\"blocks.") : NULL; q; q = strstr(q + 1, "\"id\":\"blocks.")) {
            char one[96]; int k = 0;
            for (const char *z = q + 6; *z && *z != '"' && k < 95; z++) one[k++] = *z;
            one[k] = '\0';
            const char *nq = strstr(q, "\"name\":\"");
            if (!nq) continue;
            if (!strncmp(nq + 8, "Refresh\"", 8)) snprintf(refresh, sizeof refresh, "%s", one);
            else if (!strncmp(nq + 8, "Open\"", 5)) snprintf(runbook, sizeof runbook, "%s", one);
            else if (!strncmp(nq + 8, "Close Services\"", 15)) snprintf(toggle, sizeof toggle, "%s", one);
        }
        free(t);
        CHECK(refresh[0] && runbook[0] && toggle[0]);
        CHECK(ui_click_id(c, refresh) == 0 && ui_sync(c) == 0);
        CHECK(app_said(&r, c, &a, "Home refresh svc_act view"));
        CHECK(ui_click_id(c, runbook) == 0 && ui_sync(c) == 0);
        CHECK(app_said(&r, c, &a, "Home open_runbook runbook view"));
        /* Closed: the title stays, the button goes. */
        CHECK(ui_click_id(c, toggle) == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, ui_shows(c, "Services") && !ui_tree_has(c, refresh, NULL, 0) && ui_tree_has(c, toggle, nm, sizeof nm) && !strcmp(nm, "Open Services"));
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "home_closed", &UI_DEFAULT) == 0);
    }
    if (c) CHECK(ui_check(c, "apps", "home_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* narrow_app:
 * - In a narrow window a layout's items stack, each the full width, in order. (Desktop) */
static void test_narrow_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    CHECK(board_in(&r, &a) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot) {
        CHECK(open_conv(c, a.general) == 0 && ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        CHECK(app_command(&r, a.general, "/newer") == 0);
        uint64_t mid = app_posted(r.f.d, c, a.general, a.bot, "Newer blocks");
        CHECK(mid > 0 && lands_soon(c, mid, 40));
        /* Wide, the members closed: the container and the table side by side. */
        char id[96];
        int l1, t1, r1, b1, l2, t2, r2, b2;
        CHECK(in_view(c, bk_id(id, sizeof id, mid, 0, 0, -1)) && item_rect(c, id, &l1, &t1, &r1, &b1));
        CHECK(in_view(c, bk_id(id, sizeof id, mid, 0, -20, 3)) && item_rect(c, id, &l2, &t2, &r2, &b2));
        CHECK(l2 > r1);
        /* Narrow: the table under the container, as wide. */
        ui_settings s = UI_DEFAULT;
        s.w = 760;
        CHECK(ui_settings_apply(c, &s) == 0 && ui_sync(c) == 0);
        CHECK(in_view(c, bk_id(id, sizeof id, mid, 0, 0, -1)) && item_rect(c, id, &l1, &t1, &r1, &b1));
        CHECK(in_view(c, bk_id(id, sizeof id, mid, 0, -20, 3)) && item_rect(c, id, &l2, &t2, &r2, &b2));
        if (!(t2 > b1 && l2 < r1)) printf("    narrow: %d,%d-%d,%d then %d,%d-%d,%d\n", l1, t1, r1, b1, l2, t2, r2, b2);
        CHECK_SCREEN(c, t2 > b1 && l2 < r1);   /* under it, no longer beside it */
        ui_move(c, 100, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "narrow", &s) == 0);
        CHECK(ui_check(c, "apps", "narrow_app_end", &s) == 0);   /* where the flow ends */
    }
    room_close(&r);
}

/* wasm_app:
 * - An app in WebAssembly posts newer blocks, which the desktop client draws as it draws any app's: a layout holding a container and a data table, feedback buttons, a task card. (Desktop)
 * - A press on a WebAssembly app's button, nested in a container in a layout, or on its feedback buttons, runs the module with block_actions naming the element, its block and its value. (Desktop)
 * - The same module answers its other commands. (Desktop) */
static void test_wasm_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    CHECK(builds_in(&r, &a) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot) {
        CHECK(open_conv(c, a.general) == 0 && ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        CHECK(app_command(&r, a.general, "/board") == 0);
        uint64_t mid = app_posted(r.f.d, c, a.general, a.bot, "Build board");
        CHECK(mid > 0 && lands_soon(c, mid, 40));
        char id[96], nm[160];
        CHECK(in_view(c, bk_id(id, sizeof id, mid, 0, 0, -1)));
        CHECK_SCREEN(c, ui_shows(c, "Build board") && ui_shows(c, "Build 7") && ui_shows(c, "Targets") && ui_shows(c, "wasm32") &&
                        ui_shows(c, "Link") && ui_shows(c, "48 kB module") &&
                        ui_tree_has(c, bk_id(id, sizeof id, mid, 0, 0, -1), nm, sizeof nm) && !strcmp(nm, "Ship") &&
                        ui_tree_has(c, bk_id(id, sizeof id, mid, 1, 0, 0), nm, sizeof nm) && !strcmp(nm, "Helpful") &&
                        ui_tree_has(c, bk_id(id, sizeof id, mid, 1, 0, 1), nm, sizeof nm) && !strcmp(nm, "Not helpful"));
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "wasm_board", &UI_DEFAULT) == 0);
        static const struct { int b, el, opt; const char *said; } PRESS[] = {
            { 0, 0, -1, "WebAssembly pressed w_ship wact ship" },
            { 1, 0, 1, "WebAssembly pressed w_rate wfb down" },
            { 1, 0, 0, "WebAssembly pressed w_rate wfb up" },
        };
        for (size_t k = 0; k < sizeof PRESS / sizeof PRESS[0]; k++) {
            CHECK(in_view(c, bk_id(id, sizeof id, mid, PRESS[k].b, PRESS[k].el, PRESS[k].opt)) && ui_click_id(c, id) == 0 && ui_sync(c) == 0);
            CHECK(app_said(&r, c, &a, PRESS[k].said));
        }
        CHECK_SCREEN(c, shows_soon(c, "WebAssembly pressed w_rate wfb up", 100));
        /* Its other command, answered as before. */
        CHECK(app_command(&r, a.general, "/ping") == 0 && app_said(&r, c, &a, "Hello from WebAssembly"));
    }
    if (c) CHECK(ui_check(c, "apps", "wasm_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

/* ---- an external app, over the Web API ------------------------------------------- */

static const char EXT_MF[] = "{\"schema\":1,\"id\":\"status\",\"name\":\"Status\",\"description\":\"Posts the fleet's status.\","
    "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\","
    "\"delivery\":\"http\",\"urls\":{\"events\":\"https://me.example/events\",\"commands\":\"https://me.example/commands\"},"
    "\"scopes\":[\"chat:write\",\"channels:history\"]}";

static char g_api[131072];

/* The Web API's `method` with `body` (JSON) under the bot token: the status, the answer in g_api. */
static int api(room *r, const char *tok, const char *method, const char *body) {
    char path[96], hdr[300];
    snprintf(path, sizeof path, "/api/%s", method);
    snprintf(hdr, sizeof hdr, "Authorization: Bearer %s\r\n", tok);
    return ui_http(r->f.d, "POST", path, hdr, "application/json; charset=utf-8", body, g_api, sizeof g_api);
}

/* http_app:
 * - An external app posts newer blocks with chat.postMessage, and the desktop client draws them. (Desktop)
 * - Blocks a message may not carry are refused as invalid_blocks, the reason named. (Server)
 * - chat.update replaces a message's blocks, and the client redraws them. (Desktop)
 * - conversations.history gives back a message's blocks as posted. (Server)
 * - views.publish puts newer blocks in a person's Home tab, which the client shows; a block the Home tab may not hold is refused with the reason in response_metadata. (Desktop) */
static void test_http_app(void) {
    room r;
    CHECK(room_open(&r, NULL) == 0);
    if (!r.f.d) return;
    app_t a;
    char tok[160] = "";
    a.general = (uint64_t)ui_db_int(r.f.d, "SELECT id FROM channels WHERE name='general'");
    CHECK(app_install(&r, EXT_MF, NULL, NULL, 0, &a.install, &a.bot, tok, sizeof tok) == 0 && tok[0] && app_into(&r, a.general, a.bot) == 0);
    ui_client *c = app_as(&r, "alice");
    CHECK(c != NULL);
    if (c && a.bot && tok[0]) {
        CHECK(open_conv(c, a.general) == 0 && ui_click_id(c, "header.members") == 0 && ui_sync(c) == 0);
        static char body[16384];
        /* Posted: the client draws the table. */
        snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"text\":\"Fleet table\",\"blocks\":%s}", (unsigned long long)a.general, TABLE);
        CHECK(api(&r, tok, "chat.postMessage", body) == 200 && strstr(g_api, "\"ok\":true"));
        char ts[40] = "";
        const char *tp = strstr(g_api, "\"ts\":\"");
        if (tp) { int k = 0; for (tp += 6; *tp && *tp != '"' && k < 39; tp++) ts[k++] = *tp; ts[k] = '\0'; }
        CHECK(ts[0] != '\0');
        uint64_t mid = app_posted(r.f.d, c, a.general, a.bot, "Fleet table");
        CHECK(mid > 0 && lands_soon(c, mid, 40));
        CHECK_SCREEN(c, shows_soon(c, "Page 1 of 3 (12 rows)", 40) && ui_shows(c, "Fleet") && ui_shows(c, "web5"));
        /* Refused: an alert, which only a view may hold. */
        snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"text\":\"x\",\"blocks\":[{\"type\":\"alert\",\"text\":{\"type\":\"plain_text\",\"text\":\"Hi\"}}]}",
                 (unsigned long long)a.general);
        CHECK(api(&r, tok, "chat.postMessage", body) == 200 && strstr(g_api, "\"error\":\"invalid_blocks\"") &&
              strstr(g_api, "blocks[0]: alert is not allowed in a message"));
        /* Updated: the charts in its place. */
        snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"ts\":\"%s\",\"text\":\"Charts\",\"blocks\":%s}", (unsigned long long)a.general, ts, CHARTS);
        CHECK(api(&r, tok, "chat.update", body) == 200 && strstr(g_api, "\"ok\":true"));
        CHECK_SCREEN(c, shows_soon(c, "Latency by day", 60) && !ui_shows(c, "Page 1 of 3 (12 rows)"));
        ui_move(c, 200, 500);
        CHECK(ui_sync(c) == 0 && ui_check(c, "apps", "http_updated", &UI_DEFAULT) == 0);
        /* Read back as posted. */
        snprintf(body, sizeof body, "{\"channel\":\"C%llu\",\"limit\":5}", (unsigned long long)a.general);
        CHECK(api(&r, tok, "conversations.history", body) == 200 && strstr(g_api, "\"ok\":true") &&
              strstr(g_api, "\"type\":\"data_visualization\"") && strstr(g_api, "\"title\":\"Latency by day\""));
        /* The Home tab: published, then shown; a plan refused there. */
        snprintf(body, sizeof body, "{\"user_id\":\"U%llu\",\"view\":%s}", (unsigned long long)r.alice.id, HOME);
        CHECK(api(&r, tok, "views.publish", body) == 200 && strstr(g_api, "\"ok\":true"));
        snprintf(body, sizeof body, "{\"user_id\":\"U%llu\",\"view\":{\"type\":\"home\",\"blocks\":[{\"type\":\"plan\",\"title\":\"P\","
                 "\"tasks\":[{\"task_id\":\"1\",\"title\":\"T\",\"status\":\"complete\"}]}]}}", (unsigned long long)r.alice.id);
        CHECK(api(&r, tok, "views.publish", body) == 200 && strstr(g_api, "\"error\":\"invalid_arguments\"") &&
              strstr(g_api, "\"response_metadata\":{\"messages\":[\"[ERROR] view.blocks[0]: plan is not allowed in the Home tab\"]}"));
        ocw_channel_info dm;
        memset(&dm, 0, sizeof dm);
        CHECK(dm_with(&r.alice, a.bot, &dm) == 0 && dm.channel_id);
        char id[48];
        snprintf(id, sizeof id, "conv.%llu", (unsigned long long)dm.channel_id);
        for (int k = 0; k < 40 && !ui_tree_has(c, id, NULL, 0); k++) { ui_sync(c); ui_clock_advance(c, 0); }
        CHECK(conv_menu(c, dm.channel_id) == 0 && ui_sync(c) == 0 && ui_click_id(c, "menu.94") == 0 && ui_sync(c) == 0);
        CHECK_SCREEN(c, shows_soon(c, "Maintenance tonight at 22:00", 100) && ui_shows(c, "Services") && ui_shows(c, "Queues"));
    }
    if (c) CHECK(ui_check(c, "apps", "http_app_end", &UI_DEFAULT) == 0);   /* where the flow ends */
    room_close(&r);
}

int run_apps_tests(void) {
    printf("apps: Block Kit's newer blocks drawn and used, through apps in JavaScript and WebAssembly\n");
    if (ui_baseline_ready() != 0) { failures++; return failures; }
    FLOW(newer_blocks_app);
    FLOW(table_app);
    FLOW(charts_app);
    FLOW(modal_app);
    FLOW(home_app);
    FLOW(narrow_app);
    FLOW(wasm_app);
    FLOW(http_app);
    return failures;
}
