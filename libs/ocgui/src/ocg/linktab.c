/*
 * OpenChime GUI — a bookmark shown as a tab (linktab.h).
 */

#include "ocg/linktab.h"

#include <stdio.h>
#include <string.h>

#include "ocg/dispatch.h"
#include "ocg/draw.h"

static ocg_rectf g_open;

static int shown_ix(void) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = m && ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    for (uint16_t i = 0; c && i < c->n_bookmarks; i++)
        if (c->bookmarks[i].as_tab && c->bookmarks[i].id == ocg_ui_tab_link()) return i;
    return -1;
}

void ocg_linktab_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    g_open = ocg_draw_rf(0, 0, 0, 0);
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    const oca_bookmark *b = ocg_ui_tab_bookmark(c, ocg_ui_tab_link());
    if (!b) return;
    int where = ocg_ui_link_where(b->address);
    float w = OCG_UIS(460);
    if (w > reg.right - reg.left - 48) w = reg.right - reg.left - 48;
    ocg_rectf card = ocg_draw_rf(reg.left + 24, reg.top + 24, reg.left + 24 + w, reg.top + 24 + OCG_UIS(where == OCG_LINK_UNSEEN ? 76 : 128));
    ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_SIDEBAR);
    ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    float x = card.left + 16, y = card.top + 12, r = card.right - 16;
    ocg_draw_text(rt, b->title, ocg_draw_ui_b(), ocg_draw_rf(x, y, r, y + OCG_UIS(24)), OCG_COL_TEXT);
    y += OCG_UIS(26);
    const char *why = where == OCG_LINK_UNSEEN ? "You don't have access to this message."
                    : where == OCG_LINK_HERE   ? "Open the message to read it here."      /* closed since the tab was chosen */
                                               : "This message is in another workspace.";
    ocg_draw_text(rt, why, ocg_draw_meta(), ocg_draw_rf(x, y, r, y + OCG_UIS(22)), OCG_COL_MUTED);
    ocg_draw_control("linktab.why", why, ocg_draw_rf(x, y, r, y + OCG_UIS(22)));
    if (where == OCG_LINK_UNSEEN) return;   /* nothing to open */
    y += OCG_UIS(34);
    float bw = ocg_draw_text_width("Open", ocg_draw_ui()) + OCG_UIS(36);
    g_open = ocg_draw_rf(x, y, x + bw, y + OCG_UIS(32));
    ocg_draw_fill_round(rt, g_open, OCG_R_CONTROL, OCG_COL_ACCENT);
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "Open", ocg_draw_ui(), ocg_draw_rf(g_open.left, g_open.top + OCG_UIS(5), g_open.right, g_open.bottom), OCG_COL_ON_ACCENT);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
    ocg_draw_control("linktab.open", "Open", g_open);
}

int ocg_linktab_click(ocg_window *hwnd, float x, float y) {
    if (!ocg_draw_in_rect(g_open, x, y)) return 0;
    const oca_model *m = ocg_ui_model();
    const oca_bookmark *b = m ? ocg_ui_tab_bookmark(oca_model_channel((oca_model *)m, ocg_ui_sel()), ocg_ui_tab_link()) : NULL;
    if (b && ocg_ui_link_where(b->address) == OCG_LINK_HERE) ocg_ui_select_link_tab(b->id);
    else ocg_dispatch_bookmark_open(hwnd, shown_ix());
    return 1;
}
