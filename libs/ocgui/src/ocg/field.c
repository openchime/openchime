/* The drawn text fields: one-line and multi-line fields, their selection,
 * caret, keys and drawing, and the search box. */

#include "ocg/field.h"
#include "ocg/draw.h"
#include "ocg/ui.h"

static ocg_field *g_focus;

static ocg_field     *g_form_edit[OCG_FORM_MAX_FIELDS];       /* OCG_FF_TEXT / OCG_FF_PASSWORD / OCG_FF_MULTILINE only */

static int  g_ed_focus;

static ocg_field *g_wsm_q;                /* the dialog's filter box */
static ocg_field *g_chp_q;                /* Channel properties' member search */
static ocg_field *g_cpick_f[2];           /* New call's subject and its people search */

static ocg_field *g_wsu_edit;

static uint64_t g_tgt_blink;      /* the To: caret's phase, reset on every edit */

static int    g_caret_owned;

static ocg_ipoint g_caret_at = { -32768, -32768 };

static int    g_caret_h;

static ocg_field    *g_sr_edit[2];

static ocg_field   *g_pc_q;

static ocg_field   *g_pc_opt[OCW_POLL_MAX_OPTIONS];

static ocg_field   *g_pc_time;

static ocg_field     g_te_field;                /* the one live field, moved to that cell */

static ocg_field *g_status_edit;              /* fwd-declared here: ocg_ui_picker_close
                                           * hands focus back to it */

static int  g_caret_placed;            /* set by ocg_field_caret_place, cleared each paint */

static ocg_field *g_si_e_ws;   /* the card's fields */

static ocg_field *g_si_e_user;

static ocg_field *g_si_e_pass;

static ocg_field *g_pal_edit;

static int         g_tp_field;

static float       g_tp_x;

static float       g_tp_y;

static float       g_tp_scroll;

static ocg_rectf g_tp_panel;

static ocg_rectf g_tp_rows[48];

static int         g_n_tp_rows;

static int         g_tp_rows_hover = -1;

static ocg_field   *g_find;                 /* "Find a conversation" filter box */
static ocg_field   *g_split_box;            /* the split pane's message box (split.h) */

static ocg_field   *g_efind;                /* Admin > Custom emoji's search box */

static ocg_field   *g_srch;                 /* the top bar's one search field */

static ocg_field *g_sf_date[3];             /* After, Before, On: YYYY-MM-DD */

static ocg_field   *g_pick_edit;        /* its search box */

ocg_rectf ocg_field_search_text_box(ocg_rectf box) {
    return ocg_draw_rf(box.left + OCG_UIS(32.0f), box.top, box.right - OCG_UIS(10.0f), box.bottom);
}

void ocg_field_search_box_draw(ocg_gfx *rt, ocg_rectf box, uint32_t ocg_draw_fill) {
    ocg_draw_fill_round(rt, box, OCG_R_CONTROL, ocg_draw_fill);
    ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    float ic = OCG_UIS(16.0f), top = box.top + (box.bottom - box.top - ic) / 2.0f;
    ocg_draw_lucide(rt, OCP_ICON_SEARCH, ocg_draw_rf(box.left + OCG_UIS(9), top, box.left + OCG_UIS(9) + ic, top + ic),
                OCG_COL_MUTED);
}

static int tf_lead(const ocg_tfield *t, int i) {          /* is `i` a character start? */
    return i <= 0 || i >= t->len || ((unsigned char)t->buf[i] & 0xC0) != 0x80;
}

static int tf_left(const ocg_tfield *t, int i)  { do { i--; } while (i > 0 && !tf_lead(t, i)); return i < 0 ? 0 : i; }

static int tf_right(const ocg_tfield *t, int i) { do { i++; } while (i < t->len && !tf_lead(t, i)); return i > t->len ? t->len : i; }

static int tf_has_sel(const ocg_tfield *t) { return t->caret != t->anchor; }

static int tf_lo(const ocg_tfield *t) { return t->caret < t->anchor ? t->caret : t->anchor; }

static int tf_hi(const ocg_tfield *t) { return t->caret > t->anchor ? t->caret : t->anchor; }

void ocg_field_tf_clear(ocg_tfield *t) { t->buf[0] = 0; t->len = t->caret = t->anchor = 0; t->pending = 0; }

int ocg_field_tf_word_left(const ocg_tfield *t, int i) {
    while (i > 0 && t->buf[tf_left(t, i)] == ' ') i = tf_left(t, i);
    while (i > 0 && t->buf[tf_left(t, i)] != ' ') i = tf_left(t, i);
    return i;
}

int ocg_field_tf_word_right(const ocg_tfield *t, int i) {
    while (i < t->len && t->buf[i] != ' ') i = tf_right(t, i);
    while (i < t->len && t->buf[i] == ' ') i = tf_right(t, i);
    return i;
}

static void tf_del_range(ocg_tfield *t, int a, int b) {
    if (a < 0) a = 0;
    if (b > t->len) b = t->len;
    if (a >= b) return;
    memmove(t->buf + a, t->buf + b, (size_t)(t->len - b) + 1);
    t->len -= b - a;
    t->caret = t->anchor = a;
}

/* Returns 1 when anything was inserted. Refuses rather than truncates a character:
 * half of one is not text. */
