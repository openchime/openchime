/* The first-run tour (tour.h). */

#include "ocg/tour.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ocg/a11y.h"
#include "ocg/composer.h"
#include "ocg/header.h"
#include "ocg/keys.h"
#include "ocg/platform.h"
#include "ocg/search.h"
#include "ocg/ui.h"

static int       g_step = -1;          /* -1: not showing */
static int       g_asked;              /* the first run's tour has been decided this run */
static ocg_rectf g_next, g_skip;

static const struct { const char *title, *text; } STEPS[OCG_TOUR_STEPS] = {
    { "Your conversations",
      "Channels and direct messages are listed here. A bold name has something you have not read." },
    { "The message box",
      "Write here and press Enter to send. Attach files, record a video or talk instead of typing from the buttons below it." },
    { "Search",
      "Find any message you can read. Ctrl+K jumps to any conversation or action." },
};

/* What each step points at, this frame. */
static ocg_rectf target(int step, float W, float H) {
    (void)W;
    if (step == 0) return ocg_draw_rf(OCG_RAIL_W, OCG_UIS(48), OCG_RAIL_W + OCG_SIDEBAR_W, H - OCG_UIS(8));
    if (step == 1) return ocg_composer_ed_box();
    return ocg_search_top_box();
}

int ocg_tour_open(void) { return g_step >= 0; }

void ocg_tour_start(void) {
    g_step = 0;
    g_asked = 1;
    ocg_a11y_announce(STEPS[0].title);
    ocg_ui_invalidate();
}

static void finish(void) {
    g_step = -1;
    if (ocg_ui_client()) oca_client_set_setting(ocg_ui_client(), OCG_TOUR_SETTING, "1");
    ocg_ui_invalidate();
}

static void next(void) {
    if (g_step < 0) return;
    if (++g_step >= OCG_TOUR_STEPS) { finish(); return; }
    ocg_a11y_announce(STEPS[g_step].title);
    ocg_ui_invalidate();
}

void ocg_tour_tick(const oca_model *m) {
    if (g_asked || g_step >= 0 || !m || !m->authed || !m->settings_synced) return;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (ocg_plat_harness_active()) {
        const char *on = getenv("OPENCHIME_DEV_HARNESS_TOUR");
        if (!on || strcmp(on, "on")) { g_asked = 1; return; }
    }
#endif
    g_asked = 1;
    const char *done = oca_model_setting(m, OCG_TOUR_SETTING);
    if (!done || !done[0]) ocg_tour_start();
}

int ocg_tour_click(float x, float y) {
    if (g_step < 0) return 0;
    if (ocg_draw_in_rect(g_next, x, y)) { next(); return 1; }
    if (ocg_draw_in_rect(g_skip, x, y)) { finish(); return 1; }
    return 1;                              /* the tour is in front: nothing behind it is clicked */
}

int ocg_tour_key(int key) {
    if (g_step < 0) return 0;
    if (key == OCG_KEY_ESCAPE) { finish(); return 1; }
    if (key == OCG_KEY_RETURN) { next(); return 1; }
    return 0;
}

void ocg_tour_draw(ocg_gfx *rt, float W, float H) {
    g_next = g_skip = ocg_draw_rf(0, 0, 0, 0);
    if (g_step < 0) return;
    ocg_rectf t = target(g_step, W, H);
    ocg_gfx_fill(rt, ocg_draw_gr(ocg_draw_rf(0, -OCG_TOPBAR_H, W, H)), 0x000000, 0.35f);
    if (t.right > t.left) ocg_draw_stroke_round(rt, t, OCG_R_CONTROL, OCG_COL_ACCENT, 2.0f);
    /* The card: beside its target, inside the window. */
    float cw = OCG_UIS(320);
    float tw = cw - 32, th = ocg_draw_text_height(STEPS[g_step].text, ocg_draw_meta_w(), tw);
    float ch = OCG_UIS(40) + th + OCG_UIS(58);
    float cx = t.right + OCG_UIS(16), cy = t.top;
    if (g_step == 1) { cx = t.left; cy = t.top - ch - OCG_UIS(16); }         /* above the message box */
    if (g_step == 2) { cx = (t.left + t.right) / 2 - cw / 2; cy = t.bottom + OCG_UIS(16); }   /* under search */
    if (cx + cw > W - 8) cx = W - 8 - cw;
    if (cx < 8) cx = 8;
    if (cy + ch > H - 8) cy = H - 8 - ch;
    if (cy < 8 - OCG_TOPBAR_H) cy = 8 - OCG_TOPBAR_H;
    ocg_rectf card = ocg_draw_rf(cx, cy, cx + cw, cy + ch);
    ocg_draw_fill_round(rt, card, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, card, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
    char step[32];
    snprintf(step, sizeof step, "%d of %d", g_step + 1, OCG_TOUR_STEPS);
    ocg_draw_text(rt, STEPS[g_step].title, ocg_draw_ui_b(), ocg_draw_rf(cx + 16, cy + 12, cx + cw - 70, cy + 36), OCG_COL_TEXT);
    ocg_draw_meta()->align = ST_ALIGN_RIGHT;
    ocg_draw_text(rt, step, ocg_draw_meta(), ocg_draw_rf(cx + 16, cy + 14, cx + cw - 16, cy + 34), OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    ocg_draw_text(rt, STEPS[g_step].text, ocg_draw_meta_w(), ocg_draw_rf(cx + 16, cy + OCG_UIS(40), cx + 16 + tw, cy + OCG_UIS(40) + th), OCG_COL_TEXT);
    const char *nl = g_step == OCG_TOUR_STEPS - 1 ? "Done" : "Next";
    float bh = OCG_UIS(30), nw = ocg_draw_text_width(nl, ocg_draw_ui()) + OCG_UIS(28), sw = ocg_draw_text_width("Skip", ocg_draw_ui()) + OCG_UIS(28);
    g_next = ocg_draw_rf(cx + cw - 16 - nw, cy + ch - 12 - bh, cx + cw - 16, cy + ch - 12);
    g_skip = ocg_draw_rf(g_next.left - 8 - sw, g_next.top, g_next.left - 8, g_next.bottom);
    ocg_draw_fill_round(rt, g_next, OCG_R_CONTROL, OCG_COL_ACCENT);
    ocg_draw_stroke_round(rt, g_skip, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, nl, ocg_draw_ui(), ocg_draw_rf(g_next.left, g_next.top + 5, g_next.right, g_next.bottom), OCG_COL_ON_ACCENT);
    ocg_draw_text(rt, "Skip", ocg_draw_ui(), ocg_draw_rf(g_skip.left, g_skip.top + 5, g_skip.right, g_skip.bottom), OCG_COL_TEXT);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
    char nm[200];
    snprintf(nm, sizeof nm, "%s: %s", STEPS[g_step].title, STEPS[g_step].text);
    ocg_draw_control("tour.card", nm, card);
    ocg_draw_control("tour.next", nl, g_next);
    ocg_draw_control("tour.skip", "Skip the tour", g_skip);
    ocg_ui_invalidate();
}
