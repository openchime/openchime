/* The composer: the table editor (MARKDOWN.md §6). */

#include "ocg/composer.h"
#include "ocg/composer.priv.h"
#include "ocg/bars.h"
#include "ocg/crash.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

#define TE_CHH   OCG_UIS(30.0f)        /* the column strip over the grid */

#define TE_GUT   OCG_UIS(34.0f)        /* the rows' remove buttons, right of the grid */

#define TE_PX    OCG_UIS(8.0f)         /* a cell's padding across */

#define TE_PY    OCG_UIS(7.0f)         /* ...and down */

#define TE_COLW  OCG_UIS(120.0f)       /* a column, at least */

#define TE_VIEW  OCG_UIS(320.0f)       /* the most of the grid shown before it scrolls */

#define TE_LINES 4                 /* lines a cell shows when it is not being typed in */

/* The fixed parts around the grid: the controls over it, the column strip, the
 * add buttons under it and a refusal. */
#define TE_TOP  (OCG_UIS(2.0f) + OCG_UIS(30.0f) + OCG_UIS(14.0f) + TE_CHH + OCG_UIS(2.0f))

#define TE_TAIL (OCG_UIS(10.0f) + OCG_UIS(30.0f) + (g_te_err ? OCG_UIS(22.0f) : 0.0f))

static int       g_te_mode;                 /* 0 a new table, 1 a card's */

static ocg_wch    g_te_ch;                   /* the card being edited */

static oca_table *g_te_t;                    /* the table as it is being made */

static uint32_t  g_te_r;                    /* the cell being typed in: its row, 0 the header */

static uint8_t   g_te_c;                    /* ...and its column */

static int       g_te_quiet;                /* the editor is filling its own field */

static int       g_te_reveal;               /* scroll the cell being typed in into view */

static float     g_te_sx;

static float     g_te_sy;

static float     g_te_sxmax;

static float     g_te_symax;

static ocg_rectf     g_te_view;                 /* the grid's viewport, which the wheel scrolls */

static const char *g_te_err;

static ocg_rectf     g_te_minus;

static ocg_rectf     g_te_plus;

static ocg_rectf     g_te_hdr;

static ocg_rectf     g_te_addrow;

static ocg_rectf     g_te_addcol;

static ocg_rectf     g_te_align[OCA_TABLE_MAX_COLS][3];

static ocg_rectf     g_te_rmcol[OCA_TABLE_MAX_COLS];

static ocg_te_cellhit g_te_cells[OCG_TE_CELLHITS];

static int       g_n_te_cells;

static ocg_te_rowhit g_te_rmrow[OCG_TE_ROWHITS];

static int       g_n_te_rmrow;

static uint32_t te_first_row(void) { return g_te_t && g_te_t->header ? 0 : 1; }

/* The ocg_field shows cell (g_te_r, g_te_c), its text as the table holds it. */
static void te_load(void) {
    g_te_quiet = 1;
    ocg_field_set(ocg_field_te_field(), oca_table_cell(g_te_t, g_te_r, g_te_c));
    g_te_quiet = 0;
}

static void te_focus(uint32_t r, int c) {
    if (!g_te_t) return;
    if (r < te_first_row()) r = te_first_row();
    if (r > g_te_t->rows) r = g_te_t->rows;
    if (c < 0) c = 0;
    if (c >= g_te_t->cols) c = g_te_t->cols - 1;
    g_te_r = r; g_te_c = (uint8_t)c;
    te_load();
    ocg_field_show(ocg_field_te_field(), 1);
    ocg_field_focus_set(ocg_field_te_field());
    g_te_reveal = 1;
    ocg_ui_invalidate();
}

/* What is typed goes into the table as it is typed. */
static void te_changed(ocg_field *f) {
    if (g_te_quiet || !g_te_t) return;
    oca_table_set(g_te_t, g_te_r, g_te_c, f->buf);
    g_te_err = NULL;
    ocg_ui_invalidate();
}

static int te_add_row(void) {
    if (!g_te_t || oca_table_insert_row(g_te_t, g_te_t->rows + 1) != 0) {
        g_te_err = "A table can have at most 200 rows.";
        ocg_ui_invalidate();
        return 0;
    }
    te_focus(g_te_t->rows, 0);
    return 1;
}

static int te_add_col(void) {
    if (!g_te_t || oca_table_insert_col(g_te_t, g_te_t->cols) != 0) {
        g_te_err = "A table can have at most 20 columns.";
        ocg_ui_invalidate();
        return 0;
    }
    te_focus(g_te_r, g_te_t->cols - 1);
    return 1;
}

static int te_rm_row(uint32_t r) {
    if (!g_te_t || r < 1 || oca_table_remove_row(g_te_t, r) != 0) return 0;
    te_focus(g_te_r > g_te_t->rows ? g_te_t->rows : g_te_r, g_te_c);
    return 1;
}