static int tf_insert(ocg_tfield *t, const char *u8, int n) {
    if (n <= 0) return 0;
    if (tf_has_sel(t)) tf_del_range(t, tf_lo(t), tf_hi(t));
    if (t->len + n >= (int)sizeof t->buf) return 0;
    memmove(t->buf + t->caret + n, t->buf + t->caret, (size_t)(t->len - t->caret) + 1);
    memcpy(t->buf + t->caret, u8, (size_t)n);
    t->len += n;
    t->caret = t->anchor = t->caret + n;
    return 1;
}

int ocg_field_tf_char(ocg_tfield *t, ocg_wch ch) {
    if (ch < 0x20 || ch == 0x7F) return 0;        /* control keys are not text */
    ocg_wch w[2];
    int wn = 0;
    if (ch >= 0xD800 && ch <= 0xDBFF) { t->pending = ch; return 1; }
    if (ch >= 0xDC00 && ch <= 0xDFFF) {
        if (!t->pending) return 1;
        w[wn++] = t->pending; w[wn++] = ch; t->pending = 0;
    } else { t->pending = 0; w[wn++] = ch; }
    char u8[8];
    int n = ocg_ui_to_u8n(w, wn, u8, sizeof u8);
    return tf_insert(t, u8, n) ? 1 : 1;           /* full is still the field's key */
}

static void tf_copy(const ocg_tfield *t, ocg_window *hwnd) {
    if (!tf_has_sel(t)) return;
    int a = tf_lo(t), n = tf_hi(t) - a;
    char *s = (char *)malloc((size_t)n + 1);
    if (!s) return;
    memcpy(s, t->buf + a, (size_t)n); s[n] = 0;
    ocg_ui_copy_to_clipboard(hwnd, s);
    free(s);
}

static int tf_paste(ocg_tfield *t, ocg_window *hwnd) {
    (void)hwnd;
    char *src = SDL_GetClipboardText();
    int did = 0;
    if (src && src[0]) {
        /* One line: a pasted newline ends the paste rather than becoming a
         * glyph nobody can see in a single-line field. */
        int n = 0;
        while (src[n] && src[n] != '\r' && src[n] != '\n' && n < 120) n++;
        did = tf_insert(t, src, n);
    }
    SDL_free(src);
    return did;
}

int ocg_field_tf_hit(const ocg_tfield *t, ocg_fmtw *fmt, float x0, float x) {
    char tmp[sizeof t->buf];
    int best = 0;
    float bestd = -1;
    for (int i = 0; i <= t->len; i = (i >= t->len ? t->len + 1 : tf_right(t, i))) {
        memcpy(tmp, t->buf, (size_t)i); tmp[i] = 0;
        float w = ocg_draw_text_width(tmp, fmt);
        float d = x - (x0 + w);
        if (d < 0) d = -d;
        if (bestd < 0 || d < bestd) { bestd = d; best = i; }
        if (i > t->len) break;
    }
    return best;
}

int ocg_field_tf_key(ocg_tfield *t, ocg_window *hwnd, int vk, int ctrl, int shift) {
    int before = t->caret;
    switch (vk) {
    case OCG_KEY_LEFT:  t->caret = ctrl ? ocg_field_tf_word_left(t, t->caret) : tf_left(t, t->caret); break;
    case OCG_KEY_RIGHT: t->caret = ctrl ? ocg_field_tf_word_right(t, t->caret) : tf_right(t, t->caret); break;
    case OCG_KEY_HOME:  t->caret = 0; break;
    case OCG_KEY_END:   t->caret = t->len; break;
    case OCG_KEY_BACK:
        if (tf_has_sel(t)) { tf_del_range(t, tf_lo(t), tf_hi(t)); return 1; }
        if (t->caret > 0) {
            tf_del_range(t, ctrl ? ocg_field_tf_word_left(t, t->caret) : tf_left(t, t->caret), t->caret);
            return 1;
        }
        return 0;                                  /* empty: the caller may act */
    case OCG_KEY_DELETE:
        if (tf_has_sel(t)) { tf_del_range(t, tf_lo(t), tf_hi(t)); return 1; }
        if (t->caret < t->len) { tf_del_range(t, t->caret, ctrl ? ocg_field_tf_word_right(t, t->caret) : tf_right(t, t->caret)); return 1; }
        return 1;
    case 'A': if (!ctrl) return 0; t->anchor = 0; t->caret = t->len; return 1;
    case 'C': if (!ctrl) return 0; tf_copy(t, hwnd); return 1;
    case 'X': if (!ctrl) return 0; tf_copy(t, hwnd); tf_del_range(t, tf_lo(t), tf_hi(t)); return 1;
    case 'V': if (!ctrl) return 0; tf_paste(t, hwnd); return 1;
    default: return 0;
    }
    if (!shift) t->anchor = t->caret;
    return t->caret != before || !shift;
}

