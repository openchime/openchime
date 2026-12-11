/* Summaries: the summary pane and float, asking for one, and a custom date
 * range (REQ-310). */

#include "ocg/summary.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

typedef struct { size_t off, len; } sum_span;

#define SUM_CITES 16   /* citations drawn on one line at most */

#define SR_MONTH_GAP OCG_UIS(32.0f)

static void sumrange_open(ocg_window *hwnd, uint64_t cid);

/* The spans a summary can be of (REQ-310), in the order the menu lists them. */
static const uint8_t g_sum_menu_scope[6] = { 0, OCW_SUM_UNREAD, OCW_SUM_TODAY, OCW_SUM_DAILY, OCW_SUM_WEEK, OCW_SUM_RANGE };

static oca_sumcal g_sr_cal;

static uint64_t  g_sr_cid;

static ocg_rectf     g_sr_erect[2];

static ocg_rectf     g_sr_prev;

static ocg_rectf     g_sr_next;

static ocg_calday    g_sr_days[84];

static int       g_n_sr_days;

static const char *g_sr_err;

static ocg_sumhits g_sumhits[256];

static int   g_n_sumhits;

static float g_sum_scroll;

static float g_sum_max;

static ocg_rectf g_sum_count_r;

static ocg_rectf g_sum_people_r;

/* Which topics have their details hidden, for the summary they were hidden in. */
static unsigned char *g_sum_closed;

static size_t   g_sum_closed_n;

static uint32_t g_sum_closed_req;

void ocg_summary_sum_menu_open(ocg_rectf a, uint64_t cid) {
    ocg_menu_n_mi_set(0);
    for (int k = 1; k <= 5; k++) OCG_MI_ITEM(k, oca_summary_scope_name(g_sum_menu_scope[k]));
    ocg_ui_menu_set(OCG_MENU_SUMMARIZE); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(220);
    ocg_menu_target_set(cid);
    ocg_menu_x_set(a.right - ocg_menu_w());
    if (ocg_menu_x() < 8) ocg_menu_x_set(8);
    ocg_menu_y_set(a.bottom + 4);
}

void ocg_summary_sum_menu_run(ocg_window *hwnd, int cmd) {
    if (cmd < 1 || cmd > 5 || !ocg_menu_target()) return;
    if (g_sum_menu_scope[cmd] == OCW_SUM_RANGE) sumrange_open(hwnd, ocg_menu_target());
    else ocg_summary_summarize_start(hwnd, ocg_menu_target(), g_sum_menu_scope[cmd], 0, 0);
}

static uint64_t sr_day(int y, int m, int d) { return ocg_ui_sch_ms(y, m, d, 0); }

static int sr_look(int y, int m, int d, int *on, void *ctx) {
    (void)ctx;
    uint64_t day = sr_day(y, m, d);
    *on = day && day <= g_sr_cal.today;
    if (!day) return 0;
    if (g_sr_cal.start && g_sr_cal.end && g_sr_cal.start != g_sr_cal.end) {
        if (day == g_sr_cal.start) return 3;
        if (day == g_sr_cal.end) return 4;
        if (day > g_sr_cal.start && day < g_sr_cal.end) return 1;
        return 0;
    }
    return day == g_sr_cal.start || day == g_sr_cal.end ? 2 : 0;
}

static int g_sr_showing;   /* sr_fields_show is writing the fields */

/* The fields, from the days picked. */
static void sr_fields_show(void) {
    g_sr_showing = 1;
    for (int k = 0; k < 2; k++) {
        if (!ocg_field_sr_edit()[k]) continue;
        char t[16];
        oca_summary_day_text(k ? g_sr_cal.end : g_sr_cal.start, t, sizeof t);
        ocg_field_set(ocg_field_sr_edit()[k], t);
    }
    g_sr_showing = 0;
}

/* What was typed into the fields, taken as the days picked where it is one. */
static void sr_fields_read(void) {
    g_sr_err = NULL;
    for (int k = 0; k < 2; k++) {
        if (!ocg_field_sr_edit()[k]) continue;
        char t[64];
        snprintf(t, sizeof t, "%s", ocg_field_sr_edit()[k]->buf);
        if (!t[0]) { if (k) g_sr_cal.end = 0; else g_sr_cal.start = 0; continue; }
        uint64_t d;
        if (oca_summary_date_parse(t, &d) != 0) { if (strlen(t) >= 10) g_sr_err = "A date is written YYYY-MM-DD."; continue; }
        if (d > g_sr_cal.today) { g_sr_err = "That day has not happened yet."; continue; }
        if (k) g_sr_cal.end = d; else g_sr_cal.start = d;
    }
    if (g_sr_cal.start && g_sr_cal.end && g_sr_cal.end < g_sr_cal.start) {
        g_sr_err = "The end date is before the start date.";
        g_sr_cal.end = 0;
    }
}

static int sr_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)ctrl; (void)shift;
    int k = f == ocg_field_sr_edit()[1];
    if (!ocg_ui_modal_open()) return 0;
    if (key == OCG_KEY_RETURN) { sr_fields_read(); ocg_ui_command(ocg_bars_main(), 310); return 1; }
    if (key == OCG_KEY_ESCAPE) { ocg_ui_modal_finish(0); return 1; }
    if (key == OCG_KEY_TAB) { ocg_field_focus_set(ocg_field_sr_edit()[!k]); return 1; }
    return 0;
}

/* Not while sr_fields_show writes the picked days in: the start written
 * first would be read with the end not yet written, and the end just picked
 * cleared (the second pick lost). */
static void sr_changed(ocg_field *f) { (void)f; if (!g_sr_showing) sr_fields_read(); }

