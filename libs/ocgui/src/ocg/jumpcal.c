/* Jump to date: the calendar card and landing on the day. */

#include "ocg/jumpcal.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/summary.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

static uint64_t  g_jc_cid;

static uint64_t  g_jc_parent;

static int       g_jc_vy;             /* the month on view: year, 0-11 */

static int       g_jc_vm;

static int       g_jc_y;       /* the day picked; g_jc_d 0 for none */

static int       g_jc_m;

static int       g_jc_d;

static ocg_field    *g_jc_edit;

static ocg_rectf     g_jc_erect;

static ocg_rectf     g_jc_prev;

static ocg_rectf     g_jc_next;

static ocg_calday    g_jc_days[42];

static int       g_n_jc_days;

static const char *g_jc_err;

/* Jump to a date: the conversation, the thread in it (0 for the main scroll)
 * and the local midnight asked for, until the daemon's answer (the model's
 * found_seq past g_found_seen) is opened. The date dividers drawn this frame,
 * each its day, so a click on one offers it. */
static uint64_t  g_date_cid;

static uint64_t  g_date_parent;

/* Jump to a date: the conversation, the thread in it (0 for the main scroll)
 * and the local midnight asked for, until the daemon's answer (the model's
 * found_seq past g_found_seen) is opened. The date dividers drawn this frame,
 * each its day, so a click on one offers it. */
static uint64_t  g_date_day;

static uint32_t  g_found_seen;

static uint64_t  g_thr_jump_deadline;

void ocg_jumpcal_jump_menu_open(ocg_window *hwnd, uint64_t cid, uint64_t parent, float x, float y) {
    if (!cid) return;
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("JUMP TO");
    OCG_MI_ITEM(41, "Today");
    OCG_MI_ITEM(42, "Yesterday");
    OCG_MI_ITEM(43, "Last week");
    OCG_MI_ITEM(44, "Last month");
    OCG_MI_ITEM(45, "A date\xE2\x80\xA6");
    ocg_ui_menu_set(OCG_MENU_CHANNEL); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(200);
    ocg_menu_target_set(cid); ocg_menu_target2_set(parent);
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
    if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
    if (ocg_menu_x() < 8) ocg_menu_x_set(8);
    ocg_ui_invalidate();
}

void ocg_jumpcal_date_jump(uint64_t cid, uint64_t parent, uint64_t day_ms) {
    if (!ocg_ui_client() || !cid || !day_ms) return;
    g_date_cid = cid; g_date_parent = parent; g_date_day = day_ms;
    oca_client_find_at_time(ocg_ui_client(), cid, parent, day_ms);
}

void ocg_jumpcal_date_jump_land(ocg_window *hwnd, const oca_model *m) {
    if (!m || m->found_seq == g_found_seen) return;
    g_found_seen = m->found_seq;
    if (!g_date_cid || m->found_channel != g_date_cid || m->found_parent != g_date_parent) return;
    uint64_t cid = g_date_cid, parent = g_date_parent, day = g_date_day;
    g_date_cid = g_date_parent = g_date_day = 0;
    if (parent) {
        /* In the thread, which must still be the one open: its pane scrolls to
         * the reply and flashes it, as the transcript does a message. The
         * thread's first message counts as part of it, and is landed on the
         * same way (ocg_msgtext_thr_root_land), so something is always found. */
        if (!m->thread_open || m->thread_channel != cid || m->thread_parent != parent || !m->found_mid) return;
        ocg_msgtext_thr_jump_mid_set(m->found_mid);
        g_thr_jump_deadline = ocg_ui_now_ms() + 4000;
    } else {
        if (!m->found_mid) { ocg_feedback_failed("There are no messages here yet."); return; }
        ocg_ui_view_set(OCG_VIEW_HOME);
        ocg_ui_close_overlays();
        if (ocg_ui_sel() != cid) ocg_ui_select_channel(cid);
        ocg_history_jump_mid_set(m->found_mid);
        ocg_history_jump_deadline_set(ocg_ui_now_ms() + 4000);
        ocg_history_hist_jump(cid, m->found_mid);
        ocg_ui_select_tab(OCG_TAB_MESSAGES);
        ocg_composer_layout_composer(hwnd);
    }
    if (!ocg_ui_same_day(m->found_time, day)) {
        char asked[32], got[32], note[120];
        time_t ta = (time_t)(day / 1000), tg = (time_t)(m->found_time / 1000);
        struct tm va, vg;
        if (ocs_localtime_r(&ta, &va) && ocs_localtime_r(&tg, &vg)) {
            /* %d, not %e: the Windows runtime has no %e. */
            strftime(asked, sizeof asked, "%d %B", &va);
            strftime(got, sizeof got, "%d %B", &vg);
            snprintf(note, sizeof note, "No messages on %s; showing the %s, %s.",
                     asked[0] == '0' ? asked + 1 : asked, m->found_exact ? "next" : "last before it",
                     got[0] == '0' ? got + 1 : got);
            ocg_feedback_confirm(note);
        }
    }
    ocg_ui_invalidate();
}