void ocg_field_tf_draw(ocg_gfx *rt, const ocg_tfield *t, ocg_fmtw *fmt, ocg_rectf box, float x0,
                    uint32_t ink, int focused) {
    char tmp[sizeof t->buf];
    if (focused && tf_has_sel(t)) {
        int a = tf_lo(t), b = tf_hi(t);
        memcpy(tmp, t->buf, (size_t)a); tmp[a] = 0;
        float wa = ocg_draw_text_width(tmp, fmt);
        memcpy(tmp, t->buf, (size_t)b); tmp[b] = 0;
        float wb = ocg_draw_text_width(tmp, fmt);
        ocg_draw_fill(rt, ocg_draw_rf(x0 + wa, box.top + OCG_UIS(6), x0 + wb, box.bottom - OCG_UIS(6)), OCG_COL_SELECT);
    }
    if (t->len) ocg_draw_text(rt, t->buf, fmt, ocg_draw_rf(x0, box.top, box.right - OCG_UIS(12), box.bottom), ink);
    if (focused && ocg_motion_caret_lit(ocg_ui_now_ms(), g_tgt_blink, ocg_ui_motion_reduced())) {   /* steady when reduced */
        memcpy(tmp, t->buf, (size_t)t->caret); tmp[t->caret] = 0;
        float wc = ocg_draw_text_width(tmp, fmt);
        ocg_draw_fill(rt, ocg_draw_rf(x0 + wc, box.top + OCG_UIS(7), x0 + wc + 1.0f, box.bottom - OCG_UIS(7)), OCG_COL_TEXT);
    }
}

static int fld_lead(const ocg_field *f, int i) {
    return i <= 0 || i >= f->len || ((unsigned char)f->buf[i] & 0xC0) != 0x80;
}

static int fld_left(const ocg_field *f, int i)  { do { i--; } while (i > 0 && !fld_lead(f, i)); return i < 0 ? 0 : i; }

static int fld_right(const ocg_field *f, int i) { do { i++; } while (i < f->len && !fld_lead(f, i)); return i > f->len ? f->len : i; }

static int fld_has_sel(const ocg_field *f) { return f->caret != f->anchor; }

static int fld_lo(const ocg_field *f) { return f->caret < f->anchor ? f->caret : f->anchor; }

static int fld_hi(const ocg_field *f) { return f->caret > f->anchor ? f->caret : f->anchor; }

static int fld_word_left(const ocg_field *f, int i) {
    while (i > 0 && f->buf[fld_left(f, i)] == ' ') i = fld_left(f, i);
    while (i > 0 && f->buf[fld_left(f, i)] != ' ') i = fld_left(f, i);
    return i;
}

static int fld_word_right(const ocg_field *f, int i) {
    while (i < f->len && f->buf[i] != ' ') i = fld_right(f, i);
    while (i < f->len && f->buf[i] == ' ') i = fld_right(f, i);
    return i;
}

static void fld_notify(ocg_field *f) { f->blink = ocg_ui_now_ms(); if (f->changed) f->changed(f); ocg_ui_invalidate(); }

static void fld_del_range(ocg_field *f, int a, int b) {
    if (a < 0) a = 0;
    if (b > f->len) b = f->len;
    if (a >= b) return;
    memmove(f->buf + a, f->buf + b, (size_t)(f->len - b) + 1);
    f->len -= b - a;
    f->caret = f->anchor = a;
}

/* Returns 1 when anything was inserted. Refuses rather than truncates a
 * character: half of one is not text. */
static int fld_insert(ocg_field *f, const char *u8, int n) {
    if (n <= 0) return 0;
    if (fld_has_sel(f)) fld_del_range(f, fld_lo(f), fld_hi(f));
    int cap = f->maxlen > 0 && f->maxlen < OCG_FIELD_BUF ? f->maxlen : OCG_FIELD_BUF - 1;
    if (f->len + n > cap) return 0;
    memmove(f->buf + f->caret + n, f->buf + f->caret, (size_t)(f->len - f->caret) + 1);
    memcpy(f->buf + f->caret, u8, (size_t)n);
    f->len += n;
    f->caret = f->anchor = f->caret + n;
    return 1;
}

void ocg_field_init(ocg_field *f, const char *placeholder, int multi, int password) {
    memset(f, 0, sizeof *f);
    f->placeholder = placeholder;
    f->multi = multi; f->password = password;
    f->enabled = 1;
}

void ocg_field_set(ocg_field *f, const char *utf8) {
    size_t n = utf8 ? strlen(utf8) : 0;
    int cap = f->maxlen > 0 && f->maxlen < OCG_FIELD_BUF ? f->maxlen : OCG_FIELD_BUF - 1;
    if (n > (size_t)cap) n = (size_t)cap;
    /* Never inside a character. */
    while (n > 0 && ((unsigned char)utf8[n] & 0xC0) == 0x80) n--;
    memcpy(f->buf, utf8 ? utf8 : "", n); f->buf[n] = 0;
    f->len = (int)n; f->caret = f->anchor = (int)n;
    f->scroll = 0; f->comp_len = 0; f->comp[0] = 0;
    fld_notify(f);
}

void ocg_field_select_all(ocg_field *f) { f->anchor = 0; f->caret = f->len; }

void ocg_field_show(ocg_field *f, int on) {
    if (!f || f->visible == on) return;
    f->visible = on;
    if (!on && g_focus == f) g_focus = NULL;
    ocg_ui_invalidate();
}

/* What the ocg_field shows: its text, or a bullet for each character. */
static const char *fld_shown(const ocg_field *f, char *tmp, size_t cap) {
    if (!f->password) return f->buf;
    size_t o = 0;
    for (int i = 0; i < f->len; i = fld_right(f, i)) {
        if (o + 4 > cap) break;
        memcpy(tmp + o, "\xE2\x80\xA2", 3); o += 3;   /* U+2022 */
    }
    tmp[o] = 0;
    return tmp;
}

/* The shown text's byte offset for a buffer offset (bullets are three bytes). */
static int fld_shown_off(const ocg_field *f, int off) {
    if (!f->password) return off;
    int n = 0;
    for (int i = 0; i < off && i < f->len; i = fld_right(f, i)) n += 3;
    return n;
}