static int te_rm_col(int c) {
    if (!g_te_t || c < 0 || c >= g_te_t->cols || oca_table_remove_col(g_te_t, (uint8_t)c) != 0) return 0;
    te_focus(g_te_r, g_te_c >= g_te_t->cols ? g_te_t->cols - 1 : g_te_c);
    return 1;
}

/* The column count, set: columns added at the right or taken from it. */
static int te_set_cols(int n) {
    if (!g_te_t || n < 1 || n > OCA_TABLE_MAX_COLS) return 0;
    while (g_te_t->cols < n) if (oca_table_insert_col(g_te_t, g_te_t->cols) != 0) return 0;
    while (g_te_t->cols > n) if (oca_table_remove_col(g_te_t, (uint8_t)(g_te_t->cols - 1)) != 0) return 0;
    te_focus(g_te_r, g_te_c);
    return 1;
}

static void te_set_header(int on) {
    if (!g_te_t) return;
    g_te_t->header = on ? 1 : 0;
    te_focus(on ? g_te_r : (g_te_r ? g_te_r : 1), g_te_c);
}

/* Tab and Shift+Tab: across the row and on to the next, a new row after the
 * last cell, as a spreadsheet takes a list typed straight in. */
static void te_step(int dir) {
    int c = g_te_c + dir;
    uint32_t r = g_te_r;
    if (c >= g_te_t->cols) {
        if (r >= g_te_t->rows) { te_add_row(); return; }
        c = 0; r++;
    } else if (c < 0) {
        if (r <= te_first_row()) return;
        c = g_te_t->cols - 1; r--;
    }
    te_focus(r, c);
    ocg_field_select_all(ocg_field_te_field());
}

/* The field's keys, ahead of its own: Enter down a row (a new one after the
 * last), Shift+Enter left to the ocg_field as a line break, Ctrl+Enter Insert or
 * Save; Tab across; Up and Down on to the cell above or below from the first
 * or last line of this one; Esc cancels. */
static int te_key(ocg_field *f, int key, int ctrl, int shift) {
    if (!ocg_ui_te_open() || !g_te_t) return 0;
    if (key == OCG_KEY_ESCAPE) { ocg_ui_modal_finish(0); return 1; }
    if (key == OCG_KEY_TAB) { te_step(shift ? -1 : 1); return 1; }
    if (key == OCG_KEY_RETURN) {
        if (ctrl) { ocg_composer_te_submit(); return 1; }
        if (shift) return 0;
        if (g_te_r >= g_te_t->rows) te_add_row();
        else te_focus(g_te_r + 1, g_te_c);
        return 1;
    }
    if ((key == OCG_KEY_UP || key == OCG_KEY_DOWN) && !shift) {
        int up = key == OCG_KEY_UP, edge = 1;
        if (up) { for (int i = 0; i < f->caret; i++) if (f->buf[i] == '\n') { edge = 0; break; } }
        else    { for (int i = f->caret; i < f->len; i++) if (f->buf[i] == '\n') { edge = 0; break; } }
        if (!edge) return 0;
        if (up && g_te_r > te_first_row()) { te_focus(g_te_r - 1, g_te_c); return 1; }
        if (!up && g_te_r < g_te_t->rows) { te_focus(g_te_r + 1, g_te_c); return 1; }
        return 0;
    }
    return 0;
}

void ocg_composer_te_open(ocg_window *hwnd, ocg_wch ch) {
    if (ocg_ui_modal_open()) return;
    const oca_table *src = ch ? ocg_composer_ed_tab_at(ch) : NULL;
    if (ch && !src) return;
    oca_table *t = src ? oca_table_copy(src) : oca_table_new(3, 2);
    if (!t) return;
    static int init;
    if (!init) {
        ocg_field_init(ocg_field_te_field(), "", 1, 0);
        ocg_field_te_field()->key = te_key;
        ocg_field_te_field()->changed = te_changed;
        ocg_field_te_field()->fmt = NULL;
        init = 1;
    }
    ocg_composer_pastechoice_close();
    ocg_composer_ac_close();
    if (ocg_ui_pal_open())  ocg_ui_palette_close(hwnd);
    if (ocg_ui_pick_open()) ocg_ui_picker_close(hwnd);
    ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
    ocg_menu_submenu_close();
    ocg_ui_more_open_set(0);
    oca_table_free(g_te_t);
    g_te_t = t;
    g_te_mode = ch != 0;
    g_te_ch = ch;
    g_te_err = NULL;
    g_te_sx = g_te_sy = 0;
    ocg_ui_te_open_set(1);
    te_focus(te_first_row(), 0);
    ocg_field_select_all(ocg_field_te_field());
    if (hwnd) { ocg_ui_invalidate(); ocg_ui_paint_now(); }
}