/* Today's local midnight, and today's month. */
static uint64_t jc_today(int *y, int *m) {
    time_t t = ocg_ui_app_time(); struct tm tv;
    if (!ocs_localtime_r(&t, &tv)) return 0;
    if (y) *y = tv.tm_year + 1900;
    if (m) *m = tv.tm_mon;
    return ocg_ui_sch_ms(tv.tm_year + 1900, tv.tm_mon, tv.tm_mday, 0);
}

static int jc_look(int y, int m, int d, int *on, void *ctx) {
    (void)ctx;
    uint64_t day = ocg_ui_sch_ms(y, m, d, 0);
    *on = day && day <= jc_today(NULL, NULL);
    return g_jc_d && y == g_jc_y && m == g_jc_m && d == g_jc_d ? 2 : 0;
}

/* Pick `day` (a local midnight): the calendar turns to its month. */
static void jc_pick(uint64_t day) {
    time_t t = (time_t)(day / 1000); struct tm tv;
    if (!ocs_localtime_r(&t, &tv)) return;
    g_jc_y = tv.tm_year + 1900; g_jc_m = tv.tm_mon; g_jc_d = tv.tm_mday;
    g_jc_vy = g_jc_y; g_jc_vm = g_jc_m;
}

/* The ocg_field as typed, taken as the day picked where it is one. What cannot be
 * read is said when Jump is pressed, not at every key. */
static void jc_field_read(void) {
    g_jc_err = NULL;
    if (!g_jc_edit || !g_jc_edit->buf[0]) { g_jc_d = 0; return; }
    uint64_t day = ocg_ui_parse_day(g_jc_edit->buf);
    if (!day) { g_jc_d = 0; return; }
    if (day > jc_today(NULL, NULL)) { g_jc_d = 0; g_jc_err = "That day has not happened yet."; return; }
    jc_pick(day);
}

static int jc_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (!ocg_ui_modal_open()) return 0;
    if (key == OCG_KEY_RETURN) { jc_field_read(); ocg_ui_command(ocg_bars_main(), 311); return 1; }
    if (key == OCG_KEY_ESCAPE) { ocg_ui_modal_finish(0); return 1; }
    return 0;
}

static void jc_changed(ocg_field *f) { (void)f; jc_field_read(); ocg_ui_invalidate(); }

void ocg_jumpcal_open(ocg_window *hwnd, uint64_t cid, uint64_t parent) {
    if (!cid) return;
    g_jc_cid = cid; g_jc_parent = parent;
    g_jc_d = 0; g_jc_err = NULL;
    jc_today(&g_jc_vy, &g_jc_vm);
    static ocg_field fld;
    if (!g_jc_edit) {
        ocg_field_init(&fld, "Date (ex. 2026-05-03, or 3 May)", 0, 0);
        fld.key = jc_key; fld.changed = jc_changed;
        g_jc_edit = &fld;
    }
    ocg_field_set(g_jc_edit, "");
    ocg_ui_modal_enter(hwnd, ocg_ui_jc_open_ref());
    ocg_field_show(g_jc_edit, 1);
    ocg_field_focus_set(g_jc_edit);
}

float ocg_jumpcal_body_h(void) {
    return OCG_UIS(2.0f) + OCG_SR_LABEL_H + OCG_SR_FIELD_H + OCG_SR_GAP_H + OCG_SR_TITLE_H + OCG_UIS(6.0f) + OCG_SR_WDAY_H
         + ocg_modal_cal_rows(g_jc_vy, g_jc_vm) * OCG_SCH_CELL_H + OCG_UIS(12.0f) + OCG_SR_LINE_H + OCG_UIS(4.0f);
}