static int fld_buf_off(const ocg_field *f, int shown) {
    if (!f->password) return shown;
    int i = 0, n = 0;
    while (i < f->len && n + 3 <= shown) { i = fld_right(f, i); n += 3; }
    return i;
}

static ocg_fmtw *fld_fmt(const ocg_field *f) {
    if (f->fmt) return f->fmt;
    return f->multi ? ocg_draw_meta_w() : ocg_draw_ui();
}

/* A layout of the shown text at the field's width, for hit-testing and the
 * caret; a single-line ocg_field lays out unbounded and scrolls. */
static st_layout *fld_layout(const ocg_field *f, char *tmp, size_t cap, const char **shown) {
    ocg_fmtw *fm = fld_fmt(f);
    if (!fm || !fm->f || !ocg_draw_st()) return NULL;
    *shown = fld_shown(f, tmp, cap);
    float w = f->multi ? (f->box.right - f->box.left) : 1.0e6f;
    if (w < 1) w = 1;
    return st_layout_create(ocg_draw_st(), fm->f, *shown, strlen(*shown), w, 1.0e6f, ST_ALIGN_LEFT);
}

int ocg_field_line_count(ocg_field *f, float w) {
    if (!f->multi) return 1;
    ocg_rectf was = f->box;
    f->box = ocg_draw_rf(0, 0, w, 1.0e6f);
    char tmp[OCG_FIELD_BUF * 3 + 1]; const char *shown;
    st_layout *l = fld_layout(f, tmp, sizeof tmp, &shown);
    f->box = was;
    if (!l) return 1;
    st_metrics m; st_layout_metrics(l, &m);
    st_layout_destroy(l);
    return m.lines < 1 ? 1 : m.lines;
}

/* The caret's rect in the layout's space, for the given buffer offset. */
static st_rect fld_caret_rect(const ocg_field *f, st_layout *l, int off) {
    st_rect r = st_hit_pos(l, (size_t)fld_shown_off(f, off), false);
    if (r.h <= 0) {
        ocg_fmtw *fm = fld_fmt(f);
        r.h = fm ? st_line_height(ocg_draw_st(), fm->f) : 18.0f;
    }
    return r;
}

static int field_hit(const ocg_field *f, float x, float y) {
    char tmp[OCG_FIELD_BUF * 3 + 1]; const char *shown;
    st_layout *l = fld_layout(f, tmp, sizeof tmp, &shown);
    if (!l) return 0;
    float lx = x - f->box.left + (f->multi ? 0 : f->scroll);
    float ly = y - f->box.top + (f->multi ? f->scroll : 0);
    bool inside, trailing;
    size_t off = st_hit_point(l, lx, ly, &inside, &trailing);
    /* Past the end of the line it lands on: the layout's offset, not the end
     * of the text. */
    if (trailing) {
        /* step to the next character boundary of the shown text */
        size_t n = strlen(shown);
        if (off < n) { off++; while (off < n && ((unsigned char)shown[off] & 0xC0) == 0x80) off++; }
    }
    st_layout_destroy(l);
    int b = fld_buf_off(f, (int)off);
    if (b > f->len) b = f->len;
    while (b > 0 && b < f->len && !fld_lead(f, b)) b--;
    return b;
}

static int field_mouse(ocg_field *f, int kind, float x, float y) {
    if (!f->visible || !f->enabled) return 0;
    if (kind == 0) {
        if (!ocg_draw_in_rect(f->box, (int)x, (int)y)) return 0;
        ocg_field_focus_set(f);
        int at = field_hit(f, x, y);
        f->caret = at;
        if (!ocg_ui_mod_down(OCG_KEY_SHIFT)) f->anchor = at;
        f->dragging = 1;
        f->blink = ocg_ui_now_ms();
        ocg_ui_invalidate();
        return 1;
    }
    if (kind == 3) {
        if (!ocg_draw_in_rect(f->box, (int)x, (int)y)) return 0;
        ocg_field_focus_set(f);
        int at = field_hit(f, x, y);
        f->anchor = fld_word_left(f, at);
        f->caret = fld_word_right(f, at);
        ocg_ui_invalidate();
        return 1;
    }
    if (kind == 1) {
        if (!f->dragging) return 0;
        f->caret = field_hit(f, x, y);
        ocg_ui_invalidate();
        return 1;
    }
    if (kind == 2) {
        if (!f->dragging) return 0;
        f->dragging = 0;
        return 1;
    }
    return 0;
}