void ocg_composer_te_closed(void) {
    ocg_field_show(ocg_field_te_field(), 0);
    ocg_field_te_field()->box = ocg_draw_rf(0, 0, 0, 0);
    oca_table_free(g_te_t);
    g_te_t = NULL;
    g_te_ch = 0;
    g_te_err = NULL;
    g_te_view = g_te_minus = g_te_plus = g_te_hdr = g_te_addrow = g_te_addcol = ocg_draw_rf(0, 0, 0, 0);
    g_n_te_cells = g_n_te_rmrow = 0;
    ocg_composer_nm_to_focus_set(0);
    ocg_composer_ed_focus(ocg_bars_main());
    ocg_ui_invalidate();
}

static int te_cell_empty(const char *s) {
    for (; s && *s; s++) if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') return 0;
    return 1;
}

int ocg_composer_te_submit(void) {
    if (!ocg_ui_te_open() || !g_te_t) return 0;
    oca_table *t = g_te_t;
    while (t->rows > 1) {
        int empty = 1;
        for (uint8_t k = 0; k < t->cols && empty; k++) empty = te_cell_empty(oca_table_cell(t, t->rows, k));
        if (!empty || oca_table_remove_row(t, t->rows) != 0) break;
    }
    int any = 0;
    for (uint32_t r = t->header ? 0 : 1; r <= t->rows && !any; r++)
        for (uint8_t k = 0; k < t->cols && !any; k++) any = !te_cell_empty(oca_table_cell(t, r, k));
    if (!any) {
        g_te_err = "The table is empty. Type something into a cell first.";
        te_focus(te_first_row(), 0);
        return 0;
    }
    char *md = oca_table_to_markdown(t);
    size_t mdl = md ? strlen(md) : 0;
    free(md);
    if (!mdl || mdl > OCW_MAX_BODY_SIZE) {
        g_te_err = "This table is larger than a message can carry.";
        ocg_ui_invalidate();
        return 0;
    }
    oca_table *out = oca_table_copy(t);
    if (!out) return 0;
    int mode = g_te_mode;
    ocg_wch was = g_te_ch;
    ocg_ui_modal_finish(0);                          /* the ocg_field and the copy go; the keys come back */
    int at = mode ? ocg_composer_ed_tab_index(was) : -1;
    if (at < 0) return ocg_composer_ed_tab_insert(ocg_bars_main(), out);
    ocg_wch ch = ocg_composer_ed_tab_new(out);
    if (!ch) { ocg_composer_hint("A message can hold no more tables.", 1); return 0; }
    ocg_composer_ed_intent_clear();
    ocg_composer_ed_begin_edit();
    ocg_composer_ed()[at] = ch;
    ocg_composer_ed_anchor_set(at + 1); ocg_composer_ed_caret_set(at + 1);
    ocg_composer_ed_invalidate_layout();
    ocg_composer_ed_changed(ocg_bars_main());
    return 1;
}

/* A cell's height when it is not being typed in, in lines. */
static int te_cell_lines(const char *s) {
    int n = 1;
    for (; s && *s; s++) if (*s == '\n') n++;
    return n > TE_LINES ? TE_LINES : n;
}

static float te_colw(float vw) {
    float w = g_te_t && g_te_t->cols ? vw / (float)g_te_t->cols : vw;
    return w < TE_COLW ? TE_COLW : w;
}

/* Row `r`'s height at column width `cw`: its tallest cell, the one being typed
 * in at the lines its ocg_field wraps to. */
static float te_row_h(uint32_t r, float cw) {
    int lines = 1;
    ocg_field_te_field()->fmt = ocg_draw_ui_w();                  /* rebuilt with the text size; never a stale one */
    for (uint8_t k = 0; k < g_te_t->cols; k++) {
        int n = te_cell_lines(oca_table_cell(g_te_t, r, k));
        if (r == g_te_r && k == g_te_c) {
            n = ocg_field_line_count(ocg_field_te_field(), cw - 2 * TE_PX);
            if (n > 6) n = 6;
        }
        if (n > lines) lines = n;
    }
    return (float)lines * ocg_draw_ui()->line_h + 2 * TE_PY;
}

static float te_rows_h(float cw) {
    float h = 0;
    for (uint32_t r = te_first_row(); g_te_t && r <= g_te_t->rows; r++) h += te_row_h(r, cw);
    return h;
}

float ocg_composer_te_body_h(void) {
    if (!g_te_t) return OCG_UIS(200.0f);
    float vw = OCG_UIS(720.0f) - 2 * OCG_MODAL_PAD - TE_GUT;
    float h = te_rows_h(te_colw(vw));
    if (h > TE_VIEW) h = TE_VIEW;
    return TE_TOP + h + TE_TAIL + OCG_UIS(4.0f);
}

