/* Split view (split.h). */

#include "ocg/split.h"

#include "ocg/feedback.h"
#include "ocg/field.h"
#include "ocg/msgtext.h"

static uint64_t  g_ch;               /* the conversation in it, 0 none */
static float     g_frac = OCG_SPLIT_FRAC_DEFAULT;
static int       g_dragging;
static ocg_rectf g_close, g_divider, g_body, g_box;
static ocg_field g_field;            /* its message box */
static uint64_t  g_marked;           /* the newest message marked read */

static int box_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)ctrl;
    if (key != OCG_KEY_RETURN || shift) return 0;
    if (g_ch && f->len > 0 && ocg_ui_client()) {
        oca_client_send(ocg_ui_client(), g_ch, f->buf);
        ocg_field_set(f, "");
        ocg_msgtext_thr_scroll_set(0);   /* to the newest, where it lands */
    }
    return 1;
}

void ocg_split_fields_create(void) {
    ocg_field_init(&g_field, "Message", 0, 0);
    g_field.key = box_key;
    g_field.maxlen = OCG_FIELD_BUF - 1;
    ocg_field_split_set(&g_field);
}

uint64_t ocg_split_channel(void) { return g_ch; }

void ocg_split_open(ocg_window *hwnd, uint64_t ch) {
    if (!ch) return;
    ocg_irect rc;
    ocg_ui_client_rect(hwnd, &rc);
    if (OCG_DIPF(rc.right - rc.left) < OCG_SPLIT_MIN_W) {
        ocg_feedback_failed("Split view needs a window at least 1,100 points wide.");
        return;
    }
    const oca_model *m = ocg_ui_model();
    if (m && m->thread_open && ocg_ui_client()) oca_client_close_thread(ocg_ui_client());
    if (g_ch != ch) {
        g_ch = ch;
        g_marked = 0;
        ocg_field_set(&g_field, "");
        ocg_msgtext_thr_scroll_set(0);
        if (ocg_ui_client()) oca_client_backfill(ocg_ui_client(), ch);
    }
    ocg_ui_invalidate();
}

void ocg_split_close(void) {
    if (!g_ch) return;
    g_ch = 0;
    g_dragging = 0;
    ocg_field_show(&g_field, 0);
    ocg_ui_invalidate();
}

float ocg_split_left(float left, float right) {
    if (!g_ch) return right;
    return right - (right - left) * g_frac;
}