int ocg_field_key(ocg_field *f, int key, int ctrl, int shift) {
    if (!f->enabled) return 0;
    if (f->key && f->key(f, key, ctrl, shift)) { ocg_ui_invalidate(); return 1; }
    int before = f->caret;
    switch (key) {
    case OCG_KEY_LEFT:  f->caret = ctrl ? fld_word_left(f, f->caret) : fld_left(f, f->caret); break;
    case OCG_KEY_RIGHT: f->caret = ctrl ? fld_word_right(f, f->caret) : fld_right(f, f->caret); break;
    case OCG_KEY_HOME:
        if (f->multi && !ctrl) { while (f->caret > 0 && f->buf[f->caret - 1] != '\n') f->caret--; }
        else f->caret = 0;
        break;
    case OCG_KEY_END:
        if (f->multi && !ctrl) { while (f->caret < f->len && f->buf[f->caret] != '\n') f->caret++; }
        else f->caret = f->len;
        break;
    case OCG_KEY_UP: case OCG_KEY_DOWN: {
        if (!f->multi) return 0;
        char tmp[OCG_FIELD_BUF * 3 + 1]; const char *shown;
        st_layout *l = fld_layout(f, tmp, sizeof tmp, &shown);
        if (!l) return 1;
        st_rect cr = fld_caret_rect(f, l, f->caret);
        float ty = key == OCG_KEY_UP ? cr.y - cr.h / 2 : cr.y + cr.h * 1.5f;
        bool inside, trailing;
        size_t off = st_hit_point(l, cr.x, ty, &inside, &trailing);
        st_layout_destroy(l);
        if (ty < 0) off = 0;
        f->caret = fld_buf_off(f, (int)off);
        if (f->caret > f->len) f->caret = f->len;
        break;
    }
    case OCG_KEY_BACK:
        if (fld_has_sel(f)) { fld_del_range(f, fld_lo(f), fld_hi(f)); fld_notify(f); return 1; }
        if (f->caret > 0) {
            fld_del_range(f, ctrl ? fld_word_left(f, f->caret) : fld_left(f, f->caret), f->caret);
            fld_notify(f);
        }
        return 1;
    case OCG_KEY_DELETE:
        if (fld_has_sel(f)) { fld_del_range(f, fld_lo(f), fld_hi(f)); fld_notify(f); return 1; }
        if (f->caret < f->len) {
            fld_del_range(f, f->caret, ctrl ? fld_word_right(f, f->caret) : fld_right(f, f->caret));
            fld_notify(f);
        }
        return 1;
    case OCG_KEY_RETURN:
        if (!f->multi) return 0;
        if (ctrl) return 0;
        fld_insert(f, "\n", 1); fld_notify(f);
        return 1;
    case 'A': if (!ctrl) return 0; f->anchor = 0; f->caret = f->len; ocg_ui_invalidate(); return 1;
    case 'C': case 'X':
        if (!ctrl) return 0;
        if (fld_has_sel(f) && !f->password) {
            int a = fld_lo(f), n = fld_hi(f) - a;
            char *s = malloc((size_t)n + 1);
            if (s) { memcpy(s, f->buf + a, (size_t)n); s[n] = 0; ocg_plat_clipboard_set_text(s); free(s); }
        }
        if (key == 'X' && fld_has_sel(f)) { fld_del_range(f, fld_lo(f), fld_hi(f)); fld_notify(f); }
        return 1;
    case 'V': {
        if (!ctrl) return 0;
        char *t = SDL_GetClipboardText();
        if (t && t[0]) {
            /* One line in a single-line field: a pasted newline ends the paste. */
            int n = 0;
            if (f->multi) {
                char *d = t;
                for (char *q = t; *q; q++) if (*q != '\r') *d++ = *q;
                *d = 0; n = (int)(d - t);
            } else {
                while (t[n] && t[n] != '\r' && t[n] != '\n') n++;
            }
            if (fld_insert(f, t, n)) fld_notify(f);
        }
        SDL_free(t);
        return 1;
    }
    case OCG_KEY_TAB: case OCG_KEY_ESCAPE:
        return 0;                                   /* navigation: the owner's */
    default:
        return key >= 0x100 ? 0 : 0;                /* letters arrive as text */
    }
    if (!shift) f->anchor = f->caret;
    f->blink = ocg_ui_now_ms();
    ocg_ui_invalidate();
    return f->caret != before || !shift;
}

int ocg_field_text_input(ocg_field *f, const char *utf8) {
    if (!f->enabled || !utf8) return 0;
    f->comp_len = 0; f->comp[0] = 0;
    int n = (int)strlen(utf8);
    if (!f->multi) {
        char one[256]; int o = 0;
        for (int i = 0; utf8[i] && o < (int)sizeof one - 1; i++)
            if (utf8[i] != '\n' && utf8[i] != '\r' && utf8[i] != '\t') one[o++] = utf8[i];
        one[o] = 0;
        if (fld_insert(f, one, o)) fld_notify(f);
        return 1;
    }
    if (fld_insert(f, utf8, n)) fld_notify(f);
    return 1;
}

void ocg_field_editing(ocg_field *f, const char *utf8) {
    snprintf(f->comp, sizeof f->comp, "%s", utf8 ? utf8 : "");
    f->comp_len = (int)strlen(f->comp);
    ocg_ui_invalidate();
}