void ocg_jumpcal_draw_jumpcal(ocg_gfx *rt, ocg_rectf body) {
    g_n_jc_days = 0;
    float mw = 7 * OCG_SCH_CELL_W, y = body.top + OCG_UIS(2.0f);
    float x0 = body.left + ((body.right - body.left) - mw) / 2;
    if (x0 < body.left) x0 = body.left;
    /* The field, as the range card's: its label over it, the text right of the icon. */
    ocg_draw_text(rt, "Date", ocg_draw_meta(), ocg_draw_rf(x0 + OCG_UIS(2.0f), y, x0 + mw, y + OCG_SR_LABEL_H), OCG_COL_MUTED);
    ocg_rectf b = ocg_draw_rf(x0, y + OCG_SR_LABEL_H, x0 + mw, y + OCG_SR_LABEL_H + OCG_SR_FIELD_H);
    int focused = g_jc_edit && ocg_field_focus() == g_jc_edit;
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, focused ? OCG_COL_ACCENT : OCG_COL_BORDER, focused ? 2.0f : 1.0f);
    float ih = OCG_UIS(16.0f), iy = (b.top + b.bottom) / 2 - ih / 2;
    ocg_draw_lucide(rt, OCP_ICON_CALENDAR, ocg_draw_rf(b.left + OCG_UIS(11.0f), iy, b.left + OCG_UIS(11.0f) + ih, iy + ih), OCG_COL_MUTED);
    g_jc_erect = ocg_draw_rf(b.left + OCG_UIS(34.0f), b.top, b.right, b.bottom);
    if (g_jc_edit) ocg_field_draw(rt, g_jc_edit, ocg_draw_rf(g_jc_erect.left + 2, b.top, b.right - 10, b.bottom), OCG_COL_TEXT);
    y += OCG_SR_LABEL_H + OCG_SR_FIELD_H + OCG_SR_GAP_H;
    /* The month's title between its arrows; no later than this month. */
    int ty = 0, tmo = 0;
    jc_today(&ty, &tmo);
    int can_next = g_jc_vy < ty || (g_jc_vy == ty && g_jc_vm < tmo);
    char title[40]; snprintf(title, sizeof title, "%s %d", ocg_composer_sch_months[g_jc_vm], g_jc_vy);
    int oa = ocg_draw_ui_b()->align;
    ocg_draw_ui_b()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, title, ocg_draw_ui_b(), ocg_draw_rf(x0 + OCG_SCH_CELL_W, y, x0 + mw - OCG_SCH_CELL_W, y + OCG_SR_TITLE_H), OCG_COL_TEXT);
    ocg_draw_ui_b()->align = oa;
    float d = OCG_SCH_CELL_H - OCG_UIS(4.0f), ay = y + (OCG_SR_TITLE_H - d) / 2;
    g_jc_prev = ocg_draw_rf(x0 + OCG_UIS(2.0f), ay, x0 + OCG_UIS(2.0f) + d, ay + d);
    g_jc_next = can_next ? ocg_draw_rf(x0 + mw - OCG_UIS(2.0f) - d, ay, x0 + mw - OCG_UIS(2.0f), ay + d) : ocg_draw_rf(0, 0, 0, 0);
    for (int k = 0; k < 2; k++) {
        ocg_rectf ab = k ? ocg_draw_rf(x0 + mw - OCG_UIS(2.0f) - d, ay, x0 + mw - OCG_UIS(2.0f), ay + d) : g_jc_prev;
        int live = k ? can_next : 1;
        int hov = live && ocg_draw_in_rect(ab, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hov) ocg_draw_fill_round(rt, ab, d / 2, OCG_COL_HOVER);
        ocg_draw_stroke_round(rt, ab, d / 2, OCG_COL_BORDER, 1.0f);
        ocg_draw_ui_b()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, k ? "\xE2\x80\xBA" : "\xE2\x80\xB9", ocg_draw_ui_b(), ocg_draw_rf(ab.left, ab.top - OCG_UIS(1.0f), ab.right, ab.bottom - OCG_UIS(1.0f)),
                  !live ? OCG_COL_FAINT : hov ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_ui_b()->align = oa;
    }
    static const char *const INI[7] = { "Su", "Mo", "Tu", "We", "Th", "Fr", "Sa" };
    ocg_modal_cal_month_draw(rt, x0, y + OCG_SR_TITLE_H + OCG_UIS(6.0f), g_jc_vy, g_jc_vm, INI, jc_look, NULL, g_jc_days, &g_n_jc_days);
    y += OCG_SR_TITLE_H + OCG_UIS(6.0f) + OCG_SR_WDAY_H + ocg_modal_cal_rows(g_jc_vy, g_jc_vm) * OCG_SCH_CELL_H + OCG_UIS(12.0f);
    /* What Jump will do, the hint before a day is picked, or what is wrong. */
    ocg_rectf line = ocg_draw_rf(body.left + OCG_UIS(2.0f), y, body.right - OCG_UIS(2.0f), y + OCG_SR_LINE_H);
    if (g_jc_err) ocg_draw_text(rt, g_jc_err, ocg_draw_ui(), line, OCG_COL_DANGER);
    else if (!g_jc_d) ocg_draw_text(rt, "Pick a day, or type it.", ocg_draw_meta(), line, OCG_COL_MUTED);
    else {
        time_t t = (time_t)(ocg_ui_sch_ms(g_jc_y, g_jc_m, g_jc_d, 0) / 1000); struct tm tv;
        char l[128];
        if (ocs_localtime_r(&t, &tv))
            snprintf(l, sizeof l, "Opens at the first %s on %s, %s %d, %d", g_jc_parent ? "reply" : "message",
                     ocg_composer_sch_wdays[tv.tm_wday], ocg_composer_sch_months[tv.tm_mon], tv.tm_mday, tv.tm_year + 1900);
        else l[0] = 0;
        ocg_draw_text(rt, l, ocg_draw_ui(), line, OCG_COL_TEXT);
    }
}