void ocg_split_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    g_close = g_divider = g_body = g_box = ocg_draw_rf(0, 0, 0, 0);
    if (!g_ch) return;
    /* A thread, opened from either pane, takes the column back. */
    if (m->thread_open) { ocg_split_close(); return; }
    const oca_channel *c = oca_model_channel((oca_model *)m, g_ch);
    ocg_draw_fill(rt, reg, OCG_COL_BASE);
    g_divider = ocg_draw_rf(reg.left - 3, reg.top, reg.left + 3, reg.bottom);
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top, reg.left + 1, reg.bottom), OCG_COL_BORDER);
    ocg_draw_control("split.divider", "Split view divider", g_divider);

    /* Its header: the name, and Close. */
    float hh = 40;
    ocg_rectf head = ocg_draw_rf(reg.left + 1, reg.top, reg.right, reg.top + hh);
    ocg_draw_fill(rt, head, OCG_COL_HEADER);
    char title[OCW_MAX_CHANNEL_NAME + 8];
    const char *nm = c && c->name ? c->name : "";
    if (c && c->kind == OCW_CHANNEL_KIND_DM) snprintf(title, sizeof title, "%s", nm[0] ? nm : "Direct message");
    else snprintf(title, sizeof title, "#%s", nm);
    float cw = ocg_draw_text_width("Close", ocg_draw_meta()) + 24;
    g_close = ocg_draw_rf(head.right - 12 - cw, head.top + 6, head.right - 12, head.bottom - 6);
    ocg_draw_text(rt, title, ocg_draw_ui_b(), ocg_draw_rf(head.left + 16, head.top + 8, g_close.left - 8, head.bottom - 4),
                  OCG_COL_TEXT);
    ocg_draw_control("split.title", title, ocg_draw_rf(head.left + 16, head.top, g_close.left - 8, head.bottom));
    if (ocg_draw_in_rect(g_close, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, g_close, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_stroke_round(rt, g_close, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "Close", ocg_draw_meta(), g_close, OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    ocg_draw_control("split.close", "Close split view", g_close);
    ocg_draw_fill(rt, ocg_draw_rf(head.left, head.bottom - 1, head.right, head.bottom), OCG_COL_BORDER);

    /* Its message box, at the foot. */
    float bh = 44;
    g_box = ocg_draw_rf(reg.left + 12, reg.bottom - bh - 8, reg.right - 12, reg.bottom - 8);
    ocg_draw_fill_round(rt, g_box, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_box, OCG_R_CONTROL,
                          ocg_field_focus() == &g_field ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
    {
        static char ph[OCW_MAX_CHANNEL_NAME + 16];
        snprintf(ph, sizeof ph, "Message %s", title);
        g_field.placeholder = ph;
    }
    ocg_field_draw(rt, &g_field, ocg_draw_rf(g_box.left + 12, g_box.top + 10, g_box.right - 12, g_box.bottom - 10), OCG_COL_TEXT);
    ocg_draw_control("split.composer", g_field.len ? g_field.buf : g_field.placeholder, g_box);

    /* Its transcript, between. */
    g_body = ocg_draw_rf(reg.left + 1, head.bottom, reg.right, g_box.top - 8);
    if (!c || !c->n_msgs) {
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, c ? "No messages yet: say hello." : "Loading…", ocg_draw_ui(), g_body, OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
    } else {
        ocg_msgtext_draw_msglist(rt, m, c->msgs, c->n_msgs, g_body, OCG_MSGLIST_THREAD);
        /* Read, as the main pane reads what it shows: once for each newest message. */
        uint64_t newest = c->msgs[c->n_msgs - 1].message_id;
        if (c->unread > 0 && newest != g_marked && ocg_ui_client()) {
            oca_client_mark_read(ocg_ui_client(), g_ch);
            g_marked = newest;
        }
    }
}

int ocg_split_press(float x, float y) {
    if (!g_ch) return 0;
    if (ocg_draw_in_rect(g_close, x, y)) { ocg_split_close(); return 1; }
    if (ocg_draw_in_rect(g_divider, x, y)) { g_dragging = 1; return 1; }
    if (ocg_draw_in_rect(g_box, x, y)) {
        ocg_field_show(&g_field, 1);
        ocg_field_focus_set(&g_field);
        ocg_ui_invalidate();
        return 1;
    }
    return 0;
}

int ocg_split_drag(float x, float left, float right) {
    if (!g_dragging) return 0;
    float w = right - left;
    if (w <= 0) return 1;
    float f = (right - x) / w;
    if (f < OCG_SPLIT_FRAC_MIN) f = OCG_SPLIT_FRAC_MIN;
    if (f > OCG_SPLIT_FRAC_MAX) f = OCG_SPLIT_FRAC_MAX;
    g_frac = f;
    ocg_ui_invalidate();
    return 1;
}

int ocg_split_release(void) {
    if (!g_dragging) return 0;
    g_dragging = 0;
    return 1;
}

int ocg_split_over(float x, float y) { return g_ch && ocg_draw_in_rect(g_body, x, y); }

void ocg_split_scroll(float dy) {
    float s = ocg_msgtext_thr_scroll() + dy;
    if (s > ocg_msgtext_thr_scroll_max()) s = ocg_msgtext_thr_scroll_max();
    if (s < 0) s = 0;
    ocg_msgtext_thr_scroll_set(s);
    ocg_ui_invalidate();
}

int ocg_split_focused(void) { return g_ch && ocg_field_focus() == &g_field; }

void ocg_split_focus(void) {
    if (!g_ch) return;
    ocg_field_show(&g_field, 1);
    ocg_field_focus_set(&g_field);
    ocg_ui_invalidate();
}