void ocg_field_draw(ocg_gfx *rt, ocg_field *f, ocg_rectf box, uint32_t ink) {
    f->box = box;
    f->visible = 1;
    ocg_fmtw *fm = fld_fmt(f);
    if (!fm) return;
    char tmp[OCG_FIELD_BUF * 3 + 1]; const char *shown;
    st_layout *l = fld_layout(f, tmp, sizeof tmp, &shown);
    int focused = (g_focus == f);
    float lh = st_line_height(ocg_draw_st(), fm->f);
    float text_y = f->multi ? box.top : box.top + ((box.bottom - box.top) - lh) / 2;
    if (text_y < box.top) text_y = box.top;
    /* The caret keeps itself in view: a single-line ocg_field scrolls left, a
     * multi-line one up. */
    if (l) {
        st_rect cr = fld_caret_rect(f, l, f->caret);
        if (!f->multi) {
            float w = box.right - box.left;
            if (cr.x - f->scroll > w - 2) f->scroll = cr.x - w + 2;
            if (cr.x - f->scroll < 0) f->scroll = cr.x;
            if (f->scroll < 0) f->scroll = 0;
        } else {
            float h = box.bottom - box.top;
            if (cr.y + cr.h - f->scroll > h) f->scroll = cr.y + cr.h - h;
            if (cr.y - f->scroll < 0) f->scroll = cr.y;
            st_metrics m; st_layout_metrics(l, &m);
            /* Never scrolled past the text: a ocg_field that was shorter when it
             * last scrolled (a form's first paint, before its fields are sized
             * to their lines) and has grown shows its text from the top again. */
            float over = m.h - h;
            if (f->scroll > over) f->scroll = over;
            if (f->scroll < 0) f->scroll = 0;
            f->lines = m.lines < 1 ? 1 : m.lines;
            /* Never scrolled past what the text can fill: a scroll set while
             * the box was shorter must not outlive it, or a box that now holds
             * all the text hides its first lines above empty space. The caret's
             * bottom counts as the text's end where it sits below the laid-out
             * text (an empty last line), so it stays in view. */
            float end = cr.y + cr.h > m.h ? cr.y + cr.h : m.h;
            float most = end - h > 0 ? end - h : 0;
            if (f->scroll > most) f->scroll = most;
        }
    }
    ocg_gfx_clip_push(rt, ocg_draw_gr(box));
    float ox = box.left - (f->multi ? 0 : f->scroll), oy = text_y - (f->multi ? f->scroll : 0);
    if (!f->len && !f->comp_len) {
        if (f->placeholder && f->placeholder[0])
            ocg_draw_text(rt, f->placeholder, fm, ocg_draw_rf(box.left, text_y, box.right + 4000, text_y + (f->multi ? lh : lh)),
                      f->ph_ink_on ? f->ph_ink : OCG_COL_FAINT);
    } else if (l) {
        if (focused && fld_has_sel(f)) {
            st_rect rr[64];
            int a = fld_shown_off(f, fld_lo(f)), b = fld_shown_off(f, fld_hi(f));
            int n = st_hit_range(l, (size_t)a, (size_t)(b - a), rr, 64);
            for (int i = 0; i < n; i++)
                ocg_draw_fill(rt, ocg_draw_rf(ox + rr[i].x, oy + rr[i].y, ox + rr[i].x + rr[i].w, oy + rr[i].y + rr[i].h), OCG_COL_SELECT);
        }
        /* Drawn through the cached text path, at the layout's width, so what is
         * drawn is what was measured. */
        int wrap_was = fm->wrap;
        ocg_rectf tr = f->multi ? ocg_draw_rf(ox, oy, box.right, oy + 1.0e6f) : ocg_draw_rf(ox, oy, ox + 1.0e6f, oy + lh);
        ocg_draw_text(rt, shown, fm, tr, ink);
        fm->wrap = wrap_was;
        if (f->comp_len && focused) {
            st_rect cr = fld_caret_rect(f, l, f->caret);
            ocg_rectf cb = ocg_draw_rf(ox + cr.x, oy + cr.y, ox + cr.x + 1.0e6f, oy + cr.y + cr.h);
            ocg_draw_text(rt, f->comp, fm, cb, ink);
            float cw = ocg_draw_text_width(f->comp, fm);
            ocg_draw_fill(rt, ocg_draw_rf(cb.left, cb.top + cr.h - 1, cb.left + cw, cb.top + cr.h), ink);
        }
    }
    if (focused && l && ocg_motion_caret_lit(ocg_ui_now_ms(), f->blink, ocg_ui_motion_reduced())) {   /* steady when reduced */
        st_rect cr = fld_caret_rect(f, l, f->caret);
        float cx = ox + cr.x + (f->comp_len ? ocg_draw_text_width(f->comp, fm) : 0);
        ocg_draw_fill(rt, ocg_draw_rf(cx, oy + cr.y + 1, cx + 1.0f, oy + cr.y + cr.h - 1), OCG_COL_TEXT);
    }
    /* Where an IME should put its candidates, and the system caret screen
     * readers and magnifiers follow (REQ-269, ARCH-99): every frame the ocg_field
     * has focus, not only in the blink's lit phase, or the system caret would
     * come and go with it. */
    if (focused && l) {
        st_rect cr = fld_caret_rect(f, l, f->caret);
        float cx = ox + cr.x + (f->comp_len ? ocg_draw_text_width(f->comp, fm) : 0);
        SDL_Rect area = { OCG_PX(cx), OCG_PXY(oy + cr.y), 1, OCG_PX(cr.h) };
        ocg_field_caret_place(area);
    }
    ocg_gfx_clip_pop(rt);
    if (l) st_layout_destroy(l);
}