static void sumrange_open(ocg_window *hwnd, uint64_t cid) {
    oca_sumcal_init(&g_sr_cal, (uint64_t)ocg_ui_app_time() * 1000u);
    oca_sumcal_shift(&g_sr_cal, -1);          /* this month on the right, as Slack's */
    g_sr_cid = cid;
    g_sr_err = NULL;
    static const char *const CUE[2] = { "Start date (ex. 2026-10-05)", "End date (ex. 2026-10-05)" };
    static ocg_field flds[2];
    for (int k = 0; k < 2; k++) {
        if (!ocg_field_sr_edit()[k]) {
            ocg_field_init(&flds[k], CUE[k], 0, 0);
            flds[k].key = sr_key; flds[k].changed = sr_changed;
            ocg_field_sr_edit()[k] = &flds[k];
        }
        ocg_field_set(ocg_field_sr_edit()[k], "");
    }
    ocg_ui_modal_enter(hwnd, ocg_ui_sr_open_ref());
    if (ocg_field_sr_edit()[0]) { ocg_field_show(ocg_field_sr_edit()[0], 1); ocg_field_focus_set(ocg_field_sr_edit()[0]); }
}

static int sr_rows(void) {
    int rows = 0;
    for (int which = 0; which < 2; which++) {
        int yr, mo; uint64_t cells[42];
        oca_sumcal_month(&g_sr_cal, which, &yr, &mo, cells);
        int r = ocg_modal_cal_rows(yr, mo - 1);
        if (r > rows) rows = r;
    }
    return rows;
}

float ocg_summary_sumrange_body_h(void) {
    return OCG_UIS(2.0f) + OCG_SR_LABEL_H + OCG_SR_FIELD_H + OCG_SR_GAP_H + OCG_SR_TITLE_H + OCG_UIS(6.0f) + OCG_SR_WDAY_H
         + sr_rows() * OCG_SCH_CELL_H + OCG_UIS(12.0f) + OCG_SR_LINE_H + OCG_UIS(4.0f);
}

/* "Tue, Sep 15 – Tue, Sep 29, 2026 · 15 days", or the one day. */
static void sr_range_text(char *out, size_t cap) {
    uint64_t a = g_sr_cal.start, b = g_sr_cal.end;
    if (a && b && b < a) { uint64_t t = a; a = b; b = t; }
    if (!a) a = b;
    if (!a) { out[0] = 0; return; }
    time_t ta = (time_t)(a / 1000), tb = (time_t)((b ? b : a) / 1000);
    struct tm da, db;
    if (!ocs_localtime_r(&ta, &da) || !ocs_localtime_r(&tb, &db)) { out[0] = 0; return; }
    char A[48], B[48];
    snprintf(A, sizeof A, "%.3s, %.3s %d", ocg_composer_sch_wdays[da.tm_wday], ocg_composer_sch_months[da.tm_mon], da.tm_mday);
    if (da.tm_year != db.tm_year) snprintf(A + strlen(A), sizeof A - strlen(A), ", %d", da.tm_year + 1900);
    snprintf(B, sizeof B, "%.3s, %.3s %d, %d", ocg_composer_sch_wdays[db.tm_wday], ocg_composer_sch_months[db.tm_mon], db.tm_mday, db.tm_year + 1900);
    if (!b || a == b) { snprintf(out, cap, "%s \xC2\xB7 1 day", B); return; }
    int days = (int)((tb - ta + 43200) / 86400) + 1;
    snprintf(out, cap, "%s \xE2\x80\x93 %s \xC2\xB7 %d days", A, B, days);
}

