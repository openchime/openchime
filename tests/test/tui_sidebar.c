/* The terminal client's sidebar rows (libs/octui/src/ocui/sidebar.h): a header
 * for every section the core has, by its own name -- the workspace's pins and
 * its folders too -- its unread count folded or not, its sort and filter while
 * it is selected, and each conversation once, at its place in the model. */
#include "check.h"
#include "ocui/sidebar.h"

#include <stdlib.h>
#include <string.h>

static void chan(oca_model *m, uint64_t id, const char *name) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = id; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup(name); e.server_time = 100 + id;
    oca_model_apply(m, &e); free(e.body);
}
static int header(const ocui_sb_row *rows, int n, const char *name) {
    for (int i = 0; i < n; i++) if (rows[i].header && !strcmp(rows[i].name, name)) return i;
    return -1;
}
static int says(const ocui_sb_row *rows, int i, const oca_sidebar_opts *o, int selected, const char *want) {
    char t[160] = "";
    if (i >= 0) ocui_sidebar_header(&rows[i], o, selected, t, sizeof t);
    return !strcmp(t, want);
}

static void test_tui_sidebar(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    chan(&m, 10, "builds"); chan(&m, 11, "deploys"); chan(&m, 12, "general"); chan(&m, 13, "news"); chan(&m, 14, "star"); chan(&m, 15, "mine");
    oca_ev e; memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    e.body = strdup("pinned_channels\x1f" "13\x1e" "sidebar_folder_1\x1f" "Engineering:11,10\x1e" "sidebar_folder_16\x1f" "Design:12\x1e");
    oca_model_apply(&m, &e); free(e.body);
    oca_sidebar_opts o; oca_sidebar_opts_defaults(&o);
    CHECK(oca_sidebar_toggle_star(&o, 14) == 1);
    int mine = oca_sidebar_section_add(&o, "Mine");
    CHECK(mine >= 0 && oca_sidebar_assign(&o, 15, mine));
    oca_model_channel(&m, 10)->unread = 3;
    oca_model_channel(&m, 13)->unread = 1;

    ocui_sb_row rows[64];
    int n = ocui_sidebar_build(&m, &o, rows, 64);
    int pin = header(rows, n, "Pinned"), st = header(rows, n, "Starred"), my = header(rows, n, "Mine");
    int en = header(rows, n, "Engineering"), de = header(rows, n, "Design"), ch = header(rows, n, "Channels"), dm = header(rows, n, "Direct messages");
    CHECK(pin == 0 && st > pin && my > st && en > my && de > en && ch > de && dm > ch);
    CHECK(says(rows, pin, &o, 0, "\xe2\x96\xbe Pinned (1)") && says(rows, en, &o, 0, "\xe2\x96\xbe Engineering (3)"));
    CHECK(says(rows, de, &o, 0, "\xe2\x96\xbe Design") && says(rows, ch, &o, 0, "\xe2\x96\xbe Channels"));
    /* The folder's own order, each row its channel. */
    CHECK(en >= 0 && en + 2 < n && m.channels[rows[en + 1].idx].channel_id == 11 && m.channels[rows[en + 2].idx].channel_id == 10 &&
          rows[en + 1].group == rows[en].group);
    int times = 0;
    for (int i = 0; i < n; i++) times += !rows[i].header && m.channels[rows[i].idx].channel_id == 12;
    CHECK(times == 1 && n == 7 + 6);
    /* Selected: a section's sort and filter; not for what the workspace ordered. */
    oca_sb_set_sort(&o, OCA_SB_CHANNELS, OCA_SB_SORT_RECENT);
    CHECK(says(rows, ch, &o, 1, "\xe2\x96\xbe Channels  [recent]") && says(rows, en, &o, 1, "\xe2\x96\xbe Engineering (3)") &&
          says(rows, pin, &o, 1, "\xe2\x96\xbe Pinned (1)"));
    /* Folded: the header alone, its count still said. */
    oca_sb_set_collapsed(&o, rows[en].group, 1);
    n = ocui_sidebar_build(&m, &o, rows, 64);
    en = header(rows, n, "Engineering");
    CHECK(en >= 0 && en + 1 < n && rows[en + 1].header && says(rows, en, &o, 0, "\xe2\x96\xb8 Engineering (3)"));
    CHECK(ocui_sidebar_build(&m, &o, rows, 3) == 3);
    oca_model_free(&m);
}

int run_tui_sidebar_tests(void) {
    printf("test_tui_sidebar: the terminal client's sidebar rows -- every section by its name, the workspace's pins and folders "
           "too, its unread count folded or not, its sort and filter while selected\n");
    test_tui_sidebar();
    return failures;
}