/* Three short bars, aligned as the column will be: the alignment buttons. */
static void te_align_icon(ocg_gfx *rt, ocg_rectf b, int al, uint32_t c) {
    float cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2;
    float w[3] = { 10.0f, 6.0f, 8.0f };
    for (int i = 0; i < 3; i++) {
        float y = cy - 4.0f + (float)i * 3.6f, x;
        if (al == 0)      x = cx - 5.0f;
        else if (al == 1) x = cx - w[i] / 2;
        else              x = cx + 5.0f - w[i];
        ocg_composer_fmt_bar(rt, x, y, w[i], 1.4f, c);
    }
}

/* A row of the controls: an icon button, its hover plate under it. */
static void te_icon_btn(ocg_gfx *rt, ocg_rectf b, int icon, int live) {
    int hov = live && ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    if (hov) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
    float ih = OCG_UIS(14.0f), bw = b.right - b.left, bh = b.bottom - b.top;
    ocg_draw_lucide(rt, icon, ocg_draw_rf(b.left + (bw - ih) / 2, b.top + (bh - ih) / 2, b.left + (bw + ih) / 2, b.top + (bh + ih) / 2),
                !live ? OCG_COL_FAINT : hov ? OCG_COL_TEXT : OCG_COL_MUTED);
}

/* "Add row" and "Add column": the poll card's Add option, twice. */
static ocg_rectf te_add_btn(ocg_gfx *rt, float x, float y, const char *lbl) {
    float ih = OCG_UIS(14.0f), tw = ocg_draw_text_width(lbl, ocg_draw_ui());
    ocg_rectf a = ocg_draw_rf(x, y, x + OCG_UIS(8.0f) + ih + OCG_UIS(8.0f) + tw + OCG_UIS(10.0f), y + OCG_UIS(28.0f));
    if (ocg_draw_in_rect(a, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, a, OCG_R_CONTROL, OCG_COL_HOVER);
    float iy = (a.top + a.bottom) / 2 - ih / 2;
    ocg_draw_lucide(rt, OCP_ICON_PLUS, ocg_draw_rf(a.left + OCG_UIS(8.0f), iy, a.left + OCG_UIS(8.0f) + ih, iy + ih), OCG_COL_ACCENT);
    ocg_draw_text(rt, lbl, ocg_draw_ui(), ocg_draw_rf(a.left + OCG_UIS(8.0f) + ih + OCG_UIS(8.0f), a.top, a.right, a.bottom), OCG_COL_ACCENT);
    return a;
}

void ocg_composer_draw_table_editor(ocg_gfx *rt, ocg_rectf body) {
    oca_table *t = g_te_t;
    g_te_minus = g_te_plus = g_te_hdr = g_te_addrow = g_te_addcol = g_te_view = ocg_draw_rf(0, 0, 0, 0);
    memset(g_te_align, 0, sizeof g_te_align);
    memset(g_te_rmcol, 0, sizeof g_te_rmcol);
    g_n_te_cells = g_n_te_rmrow = 0;
    ocg_field_te_field()->box = ocg_draw_rf(0, 0, 0, 0);
    if (!t) return;
    float y = body.top + OCG_UIS(2.0f), x = body.left;

    /* The column count and the header row. */
    const char *lbl = "Columns";
    float lw = ocg_draw_text_width(lbl, ocg_draw_ui_b());
    ocg_draw_text(rt, lbl, ocg_draw_ui_b(), ocg_draw_rf(x, y, x + lw + 2, y + OCG_UIS(30.0f)), OCG_COL_TEXT);
    x += lw + OCG_UIS(12.0f);
    ocg_rectf st = ocg_draw_rf(x, y + OCG_UIS(1.0f), x + OCG_UIS(104.0f), y + OCG_UIS(29.0f));
    ocg_draw_fill_round(rt, st, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, st, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    g_te_minus = t->cols > 1 ? ocg_draw_rf(st.left + 1, st.top + 1, st.left + OCG_UIS(32.0f), st.bottom - 1) : ocg_draw_rf(0, 0, 0, 0);
    g_te_plus = t->cols < OCA_TABLE_MAX_COLS ? ocg_draw_rf(st.right - OCG_UIS(32.0f), st.top + 1, st.right - 1, st.bottom - 1)
                                            : ocg_draw_rf(0, 0, 0, 0);
    {
        ocg_rectf mb = ocg_draw_rf(st.left + 1, st.top + 1, st.left + OCG_UIS(32.0f), st.bottom - 1);
        int live = t->cols > 1, hov = live && ocg_draw_in_rect(mb, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hov) ocg_draw_fill_round(rt, mb, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_composer_fmt_bar(rt, (mb.left + mb.right) / 2 - OCG_UIS(5.0f), (mb.top + mb.bottom) / 2 - 0.7f, OCG_UIS(10.0f), 1.6f,
                !live ? OCG_COL_FAINT : hov ? OCG_COL_TEXT : OCG_COL_MUTED);
        te_icon_btn(rt, ocg_draw_rf(st.right - OCG_UIS(32.0f), st.top + 1, st.right - 1, st.bottom - 1), OCP_ICON_PLUS,
                    t->cols < OCA_TABLE_MAX_COLS);
        char n[8]; snprintf(n, sizeof n, "%u", (unsigned)t->cols);
        int was = ocg_draw_ui()->align;
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, n, ocg_draw_ui(), ocg_draw_rf(st.left + OCG_UIS(32.0f), st.top, st.right - OCG_UIS(32.0f), st.bottom), OCG_COL_TEXT);
        ocg_draw_ui()->align = was;
    }
    x = st.right + OCG_UIS(28.0f);
    {
        const char *hl = "Header row";
        ocg_rectf box = ocg_draw_rf(x + OCG_UIS(1.0f), y + OCG_UIS(5.0f), x + OCG_UIS(21.0f), y + OCG_UIS(25.0f));
        ocg_draw_fill_round(rt, box, OCG_R_CONTROL, t->header ? OCG_COL_ACCENT : OCG_COL_INPUT);
        if (!t->header) ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        if (t->header) {
            int oa = ocg_draw_meta()->align;
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "\xE2\x9C\x93", ocg_draw_meta(), box, OCG_COL_ON_ACCENT);
            ocg_draw_meta()->align = oa;
        }
        ocg_draw_text(rt, hl, ocg_draw_ui(), ocg_draw_rf(x + OCG_UIS(31.0f), y, x + OCG_UIS(31.0f) + ocg_draw_text_width(hl, ocg_draw_ui()) + 4, y + OCG_UIS(30.0f)),
                  OCG_COL_TEXT);
        g_te_hdr = ocg_draw_rf(x, y, x + OCG_UIS(31.0f) + ocg_draw_text_width(hl, ocg_draw_ui()) + OCG_UIS(6.0f), y + OCG_UIS(30.0f));
    }
    {
        char sum[64];
        snprintf(sum, sizeof sum, "%u column%s \xC3\x97 %u row%s", (unsigned)t->cols, t->cols == 1 ? "" : "s",
                 (unsigned)t->rows, t->rows == 1 ? "" : "s");
        ocg_draw_text(rt, sum, ocg_draw_meta_r(), ocg_draw_rf(g_te_hdr.right + OCG_UIS(10.0f), y, body.right, y + OCG_UIS(30.0f)), OCG_COL_MUTED);
    }
    y += OCG_UIS(30.0f) + OCG_UIS(14.0f);

    /* The grid: a strip over each column with its alignment and its remove,
     * then the rows, scrolling within TE_VIEW; each row's remove in a gutter
     * that stays put while the columns scroll across. */
    float vx0 = body.left, vx1 = body.right - TE_GUT, vw = vx1 - vx0;
    float cw = te_colw(vw), gw = cw * (float)t->cols;
    g_te_sxmax = gw > vw ? gw - vw : 0;
    float total = te_rows_h(cw);
    float avail = body.bottom - (y + TE_CHH + OCG_UIS(2.0f)) - TE_TAIL;
    float vh = total < avail ? total : avail;
    if (vh < OCG_UIS(40.0f)) vh = total < OCG_UIS(40.0f) ? total : OCG_UIS(40.0f);
    g_te_symax = total > vh ? total - vh : 0;
    uint32_t r0 = te_first_row();
    if (g_te_reveal) {
        /* The cell being typed in, in view. */
        float ry = 0;
        for (uint32_t r = r0; r < g_te_r; r++) ry += te_row_h(r, cw);
        float rh = te_row_h(g_te_r, cw), cx0 = cw * (float)g_te_c;
        if (ry < g_te_sy) g_te_sy = ry;
        if (ry + rh > g_te_sy + vh) g_te_sy = ry + rh - vh;
        if (cx0 < g_te_sx) g_te_sx = cx0;
        if (cx0 + cw > g_te_sx + vw) g_te_sx = cx0 + cw - vw;
        g_te_reveal = 0;
    }
    if (g_te_sx > g_te_sxmax) g_te_sx = g_te_sxmax;
    if (g_te_sx < 0) g_te_sx = 0;
    if (g_te_sy > g_te_symax) g_te_sy = g_te_symax;
    if (g_te_sy < 0) g_te_sy = 0;

    /* The column strip. */
    ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(vx0, y, vx1, y + TE_CHH)));
    for (uint8_t k = 0; k < t->cols; k++) {
        float cx = vx0 - g_te_sx + cw * (float)k;
        if (cx + cw < vx0 || cx > vx1) continue;
        uint8_t al = t->align[k];
        int cur = al == OCT_RT_ALIGN_CENTER ? 1 : al == OCT_RT_ALIGN_RIGHT ? 2 : 0;
        for (int a = 0; a < 3; a++) {
            ocg_rectf b = ocg_draw_rf(cx + OCG_UIS(4.0f) + (float)a * OCG_UIS(26.0f), y + OCG_UIS(3.0f),
                         cx + OCG_UIS(4.0f) + (float)a * OCG_UIS(26.0f) + OCG_UIS(24.0f), y + OCG_UIS(27.0f));
            int hov = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            if (a == cur) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_SELECT);
            else if (hov) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
            te_align_icon(rt, b, a, a == cur || hov ? OCG_COL_TEXT : OCG_COL_MUTED);
            if (b.left >= vx0 && b.right <= vx1) g_te_align[k][a] = b;
        }
        char cn[24]; snprintf(cn, sizeof cn, "Column %u", (unsigned)k + 1);
        float lx = cx + OCG_UIS(4.0f) + 3 * OCG_UIS(26.0f) + OCG_UIS(6.0f), rx = cx + cw - (t->cols > 1 ? OCG_UIS(30.0f) : OCG_UIS(6.0f));
        if (rx - lx > OCG_UIS(30.0f)) ocg_draw_text(rt, cn, ocg_draw_meta(), ocg_draw_rf(lx, y, rx, y + OCG_UIS(30.0f)), OCG_COL_MUTED);
        if (t->cols > 1) {
            ocg_rectf b = ocg_draw_rf(cx + cw - OCG_UIS(28.0f), y + OCG_UIS(3.0f), cx + cw - OCG_UIS(4.0f), y + OCG_UIS(27.0f));
            te_icon_btn(rt, b, OCP_ICON_CLOSE, 1);
            if (b.left >= vx0 && b.right <= vx1) g_te_rmcol[k] = b;
        }
    }
    ocg_gfx_clip_pop(rt);
    y += TE_CHH + OCG_UIS(2.0f);

    /* The rows. */
    ocg_rectf view = ocg_draw_rf(vx0, y, vx1, y + vh);
    g_te_view = ocg_draw_rf(vx0, y, body.right, y + vh);
    float gright = vx0 - g_te_sx + gw < vx1 ? vx0 - g_te_sx + gw : vx1;
    ocg_gfx_clip_push(rt, ocg_draw_gr(view));
    float ry = y - g_te_sy;
    for (uint32_t r = r0; r <= t->rows; r++) {
        float rh = te_row_h(r, cw);
        if (ry > view.bottom) break;
        if (ry + rh >= view.top) {
            if (r == 0) ocg_draw_fill_rect_a(rt, ocg_draw_rf(vx0, ry, gright, ry + rh), OCG_COL_TEXT, 0.06f);
            for (uint8_t k = 0; k < t->cols; k++) {
                float cx = vx0 - g_te_sx + cw * (float)k;
                if (cx + cw < vx0 || cx > vx1) continue;
                ocg_rectf cb = ocg_draw_rf(cx, ry, cx + cw, ry + rh);
                if (g_n_te_cells < OCG_TE_CELLHITS) {
                    ocg_rectf vis = ocg_draw_rf(cb.left > view.left ? cb.left : view.left, cb.top > view.top ? cb.top : view.top,
                                   cb.right < view.right ? cb.right : view.right,
                                   cb.bottom < view.bottom ? cb.bottom : view.bottom);
                    g_te_cells[g_n_te_cells++] = (ocg_te_cellhit){ r, k, vis };
                }
                ocg_fmtw *fm = r == 0 ? ocg_draw_ui_b() : ocg_draw_ui();
                uint8_t al = t->align[k];
                int sta = al == OCT_RT_ALIGN_CENTER ? ST_ALIGN_CENTER : al == OCT_RT_ALIGN_RIGHT ? ST_ALIGN_RIGHT
                                                                                              : ST_ALIGN_LEFT;
                if (r == g_te_r && k == g_te_c) {
                    ocg_rectf in = ocg_draw_rf(cb.left + 1, cb.top + 1, cb.right - 1, cb.bottom - 1);
                    ocg_draw_fill(rt, in, OCG_COL_INPUT);
                    ocg_draw_stroke_round(rt, in, 2.0f, OCG_COL_ACCENT, 1.5f);
                    ocg_field_draw(rt, ocg_field_te_field(), ocg_draw_rf(cb.left + TE_PX, cb.top + TE_PY, cb.right - TE_PX, cb.bottom - TE_PY),
                               OCG_COL_TEXT);
                    continue;
                }
                /* The cell's lines, each cut to the column. */
                const char *s = oca_table_cell(t, r, k);
                float ly = cb.top + TE_PY;
                for (int ln = 0; ln < TE_LINES && *s; ln++) {
                    const char *e = strchr(s, '\n');
                    size_t n = e ? (size_t)(e - s) : strlen(s);
                    char line[512];
                    if (n >= sizeof line) n = sizeof line - 1;
                    memcpy(line, s, n); line[n] = '\0';
                    int was = fm->align;
                    fm->align = sta;
                    if (line[0]) ocg_draw_text(rt, line, fm, ocg_draw_rf(cb.left + TE_PX, ly, cb.right - TE_PX, ly + ocg_draw_ui()->line_h),
                                           OCG_COL_TEXT);
                    fm->align = was;
                    ly += ocg_draw_ui()->line_h;
                    if (!e) break;
                    s = e + 1;
                }
            }
            /* The rule under the row, and the row's remove in the gutter. */
            ocg_draw_fill(rt, ocg_draw_rf(vx0, ry + rh - 1, gright, ry + rh), OCG_COL_BORDER);
            if (r >= 1 && t->rows > 1 && g_n_te_rmrow < OCG_TE_ROWHITS) {
                float d = OCG_UIS(24.0f), by = ry + (rh < OCG_UIS(34.0f) ? rh : OCG_UIS(34.0f)) / 2 - d / 2;
                ocg_rectf b = ocg_draw_rf(vx1 + (TE_GUT - d) / 2, by, vx1 + (TE_GUT + d) / 2, by + d);
                if (b.top >= view.top && b.bottom <= view.bottom) g_te_rmrow[g_n_te_rmrow++] = (ocg_te_rowhit){ r, b };
            }
        }
        ry += rh;
    }
    for (uint8_t k = 1; k < t->cols; k++) {
        float cx = vx0 - g_te_sx + cw * (float)k;
        if (cx > vx0 && cx < vx1) ocg_draw_fill(rt, ocg_draw_rf(cx, view.top, cx + 1, ry < view.bottom ? ry : view.bottom), OCG_COL_BORDER);
    }
    ocg_gfx_clip_pop(rt);
    ocg_draw_stroke_round(rt, ocg_draw_rf(vx0, view.top - TE_CHH - OCG_UIS(2.0f), gright, (ry < view.bottom ? ry : view.bottom)),
                 OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_fill(rt, ocg_draw_rf(vx0, view.top - 1, gright, view.top), OCG_COL_BORDER);
    /* The gutter is drawn unclipped by the grid: its buttons stay put. */
    for (int i = 0; i < g_n_te_rmrow; i++) te_icon_btn(rt, g_te_rmrow[i].b, OCP_ICON_CLOSE, 1);
    /* Scrollbars, thin, as the transcript's table has. */
    if (g_te_symax > 0) {
        float th = vh * vh / total, ty;
        if (th < OCG_UIS(24.0f)) th = OCG_UIS(24.0f);
        ty = view.top + (vh - th) * (g_te_sy / g_te_symax);
        ocg_draw_fill_round(rt, ocg_draw_rf(body.right - OCG_UIS(5.0f), ty, body.right - OCG_UIS(1.0f), ty + th), OCG_R_PILL, OCG_COL_FAINT);
    }
    if (g_te_sxmax > 0) {
        float tw = vw * vw / gw, tx;
        if (tw < OCG_UIS(24.0f)) tw = OCG_UIS(24.0f);
        tx = vx0 + (vw - tw) * (g_te_sx / g_te_sxmax);
        ocg_draw_fill_round(rt, ocg_draw_rf(tx, view.bottom + OCG_UIS(3.0f), tx + tw, view.bottom + OCG_UIS(7.0f)), OCG_R_PILL, OCG_COL_FAINT);
    }
    y = view.bottom + OCG_UIS(10.0f);

    /* Add row, Add column, and the keys. */
    g_te_addrow = te_add_btn(rt, body.left, y, "Add row");
    g_te_addcol = te_add_btn(rt, g_te_addrow.right + OCG_UIS(8.0f), y, "Add column");
    if (t->rows >= OCA_TABLE_MAX_ROWS) g_te_addrow = ocg_draw_rf(0, 0, 0, 0);
    if (t->cols >= OCA_TABLE_MAX_COLS) g_te_addcol = ocg_draw_rf(0, 0, 0, 0);
    ocg_draw_text(rt, "Tab: next cell \xC2\xB7 Enter: next row \xC2\xB7 Shift+Enter: new line", ocg_draw_meta_r(),
              ocg_draw_rf(g_te_addcol.right + OCG_UIS(12.0f), y, body.right, y + OCG_UIS(28.0f)), OCG_COL_MUTED);
    y += OCG_UIS(30.0f);
    if (g_te_err)
        ocg_draw_text(rt, g_te_err, ocg_draw_meta(), ocg_draw_rf(body.left, y + OCG_UIS(2.0f), body.right, y + OCG_UIS(22.0f)), OCG_COL_DANGER);
}