void ocg_summary_draw_sumrange(ocg_gfx *rt, ocg_rectf body) {
    g_n_sr_days = 0;
    float y = body.top + OCG_UIS(2.0f);
    float gap = SR_MONTH_GAP, mw = 7 * OCG_SCH_CELL_W;
    float x0 = body.left + ((body.right - body.left) - (2 * mw + gap)) / 2;
    if (x0 < body.left) x0 = body.left;
    /* A label and a ocg_field over each month; the text sits right of the icon. */
    static const char *const LABEL[2] = { "Start date", "End date" };
    for (int k = 0; k < 2; k++) {
        float fx = x0 + k * (mw + gap);
        ocg_draw_text(rt, LABEL[k], ocg_draw_meta(), ocg_draw_rf(fx + OCG_UIS(2.0f), y, fx + mw, y + OCG_SR_LABEL_H), OCG_COL_MUTED);
        ocg_rectf b = ocg_draw_rf(fx, y + OCG_SR_LABEL_H, fx + mw, y + OCG_SR_LABEL_H + OCG_SR_FIELD_H);
        int focused = ocg_field_sr_edit()[k] && ocg_field_focus() == ocg_field_sr_edit()[k];
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, focused ? OCG_COL_ACCENT : OCG_COL_BORDER, focused ? 2.0f : 1.0f);
        float ih = OCG_UIS(16.0f), iy = (b.top + b.bottom) / 2 - ih / 2;
        ocg_draw_lucide(rt, OCP_ICON_CALENDAR, ocg_draw_rf(b.left + OCG_UIS(11.0f), iy, b.left + OCG_UIS(11.0f) + ih, iy + ih), OCG_COL_MUTED);
        g_sr_erect[k] = ocg_draw_rf(b.left + OCG_UIS(34.0f), b.top, b.right, b.bottom);
        if (ocg_field_sr_edit()[k]) ocg_field_draw(rt, ocg_field_sr_edit()[k], ocg_draw_rf(g_sr_erect[k].left + 2, b.top, b.right - 10, b.bottom), OCG_COL_TEXT);
    }
    y += OCG_SR_LABEL_H + OCG_SR_FIELD_H + OCG_SR_GAP_H;
    /* Month titles, centred over their grids; the arrows at the outer ends of
     * the same row, each a round button the size of a day. */
    static const char *const INI[7] = { "Su", "Mo", "Tu", "We", "Th", "Fr", "Sa" };
    int rows = sr_rows();
    for (int which = 0; which < 2; which++) {
        int yr, mo;
        uint64_t cells[42];
        oca_sumcal_month(&g_sr_cal, which, &yr, &mo, cells);
        float cx = x0 + which * (mw + gap);
        char title[40]; snprintf(title, sizeof title, "%s %d", ocg_composer_sch_months[mo - 1], yr);
        int oa = ocg_draw_ui_b()->align;
        ocg_draw_ui_b()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, title, ocg_draw_ui_b(), ocg_draw_rf(cx + OCG_SCH_CELL_W, y, cx + mw - OCG_SCH_CELL_W, y + OCG_SR_TITLE_H), OCG_COL_TEXT);
        ocg_draw_ui_b()->align = oa;
        ocg_modal_cal_month_draw(rt, cx, y + OCG_SR_TITLE_H + OCG_UIS(6.0f), yr, mo - 1, INI, sr_look, NULL, g_sr_days, &g_n_sr_days);
    }
    {
        float d = OCG_SCH_CELL_H - OCG_UIS(4.0f), ty = y + (OCG_SR_TITLE_H - d) / 2;
        g_sr_prev = ocg_draw_rf(x0 + OCG_UIS(2.0f), ty, x0 + OCG_UIS(2.0f) + d, ty + d);
        g_sr_next = ocg_draw_rf(x0 + 2 * mw + gap - OCG_UIS(2.0f) - d, ty, x0 + 2 * mw + gap - OCG_UIS(2.0f), ty + d);
        for (int k = 0; k < 2; k++) {
            ocg_rectf b = k ? g_sr_next : g_sr_prev;
            int hov = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            if (hov) ocg_draw_fill_round(rt, b, d / 2, OCG_COL_HOVER);
            ocg_draw_stroke_round(rt, b, d / 2, OCG_COL_BORDER, 1.0f);
            int oa = ocg_draw_ui_b()->align;
            ocg_draw_ui_b()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, k ? "\xE2\x80\xBA" : "\xE2\x80\xB9", ocg_draw_ui_b(), ocg_draw_rf(b.left, b.top - OCG_UIS(1.0f), b.right, b.bottom - OCG_UIS(1.0f)),
                      hov ? OCG_COL_TEXT : OCG_COL_MUTED);
            ocg_draw_ui_b()->align = oa;
        }
    }
    y += OCG_SR_TITLE_H + OCG_UIS(6.0f) + OCG_SR_WDAY_H + rows * OCG_SCH_CELL_H + OCG_UIS(12.0f);
    /* What is picked, in words; the hint before anything is; the error over both. */
    ocg_rectf line = ocg_draw_rf(x0 + OCG_UIS(2.0f), y, x0 + 2 * mw + gap, y + OCG_SR_LINE_H);
    if (g_sr_err) ocg_draw_text(rt, g_sr_err, ocg_draw_ui(), line, OCG_COL_DANGER);
    else {
        char t[128]; sr_range_text(t, sizeof t);
        if (!t[0]) ocg_draw_text(rt, "Pick the first day, then the last, or type them as YYYY-MM-DD.", ocg_draw_meta(), line, OCG_COL_MUTED);
        else if (!g_sr_cal.end || !g_sr_cal.start) {
            char u[160]; snprintf(u, sizeof u, "%s \xC2\xB7 now pick the %s day", t, g_sr_cal.start ? "last" : "first");
            ocg_draw_text(rt, u, ocg_draw_meta(), line, OCG_COL_MUTED);
        } else ocg_draw_text(rt, t, ocg_draw_ui(), line, OCG_COL_TEXT);
    }
}

int ocg_summary_sumrange_click(ocg_window *hwnd, int x, int y) {
    (void)hwnd;
    if (ocg_draw_in_rect(g_sr_prev, x, y) || ocg_draw_in_rect(g_sr_next, x, y)) {
        oca_sumcal_shift(&g_sr_cal, ocg_draw_in_rect(g_sr_prev, x, y) ? -1 : 1);
        ocg_ui_invalidate();
        return 1;
    }
    for (int k = 0; k < 2; k++)
        if (ocg_draw_in_rect(g_sr_erect[k], x, y) && ocg_field_sr_edit()[k]) { ocg_field_focus_set(ocg_field_sr_edit()[k]); return 1; }
    for (int i = 0; i < g_n_sr_days; i++)
        if (g_sr_days[i].on && ocg_draw_in_rect(g_sr_days[i].r, x, y)) {
            oca_sumcal_pick(&g_sr_cal, sr_day(g_sr_days[i].y, g_sr_days[i].m, g_sr_days[i].d));
            g_sr_err = NULL;
            sr_fields_show();
            ocg_ui_invalidate();
            return 1;
        }
    return ocg_draw_in_rect(ocg_modal_card(), x, y);
}

int ocg_summary_sum_closed(const oca_model *m, size_t t) {
    if (g_sum_closed_req != m->summary_req || g_sum_closed_n != m->summary.n_topics) {
        free(g_sum_closed);
        g_sum_closed = calloc(m->summary.n_topics ? m->summary.n_topics : 1, 1);
        g_sum_closed_n = g_sum_closed ? m->summary.n_topics : 0;
        g_sum_closed_req = m->summary_req;
    }
    return t < g_sum_closed_n && g_sum_closed[t];
}

static void sum_toggle(const oca_model *m, int t) {
    ocg_summary_sum_closed(m, (size_t)t);
    if (t >= 0 && (size_t)t < g_sum_closed_n) g_sum_closed[t] ^= 1;
}

void ocg_summary_conv_where(const oca_model *m, uint64_t cid, char *out, size_t cap) {
    const oca_channel *ch = oca_model_channel((oca_model *)m, cid);
    if (ch && ch->kind == OCW_CHANNEL_KIND_DM) {
        const char *pn = oca_model_user_name(m, ch->peer_id);
        snprintf(out, cap, "@%s", pn && pn[0] ? pn : "dm");
    } else snprintf(out, cap, "#%s", ch && ch->name ? ch->name : "\xE2\x80\xA6");
}