int ocg_jumpcal_click(ocg_window *hwnd, int x, int y) {
    (void)hwnd;
    if (ocg_draw_in_rect(g_jc_prev, x, y)) {
        if (--g_jc_vm < 0) { g_jc_vm = 11; g_jc_vy--; }
        ocg_ui_invalidate(); return 1;
    }
    if (ocg_draw_in_rect(g_jc_next, x, y)) {
        if (++g_jc_vm > 11) { g_jc_vm = 0; g_jc_vy++; }
        ocg_ui_invalidate(); return 1;
    }
    if (ocg_draw_in_rect(g_jc_erect, x, y) && g_jc_edit) { ocg_field_focus_set(g_jc_edit); return 1; }
    for (int i = 0; i < g_n_jc_days; i++)
        if (g_jc_days[i].on && ocg_draw_in_rect(g_jc_days[i].r, x, y)) {
            g_jc_y = g_jc_days[i].y; g_jc_m = g_jc_days[i].m; g_jc_d = g_jc_days[i].d;
            g_jc_err = NULL;
            char t[16];
            snprintf(t, sizeof t, "%04d-%02d-%02d", g_jc_y, g_jc_m + 1, g_jc_d);
            if (g_jc_edit) ocg_field_set(g_jc_edit, t);
            ocg_ui_invalidate();
            return 1;
        }
    return ocg_draw_in_rect(ocg_modal_card(), x, y);
}

/* This component's state, as the other components reach it. */
uint64_t  ocg_jumpcal_jc_cid(void) { return g_jc_cid; }
uint64_t  ocg_jumpcal_jc_parent(void) { return g_jc_parent; }
int       ocg_jumpcal_jc_y(void) { return g_jc_y; }
int       ocg_jumpcal_jc_m(void) { return g_jc_m; }
int       ocg_jumpcal_jc_d(void) { return g_jc_d; }
ocg_field *ocg_jumpcal_jc_edit(void) { return g_jc_edit; }
ocg_rectf  ocg_jumpcal_jc_erect(void) { return g_jc_erect; }
ocg_rectf  ocg_jumpcal_jc_prev(void) { return g_jc_prev; }
ocg_rectf  ocg_jumpcal_jc_next(void) { return g_jc_next; }
const ocg_calday *ocg_jumpcal_jc_days(void) { return g_jc_days; }
int       ocg_jumpcal_n_jc_days(void) { return g_n_jc_days; }
const char *ocg_jumpcal_jc_err(void) { return g_jc_err; }
void        ocg_jumpcal_jc_err_set(const char *err) { g_jc_err = err; }
uint64_t  ocg_jumpcal_thr_jump_deadline(void) { return g_thr_jump_deadline; }