int ocg_field_fields_mouse(int kind, float x, float y) {
    ocg_field *modal[24 + OCG_FORM_MAX_FIELDS]; int nm = 0;
    if (g_status_edit) modal[nm++] = g_status_edit;
    for (int k = 0; k < 2; k++) if (g_sr_edit[k]) modal[nm++] = g_sr_edit[k];
    if (g_pc_q) modal[nm++] = g_pc_q;
    if (g_pc_time) modal[nm++] = g_pc_time;
    if (g_wsm_q) modal[nm++] = g_wsm_q;
    if (g_chp_q) modal[nm++] = g_chp_q;
    for (int k = 0; k < 2; k++) if (g_cpick_f[k]) modal[nm++] = g_cpick_f[k];
    if (g_wsu_edit) modal[nm++] = g_wsu_edit;
    if (ocg_ui_te_open()) modal[nm++] = &g_te_field;
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) if (g_pc_opt[i]) modal[nm++] = g_pc_opt[i];
    for (int i = 0; i < OCG_FORM_MAX_FIELDS && nm < 24 + OCG_FORM_MAX_FIELDS; i++) if (g_form_edit[i]) modal[nm++] = g_form_edit[i];
    ocg_field *shell[11] = { g_pal_edit, g_pick_edit, g_srch, g_find, g_si_e_ws, g_si_e_user, g_efind,
                         g_sf_date[0], g_sf_date[1], g_sf_date[2], g_split_box };
    if (kind == 1 || kind == 2) {
        /* A drag or a release belongs to the ocg_field that took the press. */
        if (g_focus && g_focus->dragging) return field_mouse(g_focus, kind, x, y);
        return 0;
    }
    for (int i = 0; i < nm; i++) if (modal[i]->visible && field_mouse(modal[i], kind, x, y)) return 1;
    for (int i = 0; i < 11; i++) if (shell[i] && shell[i]->visible && field_mouse(shell[i], kind, x, y)) return 1;
    if (g_si_e_pass && g_si_e_pass->visible && field_mouse(g_si_e_pass, kind, x, y)) return 1;
    if (kind == 0 && g_focus) ocg_field_focus_set(NULL);
    return 0;
}

void ocg_field_focus_set(ocg_field *f) {
    if (f && (!f->visible || !f->enabled)) f = NULL;
    if (g_focus == f) { if (f) f->blink = ocg_ui_now_ms(); return; }
    g_focus = f;
    if (f) { f->blink = ocg_ui_now_ms(); g_ed_focus = 0; }
    ocg_ui_invalidate();
}

void ocg_field_caret_place(SDL_Rect area) {
    g_caret_placed = 1;
    if (area.h < 1) area.h = 1;
    g_caret_owned = 1;
    if (area.x == g_caret_at.x && area.y == g_caret_at.y && area.h == g_caret_h)
        return;   /* no event churn */
    g_caret_at.x = area.x; g_caret_at.y = area.y; g_caret_h = area.h;
    ocg_plat_text_input_area(ocg_draw_win(), &area);
    ocg_plat_text_caret(ocg_draw_win(), &area);
}