static void sum_where(const oca_model *m, char *out, size_t cap) {
    if (m->summary_scope == OCW_SUM_FILE && m->summary_file_name[0]) { snprintf(out, cap, "%s", m->summary_file_name); return; }
    ocg_summary_conv_where(m, m->summary_channel, out, cap);
}

/* `s` wrapped to `w` at (x, y): the posters' names in the mention style, the
 * spans `links` in the accent, each link's rect into `hits`. `weight` 0 keeps
 * the format's. The height it took. */
static float sum_rich(ocg_gfx *rt, const char *s, ocg_fmtw *fmt, float x, float y, float w, uint32_t rgb, int weight,
                      const oca_summary_view *v, const sum_span *links, int nl, ocg_rectf *hits) {
    if (!s || !s[0] || !fmt || !fmt->f) return 0;
    size_t len = strlen(s);
    st_layout *l = st_layout_create(ocg_draw_st(), fmt->f, s, len, w, 4000.0f, ST_ALIGN_LEFT);
    if (!l) return 0;
    if (weight) st_range_weight(l, 0, len, weight);
    oca_summary_mention mn[32];
    size_t nm = v ? oca_summary_mentions(v, s, mn, 32) : 0;
    for (size_t k = 0; k < nm; k++) {
        st_range_color(l, mn[k].start, mn[k].len, OCG_COL_ACCENT, 1.0f);
        st_range_weight(l, mn[k].start, mn[k].len, weight > 600 ? weight : 600);
    }
    for (int k = 0; k < nl; k++) st_range_color(l, links[k].off, links[k].len, OCG_COL_ACCENT, 1.0f);
    st_metrics mt;
    st_layout_metrics(l, &mt);
    for (int k = 0; k < nl; k++) {
        st_rect hr[2];
        int nr = st_hit_range(l, links[k].off, links[k].len, hr, 2);
        hits[k] = nr > 0 ? ocg_draw_rf(x + hr[0].x - 2, y + hr[0].y, x + hr[0].x + hr[0].w + 2, y + hr[0].y + hr[0].h)
                         : ocg_draw_rf(0, 0, 0, 0);
    }
    st_draw(ocg_draw_st(), l, 0, 0, rgb, 1.0f);
    ocg_draw_drawn_add(s, ocg_draw_rf(x, y, x + w, y + mt.h));   /* readable, as text ocg_draw_text draws is */
    if (ocg_draw_cap_tex()) {
        float sc = ocg_gfx_scale(rt);
        ocg_gfx_rect dst = { x + ocg_draw_cap_dx(), y + ocg_draw_cap_dy(), (float)ocg_draw_cap_w() / sc, (float)ocg_draw_cap_h() / sc };
        ocg_gfx_tex_draw(rt, ocg_draw_cap_tex(), dst, 0.0f, 1.0f);
        ocg_gfx_tex_destroy(ocg_draw_cap_tex());
        ocg_draw_cap_tex_set(NULL);
    }
    st_layout_destroy(l);
    return mt.h;
}

static void sum_hit(int kind, ocg_rectf r, ocg_rectf reg, int topic, int num, uint64_t mid) {
    if (r.right <= r.left || r.bottom <= reg.top || r.top >= reg.bottom) return;
    if (g_n_sumhits >= (int)(sizeof g_sumhits / sizeof g_sumhits[0])) return;
    if (r.top < reg.top) r.top = reg.top;
    if (r.bottom > reg.bottom) r.bottom = reg.bottom;
    g_sumhits[g_n_sumhits].r = r;
    g_sumhits[g_n_sumhits].kind = kind;
    g_sumhits[g_n_sumhits].topic = topic;
    g_sumhits[g_n_sumhits].num = num;
    g_sumhits[g_n_sumhits].mid = mid;
    g_n_sumhits++;
}

