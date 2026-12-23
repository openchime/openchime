/* The workspace checklist (checklist.h). */

#include "ocg/checklist.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocg/prefs.h"
#include "oca/onboarding.h"

static const char *const STEP[OCG_CHECKLIST_STEPS] = {
    "Create a channel", "Invite someone", "Post a message", "Set your profile picture",
    "Turn on notifications",
};
/* What a screen reader says of each, where the line has no room to. */
static const char *const STEP_SAID[OCG_CHECKLIST_STEPS] = {
    "Create a channel", "Invite someone", "Post a message", "Set your profile picture",
    "Turn on notifications on this device",
};

static ocg_rectf g_close;

/* 1 when it was put away for good (OCG_CHECKLIST_DONE_KEY "1"); `bits`, the
 * steps seen (OCG_CHECKLIST_KEY "s:<bits>"). */
static int kept_of(const oca_model *m, unsigned *bits) {
    const char *d = m ? oca_model_setting(m, OCG_CHECKLIST_DONE_KEY) : NULL;
    const char *v = m ? oca_model_setting(m, OCG_CHECKLIST_KEY) : NULL;
    *bits = 0;
    if (d && !strcmp(d, "1")) return 1;
    if (v && !strncmp(v, "s:", 2)) *bits = (unsigned)strtoul(v + 2, NULL, 10);
    return 0;
}

static unsigned all_steps(void) { return (1u << OCG_CHECKLIST_STEPS) - 1; }

static int shown(const oca_model *m, unsigned *steps) {
    unsigned kept;
    if (!m || !m->authed || ocg_ui_self_role(m) < OCW_ROLE_ADMIN || kept_of(m, &kept)) return 0;
    *steps = oca_setup_steps(m, ocg_prefs_pref_notify() != OCG_NOTIFY_OFF, kept);
    if ((*steps & all_steps()) == all_steps()) return 0;
    /* What it has seen it keeps: a channel deleted later does not untick it. */
    static oca_client *told; static unsigned what;      /* said once: this is asked at every frame */
    if (*steps != kept && ocg_ui_client() && (told != ocg_ui_client() || what != *steps)) {
        told = ocg_ui_client(); what = *steps;
        char v[24];
        snprintf(v, sizeof v, "s:%u", *steps & all_steps());
        oca_client_set_setting(ocg_ui_client(), OCG_CHECKLIST_KEY, v);
    }
    return 1;
}

float ocg_checklist_h(const oca_model *m) {
    unsigned s;
    return shown(m, &s) ? 60.0f + OCG_CHECKLIST_STEPS * 24.0f + 12.0f : 0.0f;
}

void ocg_checklist_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf r) {
    g_close = ocg_draw_rf(0, 0, 0, 0);
    unsigned s;
    if (!shown(m, &s)) return;
    int done = 0;
    for (int i = 0; i < OCG_CHECKLIST_STEPS; i++) if (s & (1u << i)) done++;
    ocg_rectf box = ocg_draw_rf(r.left + 8, r.top + 4, r.right - 8, r.bottom - 6);
    ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    char head[64];
    snprintf(head, sizeof head, "%d of %d done", done, OCG_CHECKLIST_STEPS);
    ocg_draw_text(rt, "Set up your workspace", ocg_draw_ui_b(), ocg_draw_rf(box.left + 12, box.top + 8, box.right - 30, box.top + 28),
                  OCG_COL_TEXT);
    ocg_draw_text(rt, head, ocg_draw_meta(), ocg_draw_rf(box.left + 12, box.top + 30, box.right - 12, box.top + 48), OCG_COL_MUTED);
    g_close = ocg_draw_rf(box.right - 28, box.top + 6, box.right - 6, box.top + 28);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "\xC3\x97", ocg_draw_ui(), g_close, OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    {
        char an[96];
        snprintf(an, sizeof an, "Set up your workspace, %d of %d done", done, OCG_CHECKLIST_STEPS);
        ocg_draw_control("checklist", an, ocg_draw_rf(box.left, box.top, box.right - 30, box.top + 30));
        ocg_draw_control("checklist.dismiss", "Hide the setup checklist", g_close);
    }
    float y = box.top + 52;
    for (int i = 0; i < OCG_CHECKLIST_STEPS; i++) {
        int on = (s & (1u << i)) != 0;
        ocg_draw_text(rt, on ? "\xE2\x9C\x93" : "\xE2\x97\x8B", ocg_draw_ui(), ocg_draw_rf(box.left + 12, y, box.left + 30, y + 20),
                      on ? OCG_COL_ACCENT : OCG_COL_FAINT);
        ocg_draw_text(rt, STEP[i], ocg_draw_meta(), ocg_draw_rf(box.left + 34, y + 2, box.right - 8, y + 20),
                      on ? OCG_COL_FAINT : OCG_COL_TEXT);
        char aid[32], an[96];
        snprintf(aid, sizeof aid, "checklist.step.%d", i);
        snprintf(an, sizeof an, "%s, %s", STEP_SAID[i], on ? "done" : "not done");
        ocg_draw_control(aid, an, ocg_draw_rf(box.left + 8, y, box.right - 8, y + 22));
        y += 24;
    }
}

int ocg_checklist_click(float x, float y) {
    if (!ocg_draw_in_rect(g_close, x, y)) return 0;
    if (ocg_ui_client()) oca_client_set_setting(ocg_ui_client(), OCG_CHECKLIST_DONE_KEY, "1");
    g_close = ocg_draw_rf(0, 0, 0, 0);
    ocg_ui_invalidate();
    return 1;
}