int ocg_composer_te_click(ocg_window *hwnd, int x, int y) {
    (void)hwnd;
    if (!g_te_t) return ocg_draw_in_rect(ocg_modal_card(), x, y);
    int done = 1;
    if (ocg_draw_in_rect(g_te_minus, x, y))       te_set_cols(g_te_t->cols - 1);
    else if (ocg_draw_in_rect(g_te_plus, x, y))   te_set_cols(g_te_t->cols + 1);
    else if (ocg_draw_in_rect(g_te_hdr, x, y))    te_set_header(!g_te_t->header);
    else if (ocg_draw_in_rect(g_te_addrow, x, y)) te_add_row();
    else if (ocg_draw_in_rect(g_te_addcol, x, y)) te_add_col();
    else {
        done = 0;
        for (int i = 0; i < g_n_te_rmrow && !done; i++)
            if (ocg_draw_in_rect(g_te_rmrow[i].b, x, y)) { te_rm_row(g_te_rmrow[i].r); done = 1; }
        for (uint8_t k = 0; k < g_te_t->cols && !done; k++) {
            if (ocg_draw_in_rect(g_te_rmcol[k], x, y)) { te_rm_col(k); done = 1; break; }
            for (int a = 0; a < 3; a++)
                if (ocg_draw_in_rect(g_te_align[k][a], x, y)) {
                    g_te_t->align[k] = (uint8_t)(a == 0 ? OCT_RT_ALIGN_LEFT : a == 1 ? OCT_RT_ALIGN_CENTER : OCT_RT_ALIGN_RIGHT);
                    te_focus(g_te_r, g_te_c);
                    done = 1;
                    break;
                }
        }
        for (int i = 0; i < g_n_te_cells && !done; i++)
            if (ocg_draw_in_rect(g_te_cells[i].b, x, y)) {
                te_focus(g_te_cells[i].r, g_te_cells[i].c);
                done = 1;
            }
    }
    if (done) { ocg_ui_invalidate(); return 1; }
    if (ocg_draw_in_rect(ocg_modal_card(), x, y)) { ocg_field_focus_set(ocg_field_te_field()); return 1; }
    return 0;
}