void ocg_field_show_and_focus(ocg_window *hwnd) {
    if (!hwnd || !hwnd->sdl) return;
    /* Whatever brought the window back -- the tray icon, a permalink -- it is no
     * longer hidden. Cleared HERE because this is the one
     * function that shows it. */
    SDL_ShowWindow(hwnd->sdl);
    /* A minimised window is "shown" too, so without this "show and focus"
     * left an iconic window iconic: focused, painting nothing. */
    if (SDL_GetWindowFlags(hwnd->sdl) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(hwnd->sdl);
    SDL_RaiseWindow(hwnd->sdl);
    ocg_plat_window_front(hwnd->sdl);
    ocg_field_focus_set(NULL);
}

ocg_rectf ocg_field_time_field(ocg_gfx *rt, float x, float y, const char *label) {
    float w = ocg_draw_text_width(label, ocg_draw_meta()) + 40;
    if (w < 92) w = 92;                     /* so 9:00 AM and 11:30 PM line up */
    ocg_rectf b = ocg_draw_rf(x, y, x + w, y + 26);
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_text(rt, label, ocg_draw_meta(), ocg_draw_rf(b.left + 10, b.top, b.right - 22, b.bottom), OCG_COL_TEXT);
    /* The same glyph the workspace header uses for its dropdown — one chevron in
     * the app, not two that look slightly different. */
    ocg_draw_text(rt, "\xE2\x96\xBE", ocg_draw_meta(), ocg_draw_rf(b.right - 20, b.top, b.right - 6, b.bottom), OCG_COL_MUTED);
    return b;
}

void ocg_field_draw_time_picker(ocg_gfx *rt, float W, float H) {
    g_n_tp_rows = 0;
    if (!ocg_ui_tp_open()) { g_tp_panel = ocg_draw_rf(0, 0, 0, 0); return; }
    const float ROWH = 28.0f, PAD = 6.0f;
    float full = 48 * ROWH + PAD * 2;
    float maxh = H - 40;
    float h = full < maxh ? full : maxh;
    float x = g_tp_x, y = g_tp_y;
    if (x + 150 > W - 8) x = W - 8 - 150;
    if (y + h > H - 8)   y = H - 8 - h;
    if (y < 8) y = 8;
    ocg_rectf panel = ocg_draw_rf(x, y, x + 150, y + h);
    g_tp_panel = panel;
    ocg_draw_fill_round(rt, ocg_draw_rf(panel.left + 2, panel.top + 4, panel.right + 2, panel.bottom + 4), OCG_R_OVERLAY, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, panel, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, panel, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
    float maxscroll = full > h ? full - h : 0;
    if (g_tp_scroll < 0) g_tp_scroll = 0;
    if (g_tp_scroll > maxscroll) g_tp_scroll = maxscroll;
    for (int i = 0; i < 48; i++) {
        float ry = panel.top + PAD + i * ROWH - g_tp_scroll;
        if (ry + ROWH < panel.top + PAD || ry > panel.bottom - PAD) continue;
        ocg_rectf r = ocg_draw_rf(panel.left + 4, ry, panel.right - 4, ry + ROWH);
        char lbl[16];
        ocg_ui_sched_time_label((uint16_t)(i * 30), lbl, sizeof lbl);
        if (g_tp_rows_hover == i) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_text(rt, lbl, ocg_draw_meta(), ocg_draw_rf(r.left + 12, r.top, r.right - 8, r.bottom), OCG_COL_TEXT);
        g_tp_rows[g_n_tp_rows++] = r;
        {   /* each half-hour, as a control (REQ-290) */
            char aid[24];
            snprintf(aid, sizeof aid, "tp.%02d%02d", (i * 30) / 60, (i * 30) % 60);
            ocg_draw_control(aid, lbl, r);
        }
    }
}

void ocg_field_time_picker_open(int field, float x, float y, uint16_t current) {
    ocg_ui_tp_open_set(1); g_tp_field = field;
    g_tp_x = x; g_tp_y = y;
    /* Open with the current value in view rather than at midnight — a picker that
     * always starts at 00:00 makes 17:00 a scroll every single time. */
    g_tp_scroll = (float)(current / 30) * 28.0f - 84.0f;
    if (g_tp_scroll < 0) g_tp_scroll = 0;
    g_tp_rows_hover = -1;
}

/* This component's state, as the other components reach it. */
ocg_field *ocg_field_focus(void) { return g_focus; }
ocg_field **ocg_field_form_edit(void) { return g_form_edit; }
int  ocg_field_ed_focus(void) { return g_ed_focus; }
void ocg_field_ed_focus_set(int on) { g_ed_focus = on; }
ocg_field *ocg_field_wsm_q(void) { return g_wsm_q; }
void       ocg_field_wsm_q_set(ocg_field *f) { g_wsm_q = f; }
void       ocg_field_chp_q_set(ocg_field *f) { g_chp_q = f; }
void       ocg_field_cpick_set(ocg_field *subject, ocg_field *q) { g_cpick_f[0] = subject; g_cpick_f[1] = q; }
ocg_field *ocg_field_wsu_edit(void) { return g_wsu_edit; }
void       ocg_field_wsu_edit_set(ocg_field *f) { g_wsu_edit = f; }
void ocg_field_tgt_blink_set(uint64_t at_ms) { g_tgt_blink = at_ms; }
int    ocg_field_caret_owned(void) { return g_caret_owned; }
void   ocg_field_caret_owned_set(int on) { g_caret_owned = on; }
ocg_ipoint *ocg_field_caret_at(void) { return &g_caret_at; }
void   ocg_field_caret_h_set(int h) { g_caret_h = h; }
ocg_field **ocg_field_sr_edit(void) { return g_sr_edit; }
ocg_field *ocg_field_pc_q(void) { return g_pc_q; }
void       ocg_field_pc_q_set(ocg_field *f) { g_pc_q = f; }
ocg_field **ocg_field_pc_opt(void) { return g_pc_opt; }
ocg_field *ocg_field_pc_time(void) { return g_pc_time; }
void       ocg_field_pc_time_set(ocg_field *f) { g_pc_time = f; }
ocg_field  *ocg_field_te_field(void) { return &g_te_field; }
ocg_field *ocg_field_status_edit(void) { return g_status_edit; }
void       ocg_field_status_edit_set(ocg_field *f) { g_status_edit = f; }
int  ocg_field_caret_placed(void) { return g_caret_placed; }
void ocg_field_caret_placed_set(int on) { g_caret_placed = on; }
ocg_field *ocg_field_si_e_ws(void) { return g_si_e_ws; }
void       ocg_field_si_e_ws_set(ocg_field *f) { g_si_e_ws = f; }
ocg_field *ocg_field_si_e_user(void) { return g_si_e_user; }
void       ocg_field_si_e_user_set(ocg_field *f) { g_si_e_user = f; }
ocg_field *ocg_field_si_e_pass(void) { return g_si_e_pass; }
void       ocg_field_si_e_pass_set(ocg_field *f) { g_si_e_pass = f; }
ocg_field *ocg_field_pal_edit(void) { return g_pal_edit; }
void       ocg_field_pal_edit_set(ocg_field *f) { g_pal_edit = f; }
int         ocg_field_tp_field(void) { return g_tp_field; }
float       ocg_field_tp_scroll(void) { return g_tp_scroll; }
void        ocg_field_tp_scroll_set(float y) { g_tp_scroll = y; }
ocg_rectf   ocg_field_tp_panel(void) { return g_tp_panel; }
const ocg_rectf *ocg_field_tp_rows(void) { return g_tp_rows; }
int         ocg_field_n_tp_rows(void) { return g_n_tp_rows; }
ocg_field *ocg_field_find(void) { return g_find; }
void       ocg_field_split_set(ocg_field *f) { g_split_box = f; }
void       ocg_field_find_set(ocg_field *f) { g_find = f; }
ocg_field *ocg_field_efind(void) { return g_efind; }
void       ocg_field_efind_set(ocg_field *f) { g_efind = f; }
ocg_field *ocg_field_srch(void) { return g_srch; }
void       ocg_field_srch_set(ocg_field *f) { g_srch = f; }
ocg_field **ocg_field_sf_date(void) { return g_sf_date; }
ocg_field *ocg_field_pick_edit(void) { return g_pick_edit; }
void       ocg_field_pick_edit_set(ocg_field *f) { g_pick_edit = f; }