void ocg_summary_draw_summary_pane(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    g_n_sumhits = 0;
    g_sum_count_r = g_sum_people_r = ocg_draw_rf(0, 0, 0, 0);
    ocg_gfx_clip_push(rt, ocg_draw_gr(reg));
    float x = reg.left + 16, w = reg.right - reg.left - 28;
    float y = reg.top + 4 - g_sum_scroll;
    char where[96];
    sum_where(m, where, sizeof where);
    const oca_summary_view *v = &m->summary;
    if (m->summary_loading) {
        /* What it is summarizing, where the request stands, and the lines a
         * summary will fill. */
        char t1[200], t2[96];
        oca_summary_wait_title(m->summary_scope, m->summary_start, m->summary_end, where, t1, sizeof t1);
        oca_summary_wait_text(m->summary_position, t2, sizeof t2);
        float bw = w * 0.82f, bx = x + (w - bw) / 2;
        float yy = reg.top + (reg.bottom - reg.top) * 0.36f - g_sum_scroll;
        /* Wrapped, not cut: the channel's name is the point of it. */
        yy += sum_rich(rt, t1, ocg_draw_body(), bx, yy, bw, OCG_COL_TEXT, 600, NULL, NULL, 0, NULL) + 4;
        float h2 = ocg_draw_text_height(t2, ocg_draw_body(), bw);
        ocg_draw_text(rt, t2, ocg_draw_body(), ocg_draw_rf(bx, yy, bx + bw, yy + h2), OCG_COL_MUTED);
        yy += h2 + 14;
        for (int k = 0; k < 3; k++) {
            float lw = k == 2 ? bw * 0.62f : bw;
            ocg_draw_fill_round_a(rt, ocg_draw_rf(bx, yy, bx + lw, yy + 8), 4.0f, OCG_COL_ACCENT, 0.28f);
            yy += 18;
        }
        /* Nobody need wait: told when it is ready instead, or not made. */
        yy += 10;
        const char *nl = "Notify me when ready";
        float nw = ocg_draw_text_width(nl, ocg_draw_meta()) + 24, cw = ocg_draw_text_width("Cancel", ocg_draw_meta()) + 24;
        ocg_rectf nb = ocg_draw_rf(bx, yy, bx + nw, yy + 28), cb = ocg_draw_rf(nb.right + 8, yy, nb.right + 8 + cw, yy + 28);
        ocg_draw_mem_button(rt, nb, nl, 0, 0);
        ocg_draw_mem_button(rt, cb, "Cancel", 0, 0);
        sum_hit(OCG_SH_NOTIFY, nb, reg, -1, 0, 0);
        sum_hit(OCG_SH_CANCEL, cb, reg, -1, 0, 0);
        yy += 36;
        y = yy;
    } else if (m->summary_status != OCW_SUM_OK || (!v->n_topics && !v->overview[0])) {
        /* The same header as a summary, then what happened in its place; one
         * that was not made says why, and, unless it was refused, offers to
         * ask again. */
        char line[200];
        snprintf(line, sizeof line, m->summary_scope == OCW_SUM_THREAD ? "Summary of a thread in %s" : "Summary of %s", where);
        float h = ocg_draw_text_height(line, ocg_draw_title(), w);
        ocg_draw_text(rt, line, ocg_draw_title(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_TEXT);
        y += h + 2;
        if (m->summary_end > m->summary_start) {
            char dates[48];
            oca_summary_dates(m->summary_start, m->summary_end, dates, sizeof dates);
            h = ocg_draw_text_height(dates, ocg_draw_meta(), w);
            ocg_draw_text(rt, dates, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_MUTED);
            y += h;
        }
        y += 14;
        if (m->summary_status != OCW_SUM_OK) {
            const char *head = oca_summary_fail_title(m->summary_status);
            y += sum_rich(rt, head, ocg_draw_body(), x, y, w, OCG_COL_DANGER, 600, NULL, NULL, 0, NULL) + 4;
            const char *why = m->summary_error && *m->summary_error ? m->summary_error : NULL;
            if (why) {
                h = ocg_draw_text_height(why, ocg_draw_body(), w);
                ocg_draw_text(rt, why, ocg_draw_body(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_MUTED);
                y += h + 12;
            }
            if (m->summary_status != OCW_SUM_FORBIDDEN) {
                ocg_rectf b = ocg_draw_rf(x, y, x + 96, y + 28);
                ocg_draw_mem_button(rt, b, "Try again", 0, 0);
                sum_hit(OCG_SH_RETRY, b, reg, -1, 0, 0);
                y += 36;
            }
        } else {
            const char *say = v->count ? "Nothing to summarize in this span: its threads go on past it."
                                       : "No messages in this span.";
            h = ocg_draw_text_height(say, ocg_draw_body(), w);
            ocg_draw_text(rt, say, ocg_draw_body(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_FAINT);
            y += h + 8;
        }
    } else {
        char line[200];
        snprintf(line, sizeof line, m->summary_scope == OCW_SUM_THREAD ? "Summary of a thread in %s" : "Summary of %s", where);
        float h = ocg_draw_text_height(line, ocg_draw_title(), w);
        ocg_draw_text(rt, line, ocg_draw_title(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_TEXT);
        y += h + 2;
        /* The dates on the left; on the right, who posted and how much. A
         * file's summary has neither: its text is the whole of it. */
        float rowh = 24;
        if (m->summary_scope == OCW_SUM_FILE) {
            y -= rowh;   /* the divider a little below the title */
        } else {
            char dates[48], cnt[24], ppl[16];
            oca_summary_dates(m->summary_start, m->summary_end, dates, sizeof dates);
            snprintf(cnt, sizeof cnt, "%llu", (unsigned long long)v->count);
            snprintf(ppl, sizeof ppl, "%u", (unsigned)v->n_posters);
            float right = x + w;
            float pw = ocg_draw_text_width(ppl, ocg_draw_meta());
            int na = v->n_posters < 3 ? (int)v->n_posters : 3;
            float aw = na ? 18 + (na - 1) * 12 : 0;
            g_sum_people_r = ocg_draw_rf(right - pw - 6 - aw - 4, y, right, y + rowh);
            ocg_draw_text(rt, ppl, ocg_draw_meta(), ocg_draw_rf(right - pw, y, right, y + rowh), OCG_COL_MUTED);
            for (int k = na - 1; k >= 0; k--) {
                float ax = right - pw - 6 - aw + k * 12;
                ocg_rectf ab = ocg_draw_rf(ax, y + 3, ax + 18, y + 21);
                ocg_draw_fill_round(rt, ocg_draw_rf(ab.left - 1.5f, ab.top - 1.5f, ab.right + 1.5f, ab.bottom + 1.5f), 5.0f, OCG_COL_BASE);
                ocg_draw_user_avatar(rt, m, v->posters[k].id, v->posters[k].name, ab, ocg_draw_meta());
            }
            float cw2 = ocg_draw_text_width(cnt, ocg_draw_meta());
            float cr = g_sum_people_r.left - 14;
            g_sum_count_r = ocg_draw_rf(cr - cw2 - 22, y, cr, y + rowh);
            ocg_draw_lucide(rt, OCP_ICON_MESSAGE, ocg_draw_rf(g_sum_count_r.left, y + 4, g_sum_count_r.left + 16, y + 20), OCG_COL_MUTED);
            ocg_draw_text(rt, cnt, ocg_draw_meta(), ocg_draw_rf(cr - cw2, y, cr, y + rowh), OCG_COL_MUTED);
            ocg_draw_text(rt, dates, ocg_draw_meta(), ocg_draw_rf(x, y, g_sum_count_r.left - 8, y + rowh), OCG_COL_MUTED);
        }
        y += rowh + 8;
        ocg_draw_fill(rt, ocg_draw_rf(x, y, x + w, y + 1), OCG_COL_BORDER);
        y += 10;
        int num = 0;
        /* The overview: the bottom line first. */
        if (v->overview[0]) {
            sum_span osp[SUM_CITES] = { { 0, 0 } };
            ocg_rectf ohr[SUM_CITES];
            int no = 0;
            size_t cap = strlen(v->overview) + 16 + v->n_refs * 10;
            char *os = malloc(cap);
            if (os) {
                size_t at = (size_t)snprintf(os, cap, "%s", v->overview);
                int first = num + 1;
                for (size_t k = 0; k < v->n_refs && at < cap && no < SUM_CITES; k++) {
                    int wr = snprintf(os + at, cap - at, " [%d]", ++num);
                    if (wr < 0) break;
                    osp[no].off = at + 1; osp[no].len = (size_t)wr - 1; no++;
                    at += (size_t)wr;
                }
                y += sum_rich(rt, os, ocg_draw_body(), x, y, w, OCG_COL_TEXT, 600, v, osp, no, ohr) + 4;
                for (int k = 0; k < no; k++) sum_hit(OCG_SH_CITE, ohr[k], reg, -1, first + k, v->refs[k]);
                free(os);
            }
        }
        for (size_t t = 0; t < v->n_topics; t++) {
            const oca_summary_topic *tp = &v->topics[t];
            int closed = ocg_summary_sum_closed(m, t);
            y += 10;
            /* The chevron: the details shown or hidden. */
            ocg_rectf tg = ocg_draw_rf(x + w - 22, y, x + w, y + 22);
            int hot = ocg_draw_in_rect(tg, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            if (hot) ocg_draw_fill_round(rt, tg, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_stroke_round(rt, tg, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_lucide(rt, closed ? OCP_ICON_CHEVRON_DOWN : OCP_ICON_CHEVRON_UP, ocg_draw_rf(tg.left + 3, tg.top + 3, tg.right - 3, tg.bottom - 3),
                        hot ? OCG_COL_TEXT : OCG_COL_MUTED);
            sum_hit(OCG_SH_TOGGLE, tg, reg, (int)t, 0, 0);
            float th = tp->title[0] ? sum_rich(rt, tp->title, ocg_draw_body(), x, y, w - 30, OCG_COL_TEXT, 700, v, NULL, 0, NULL) : 0;
            y += (th > 22 ? th : 22) + 2;
            /* Who was in it, and how many messages it rests on. */
            char meta[200];
            size_t mw = 0;
            meta[0] = '\0';
            for (size_t k = 0; k < tp->n_people && k < 3 && mw < sizeof meta; k++)
                mw += (size_t)snprintf(meta + mw, sizeof meta - mw, "%s%s", k ? ", " : "", tp->people[k]);
            if (tp->n_people > 3 && mw < sizeof meta) mw += (size_t)snprintf(meta + mw, sizeof meta - mw, " +%zu", tp->n_people - 3);
            if (tp->count && mw < sizeof meta)
                snprintf(meta + mw, sizeof meta - mw, "%s%llu message%s", mw ? "  \xC2\xB7  " : "",
                         (unsigned long long)tp->count, tp->count == 1 ? "" : "s");
            if (meta[0]) {
                ocg_draw_text(rt, meta, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 18), OCG_COL_MUTED);
                y += 20;
            }
            if (tp->text[0]) y += sum_rich(rt, tp->text, ocg_draw_body(), x, y, w, OCG_COL_TEXT, 0, v, NULL, 0, NULL) + 4;
            if (closed) {
                for (size_t d = 0; d < tp->n_details; d++) num += (int)tp->details[d].n_refs;
                continue;
            }
            if (tp->n_details) {
                ocg_draw_text(rt, "More details", ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_MUTED);
                y += 22;
            }
            for (size_t d = 0; d < tp->n_details; d++) {
                const oca_summary_detail *dt = &tp->details[d];
                size_t cap = strlen(dt->text) + 16 + dt->n_refs * 10;
                char *s = malloc(cap);
                sum_span sp[SUM_CITES] = { { 0, 0 } };
                ocg_rectf hr[SUM_CITES];
                int ns = 0;
                if (!s) continue;
                size_t at = (size_t)snprintf(s, cap, "%s", dt->text);
                int first = num + 1;
                for (size_t k = 0; k < dt->n_refs && at < cap; k++) {
                    int wr = snprintf(s + at, cap - at, " [%d]", ++num);
                    if (wr < 0) break;
                    if (ns < SUM_CITES) { sp[ns].off = at + 1; sp[ns].len = (size_t)wr - 1; ns++; }
                    at += (size_t)wr;
                }
                ocg_draw_text(rt, "\xE2\x80\xA2", ocg_draw_body(), ocg_draw_rf(x + 4, y, x + 18, y + 22), OCG_COL_TEXT);
                float dh = sum_rich(rt, s, ocg_draw_body(), x + 18, y, w - 18, OCG_COL_TEXT, 0, v, sp, ns, hr);
                for (int k = 0; k < ns; k++)
                    sum_hit(OCG_SH_CITE, hr[k], reg, (int)t, first + k, dt->refs[k]);
                free(s);
                y += dh + 6;
            }
        }
        /* What needs attention: actions someone has, questions not answered. */
        if (v->n_attention) {
            y += 12;
            ocg_draw_text(rt, "Needs attention", ocg_draw_ui_b(), ocg_draw_rf(x, y, x + w, y + 22), OCG_COL_TEXT);
            y += 26;
            for (size_t a = 0; a < v->n_attention; a++) {
                const oca_summary_attention *at = &v->attention[a];
                size_t cap = strlen(at->text) + 40 + at->n_refs * 10;
                char *as = malloc(cap);
                sum_span asp[SUM_CITES] = { { 0, 0 } };
                ocg_rectf ahr[SUM_CITES];
                int na = 0;
                if (!as) continue;
                size_t off = (size_t)snprintf(as, cap, "%s: %s", at->question ? "Question" : "Action", at->text);
                int first = num + 1;
                for (size_t k = 0; k < at->n_refs && off < cap && na < SUM_CITES; k++) {
                    int wr = snprintf(as + off, cap - off, " [%d]", ++num);
                    if (wr < 0) break;
                    asp[na].off = off + 1; asp[na].len = (size_t)wr - 1; na++;
                    off += (size_t)wr;
                }
                ocg_draw_text(rt, "\xE2\x80\xA2", ocg_draw_body(), ocg_draw_rf(x + 4, y, x + 18, y + 22), OCG_COL_TEXT);
                float ah = sum_rich(rt, as, ocg_draw_body(), x + 18, y, w - 18, OCG_COL_TEXT, 0, v, asp, na, ahr);
                for (int k = 0; k < na; k++) sum_hit(OCG_SH_CITE, ahr[k], reg, -1, first + k, at->refs[k]);
                free(as);
                y += ah + 6;
            }
        }
        /* Topics that did not fit, by title. */
        if (v->n_more) {
            char more[800];
            size_t mw = (size_t)snprintf(more, sizeof more, "More topics: ");
            for (size_t k = 0; k < v->n_more && mw < sizeof more; k++)
                mw += (size_t)snprintf(more + mw, sizeof more - mw, "%s%s", k ? ", " : "", v->more[k]);
            y += 8;
            y += sum_rich(rt, more, ocg_draw_body(), x, y, w, OCG_COL_MUTED, 0, NULL, NULL, 0, NULL) + 4;   /* meta trims to one line */
        }
        y += 10;
        ocg_draw_fill(rt, ocg_draw_rf(x, y, x + w, y + 1), OCG_COL_BORDER);
        y += 8;
        ocg_draw_text(rt, "AI-generated summarization may be inaccurate.", ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
        y += 24;
    }
    ocg_gfx_clip_pop(rt);
    float content = y + g_sum_scroll - reg.top;
    float view = reg.bottom - reg.top;
    g_sum_max = content > view ? content - view : 0;
    if (g_sum_scroll > g_sum_max) g_sum_scroll = g_sum_max;
}

void ocg_summary_draw_summary_float(ocg_gfx *rt, const oca_model *m, float W, float H) {
    if (!ocg_ui_show_members() || ocg_ui_rp_mode() != OCG_RP_SUMMARY || !m || !m->summary_open || m->summary_loading) return;
    const oca_summary_view *v = &m->summary;
    char tip[600];
    if (ocg_draw_in_rect(g_sum_count_r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) {
        snprintf(tip, sizeof tip, "%llu message%s", (unsigned long long)v->count, v->count == 1 ? "" : "s");
        ocg_draw_tip_below(rt, g_sum_count_r, tip, 0, W);
        return;
    }
    if (ocg_draw_in_rect(g_sum_people_r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) {
        /* Who posted, each agent named as one (docs/details/MCP.md §7). */
        tip[0] = '\0';
        size_t tw = 0, np = v->n_posters;
        for (size_t i = 0; i < np && tw < sizeof tip; i++) {
            const char *sep = i == 0 ? "" : np == 2 ? " and " : i + 1 == np ? ", and " : ", ";
            int ag = oca_model_user_is_agent(m, v->posters[i].id);
            int k = snprintf(tip + tw, sizeof tip - tw, "%s%s%s", sep, v->posters[i].name, ag ? " (Agent)" : "");
            if (k < 0) break;
            tw += (size_t)k;
        }
        if (tip[0]) ocg_draw_tip_below(rt, g_sum_people_r, tip, 0, W);
        return;
    }
    int hit = -1;
    for (int i = 0; i < g_n_sumhits; i++) {
        if (ocg_draw_in_rect(g_sumhits[i].r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) { hit = i; break; }
    }
    if (hit < 0) return;
    if (g_sumhits[hit].kind == OCG_SH_TOGGLE) {
        ocg_draw_tip(rt, g_sumhits[hit].r, ocg_summary_sum_closed(m, (size_t)g_sumhits[hit].topic) ? "More detail" : "Less detail", NULL, 0, W);
        return;
    }
    const oca_summary_source *src = oca_summary_source_of(v, g_sumhits[hit].mid);
    if (!src) return;
    ocg_rectf a = g_sumhits[hit].r;
    float cw = 340, pad = 14;
    float x0 = a.left - 40;
    if (x0 + cw > W - 8) x0 = W - 8 - cw;
    if (x0 < 8) x0 = 8;
    /* The message, to four lines at most. */
    float tw = cw - 2 * pad, lh = ocg_draw_body()->line_h > 4.0f ? ocg_draw_body()->line_h : 20.0f;
    char body[400];
    snprintf(body, sizeof body, "%s", src->text);
    while (strlen(body) > 4 && ocg_draw_text_height(body, ocg_draw_body(), tw) > 4 * lh + 1) {
        size_t n = strlen(body);
        if (n > 4 && !strcmp(body + n - 3, "\xE2\x80\xA6")) n -= 3;
        n = n * 9 / 10;
        while (n > 0 && body[n] != ' ') n--;
        if (!n) break;
        snprintf(body + n, sizeof body - n, "%s", "\xE2\x80\xA6");
    }
    if (strlen(src->text) >= sizeof body - 1 && !strstr(body, "\xE2\x80\xA6")) {
        size_t n = strlen(body);
        snprintf(body + (n > 4 ? n - 4 : 0), 5, "%s", "\xE2\x80\xA6");
    }
    char where[96], place[128], when[48];
    sum_where(m, where, sizeof where);
    if (src->parent) snprintf(place, sizeof place, "Thread in %s", where);
    else snprintf(place, sizeof place, "%s", where);
    oca_summary_when(src->at, (uint64_t)ocg_ui_app_time() * 1000u, ocg_ui_pref_time24(), when, sizeof when);
    float bh = ocg_draw_text_height(body, ocg_draw_body(), tw);
    float ch = pad + 40 + 10 + bh + 10 + 18 + pad;
    float y0 = a.bottom + 6;
    if (y0 + ch > H - 8) y0 = a.top - 6 - ch;
    if (y0 < 8) y0 = 8;
    ocg_rectf card = ocg_draw_rf(x0, y0, x0 + cw, y0 + ch);
    ocg_draw_fill_round(rt, ocg_draw_rf(card.left + 1, card.top + 3, card.right + 1, card.bottom + 3), OCG_R_CONTROL + 2, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, card, OCG_R_CONTROL + 2, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, card, OCG_R_CONTROL + 2, OCG_COL_BORDER, 1.0f);
    float cx = card.left + pad, cy = card.top + pad;
    ocg_draw_user_avatar(rt, m, src->author_id, src->author, ocg_draw_rf(cx, cy, cx + 36, cy + 36), ocg_draw_ui_b());
    ocg_draw_text(rt, src->author, ocg_draw_ui_b(), ocg_draw_rf(cx + 46, cy - 1, card.right - pad, cy + 19), OCG_COL_TEXT);
    ocg_draw_text(rt, place, ocg_draw_meta(), ocg_draw_rf(cx + 46, cy + 19, card.right - pad, cy + 39), OCG_COL_MUTED);
    cy += 50;
    ocg_draw_text(rt, body, ocg_draw_body(), ocg_draw_rf(cx, cy, cx + tw, cy + bh), OCG_COL_TEXT);
    cy += bh + 10;
    ocg_draw_text(rt, when, ocg_draw_meta(), ocg_draw_rf(cx, cy, cx + tw, cy + 18), OCG_COL_MUTED);
}

void ocg_summary_hit_run(ocg_window *hwnd, int i) {
    const oca_model *m = ocg_ui_model();
    if (!m || i < 0 || i >= g_n_sumhits) return;
    if (g_sumhits[i].kind == OCG_SH_TOGGLE) sum_toggle(m, g_sumhits[i].topic);
    else if (g_sumhits[i].kind == OCG_SH_RETRY) {
        if (ocg_ui_client() && oca_client_summary_retry(ocg_ui_client())) g_sum_scroll = 0;
    } else if (g_sumhits[i].kind == OCG_SH_NOTIFY || g_sumhits[i].kind == OCG_SH_CANCEL) {
        int notify = g_sumhits[i].kind == OCG_SH_NOTIFY;
        if (ocg_ui_client()) {
            if (notify) oca_client_summary_detach(ocg_ui_client());
            else oca_client_summary_cancel(ocg_ui_client());
        }
        ocg_ui_rp_pop();
        ocg_composer_layout_composer(hwnd);
        ocg_feedback_confirm(notify ? "We'll let you know when your summary is ready." : "Summary canceled.");
    } else {
        ocg_history_jump_mid_set(g_sumhits[i].mid);
        ocg_history_jump_deadline_set(ocg_ui_now_ms() + 1500);
    }
    ocg_ui_invalidate();
}

/* A thread's summary (REQ-310), shown in the summary pane as the others are. */
void ocg_summary_thread_start(ocg_window *hwnd, uint64_t cid, uint64_t root) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m || !cid || !root || !oca_model_summarize_available(m)) return;
    if (oca_client_summarize_thread(ocg_ui_client(), cid, root)) {
        g_sum_scroll = 0;
        ocg_ui_rp_push(OCG_RP_SUMMARY);
        ocg_composer_layout_composer(hwnd);
    }
}

void ocg_summary_summarize_start(ocg_window *hwnd, uint64_t cid, uint8_t scope, uint64_t rs, uint64_t re) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m || !cid || !oca_model_summarize_available(m)) return;
    if (cid != ocg_ui_sel()) ocg_ui_select_channel(cid);
    if (oca_client_summarize(ocg_ui_client(), cid, scope, rs, re)) {
        g_sum_scroll = 0;
        ocg_ui_rp_push(OCG_RP_SUMMARY);
        ocg_composer_layout_composer(hwnd);
    }
}

void ocg_summary_summarize_file(ocg_window *hwnd, uint64_t cid, uint64_t aid, const char *name) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m || !cid || !aid || !oca_model_summarize_available(m)) return;
    if (oca_client_summarize_file(ocg_ui_client(), cid, aid, name)) {
        g_sum_scroll = 0;
        ocg_ui_rp_push(OCG_RP_SUMMARY);
        ocg_composer_layout_composer(hwnd);
    }
}

void ocg_summary_open_notice(ocg_window *hwnd, uint64_t id, uint64_t cid, uint8_t scope) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m || !id || !cid) return;
    if (cid != ocg_ui_sel()) ocg_ui_select_channel(cid);
    if (oca_client_summary_open_notice(ocg_ui_client(), id, cid, scope)) {
        g_sum_scroll = 0;
        ocg_ui_rp_push(OCG_RP_SUMMARY);
        ocg_composer_layout_composer(hwnd);
    }
}

/* This component's state, as the other components reach it. */
oca_sumcal *ocg_summary_sr_cal(void) { return &g_sr_cal; }
uint64_t  ocg_summary_sr_cid(void) { return g_sr_cid; }
const ocg_rectf *ocg_summary_sr_erect(void) { return g_sr_erect; }
ocg_rectf ocg_summary_sr_prev(void) { return g_sr_prev; }
ocg_rectf ocg_summary_sr_next(void) { return g_sr_next; }
const ocg_calday *ocg_summary_sr_days(void) { return g_sr_days; }
int       ocg_summary_n_sr_days(void) { return g_n_sr_days; }
const ocg_sumhits *ocg_summary_sumhits(void) { return g_sumhits; }
int   ocg_summary_n_sumhits(void) { return g_n_sumhits; }
void  ocg_summary_n_sumhits_set(int n) { g_n_sumhits = n; }
float ocg_summary_sum_scroll(void) { return g_sum_scroll; }
void  ocg_summary_sum_scroll_set(float y) { g_sum_scroll = y; }
float ocg_summary_sum_max(void) { return g_sum_max; }
ocg_rectf ocg_summary_sum_count_r(void) { return g_sum_count_r; }
ocg_rectf ocg_summary_sum_people_r(void) { return g_sum_people_r; }