ocg_rectf ocg_composer_te_control_rect(uint64_t a) {
    if (!g_te_t) return ocg_draw_rf(0, 0, 0, 0);
    switch (a) {
    case OCG_TEA_MINUS:  return g_te_minus;
    case OCG_TEA_PLUS:   return g_te_plus;
    case OCG_TEA_HEADER: return g_te_hdr;
    case OCG_TEA_ADDROW: return g_te_addrow;
    case OCG_TEA_ADDCOL: return g_te_addcol;
    }
    if (a >= OCG_TEA_CELL) {
        uint32_t r = (uint32_t)((a - OCG_TEA_CELL) / 100); uint8_t c = (uint8_t)((a - OCG_TEA_CELL) % 100);
        for (int i = 0; i < g_n_te_cells; i++) if (g_te_cells[i].r == r && g_te_cells[i].c == c) return g_te_cells[i].b;
        return ocg_draw_rf(0, 0, 0, 0);
    }
    if (a >= OCG_TEA_RMROW) {
        for (int i = 0; i < g_n_te_rmrow; i++) if (g_te_rmrow[i].r == a - OCG_TEA_RMROW) return g_te_rmrow[i].b;
        return ocg_draw_rf(0, 0, 0, 0);
    }
    if (a >= OCG_TEA_RMCOL && a < OCG_TEA_RMCOL + OCA_TABLE_MAX_COLS) return g_te_rmcol[a - OCG_TEA_RMCOL];
    if (a >= OCG_TEA_ALIGN && a < OCG_TEA_ALIGN + 3 * OCA_TABLE_MAX_COLS) return g_te_align[(a - OCG_TEA_ALIGN) / 3][(a - OCG_TEA_ALIGN) % 3];
    return ocg_draw_rf(0, 0, 0, 0);
}

/* This component's state, as the other components reach it. */
int ocg_composer_te_mode(void) { return g_te_mode; }
oca_table *ocg_composer_te_t(void) { return g_te_t; }
float ocg_composer_te_sx(void) { return g_te_sx; }
void ocg_composer_te_sx_set(float v) { g_te_sx = v; }
float ocg_composer_te_sy(void) { return g_te_sy; }
void ocg_composer_te_sy_set(float v) { g_te_sy = v; }
float ocg_composer_te_sxmax(void) { return g_te_sxmax; }
float ocg_composer_te_symax(void) { return g_te_symax; }
ocg_rectf ocg_composer_te_view(void) { return g_te_view; }
ocg_rectf (*ocg_composer_te_align(void))[3] { return g_te_align; }
ocg_rectf *ocg_composer_te_rmcol(void) { return g_te_rmcol; }
ocg_te_cellhit *ocg_composer_te_cells(void) { return g_te_cells; }
int ocg_composer_n_te_cells(void) { return g_n_te_cells; }
ocg_te_rowhit *ocg_composer_te_rmrow(void) { return g_te_rmrow; }
int ocg_composer_n_te_rmrow(void) { return g_n_te_rmrow; }
