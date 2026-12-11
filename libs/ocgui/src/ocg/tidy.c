/* Tidying up channels not visited in a while (REQ-031): a prompt at most once
 * a session, snoozed for a month by Later, and a list of the channels, all
 * ticked, to leave or mute together. */
#include "ocg/tidy.h"
#include "ocg/composer.h"
#include "ocg/modal.h"
#include "ocg/ui.h"
#include "oca/client.h"
#include "oca/model.h"
#include "ocs/clock.h"
#include "ocs/port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The list is one form: a tick box a channel, and the choice below them. */
#define TIDY_MAX (OCG_FORM_MAX_FIELDS - 1)

static oca_client *g_offered_to;   /* the session it was offered in: at most once each */

static uint64_t snoozed_until(const oca_model *m) {
    const char *v = oca_model_setting(m, OCA_TIDY_SNOOZE_KEY);
    return v ? strtoull(v, NULL, 10) : 0;
}

void ocg_tidy_tick(ocg_window *hwnd) {
    oca_client *c = ocg_ui_client();
    const oca_model *m = ocg_ui_model();
    if (!c || !m || !m->authed || g_offered_to == c) return;
    /* Both the list and the snooze must be in before deciding. */
    if (!m->visits_known || !m->settings_synced || ocg_ui_modal_open()) return;
    uint64_t now = ocs_clock_wall_ms();
    g_offered_to = c;
    if (now < snoozed_until(m) || !oca_model_tidy_candidates(m, now, NULL, 0)) return;
    ocg_modal_confirm_open(hwnd, OCG_CONF_TIDY, 0, "Tidy up channels?",
                           "You have some channels you haven't visited in a while. Ready to clean them up?",
                           "Tidy up");
}

void ocg_tidy_later(void) {
    char v[32];
    snprintf(v, sizeof v, "%llu", (unsigned long long)(ocs_clock_wall_ms() + OCA_TIDY_SNOOZE_MS));
    oca_client_set_setting(ocg_ui_client(), OCA_TIDY_SNOOZE_KEY, v);
}

void ocg_tidy_open(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    uint64_t ids[TIDY_MAX];
    size_t n = oca_model_tidy_candidates(m, ocs_clock_wall_ms(), ids, TIDY_MAX);
    if (n > TIDY_MAX) n = TIDY_MAX;   /* the longest unvisited first */
    if (!n) return;
    /* Copied out: the form pumps the loop, and the model may change under it. */
    static char labels[TIDY_MAX][96], hints[TIDY_MAX][64];
    static ocg_text_field f[TIDY_MAX + 1];
    memset(f, 0, sizeof f);
    for (size_t i = 0; i < n; i++) {
        const oca_channel *ch = oca_model_channel((oca_model *)m, ids[i]);
        snprintf(labels[i], sizeof labels[i], "#%s", ch && ch->name ? ch->name : "channel");
        time_t t = (time_t)((ch ? ch->last_visit : 0) / 1000);
        struct tm tv;
        char day[40] = "";
        if (ocs_localtime_r(&t, &tv)) strftime(day, sizeof day, "%x", &tv);
        snprintf(hints[i], sizeof hints[i], "Last visited %s", day);
        f[i].kind = OCG_FF_CHECK; f[i].label = labels[i]; f[i].hint = hints[i];
        snprintf(f[i].value, sizeof f[i].value, "1");
    }
    f[n].kind = OCG_FF_CHOICE; f[n].label = "For the ticked channels"; f[n].hint = "Leave|Mute";
    snprintf(f[n].value, sizeof f[n].value, "0");
    if (!ocg_modal_form_dialog(hwnd, "Tidy up channels", f, (int)n + 1)) return;
    int mute = atoi(f[n].value) == 1;
    for (size_t i = 0; i < n; i++) {
        if (atoi(f[i].value) != 1) continue;
        if (mute) oca_client_set_mute(ocg_ui_client(), ids[i], 1, 0);
        else      oca_client_leave_channel(ocg_ui_client(), ids[i]);
    }
}
