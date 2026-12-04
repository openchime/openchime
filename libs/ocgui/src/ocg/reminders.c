/* Reminders: when a reminder is due, and the reminder menu. */

#include "ocg/reminders.h"
#include "ocg/menu.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

void ocg_reminders_menu_open(ocg_window *hwnd, uint64_t mid, uint64_t chan, float x, float y, uint64_t current) {
    ocg_menu_n_mi_set(0);
    if (current) {
        char when[64], lbl[96];
        time_t t = (time_t)(current / 1000);
        struct tm tv;
        if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, "%a %d %b, %H:%M", &tv);
        else snprintf(when, sizeof when, "set");
        snprintf(lbl, sizeof lbl, "REMINDER: %s", when);
        OCG_MI_SECTION(lbl);
    } else OCG_MI_SECTION("REMIND ME");
    OCG_MI_ITEM(115, "In 20 minutes");
    OCG_MI_ITEM(116, "In 1 hour");
    OCG_MI_ITEM(117, "Tomorrow at 9:00");
    OCG_MI_ITEM(118, "Next Monday at 9:00");
    OCG_MI_ITEM(119, "At a time\xE2\x80\xA6");
    if (current) OCG_MI_ITEM_D(120, "Clear reminder");
    ocg_ui_menu_set(OCG_MENU_MSG); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(240);
    ocg_menu_target_set(mid); ocg_menu_target2_set(chan);
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
    if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
    ocg_ui_invalidate();
}

void ocg_reminders_set(uint64_t mid, uint64_t at) {
    if (!ocg_ui_client() || !mid || !at) return;
    oca_client_set_reminder(ocg_ui_client(), mid, at);
    char when[64], note[96];
    time_t t = (time_t)(at / 1000);
    struct tm tv;
    if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, "%a %d %b at %H:%M", &tv);
    else snprintf(when, sizeof when, "then");
    snprintf(note, sizeof note, "Saved. You'll be reminded %s.", when);
    ocg_feedback_confirm(note);
}
