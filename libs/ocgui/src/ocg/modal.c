/* The modal frame and forms: the card, its buttons, form rows and fields, the
 * confirm dialog, and the month calendar both date cards draw. */

#include "ocg/modal.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/ui.h"
#include "oca/model.h"   /* oca_channel_prefixes_parse: a field's suggestions */

#define FORM_MULTI_MIN 5

#define FORM_MULTI_MAX 16

/* A form row's geometry, named once and scaled with the text (OCG_UIS), so the
 * row ocg_modal_form_rowh measures and the row ocg_modal_draw_form paints are the same row. When
 * the painter placed its label, box and hint at fixed pixels while the measure
 * scaled, Small text measured Edit profile's rows shorter than they were drawn:
 * the card believed they fitted, gave no scroll, and its last row was drawn
 * half under the edge. Every vertical offset in a row comes from here. */
#define FORM_LABEL_H     OCG_UIS(20.0f)   /* the label's line, at the row's top */

#define FORM_BOX_TOP     OCG_UIS(22.0f)   /* a box's top: the label and the gap under it */

#define FORM_BOX_H       OCG_UIS(28.0f)   /* a single-line box, a select, a chip, a check's target */

#define FORM_BOX_PAD_Y   OCG_UIS(5.0f)    /* the text inside a box, from its top and bottom */

#define FORM_HINT_GAP    OCG_UIS(3.0f)    /* a box's bottom to its hint */

#define FORM_ROW_GAP     OCG_UIS(4.0f)    /* below a single-line or select row */

#define FORM_MULTI_GAP   OCG_UIS(6.0f)    /* below a multi-line row */

#define FORM_CHECK_BOX   OCG_UIS(20.0f)   /* a check's square, centred in its target */

#define FORM_CHECK_LBL_X OCG_UIS(30.0f)   /* a check's label, from the row's left */

#define FORM_CHECK_GAP   OCG_UIS(6.0f)    /* below a check row */

#define FORM_CHIP_TOP    OCG_UIS(24.0f)   /* a choice's first line of chips, below the row's top */

#define FORM_CHIP_PITCH  OCG_UIS(34.0f)   /* one line of chips to the next */

#define FORM_CHIP_PAD_X  OCG_UIS(24.0f)   /* a chip's width beyond its text */

#define FORM_CHIP_GAP_X  OCG_UIS(8.0f)    /* between chips on a line */

#define FORM_CHOICE_GAP  OCG_UIS(8.0f)    /* below a choice row's last chip */

#define FORM_SEL_TEXT_Y  OCG_UIS(4.0f)    /* a select's value, from its box's top */

#define FORM_SEL_CHEV_Y  OCG_UIS(5.0f)    /* its chevron, from the box's top */

#define FORM_SEL_CHEV_L  OCG_UIS(22.0f)   /* the chevron's left, in from the box's right */

#define FORM_SEL_CHEV_R  OCG_UIS(6.0f)    /* its right, in from the box's right */

#define FORM_SEL_TEXT_R  OCG_UIS(26.0f)   /* the value stops short of the chevron */

/* A text box's text, in from its sides. Not scaled: it is the inset the
 * multi-line field's line count is taken at (form_multi_h, ocg_modal_form_dialog), and a
 * ocg_field narrower than it was counted at could wrap a line its box has no room
 * for. Horizontal, so no row's height depends on it. */
#define FORM_TEXT_X      9.0f

static int g_quit;               /* the loop ends */

static int g_form_err_field = -1;

static float      g_form_scroll;  /* rows scrolled past, and how far they can be */

static float      g_form_scroll_max;

static int        g_form_scroll_focus = -1;          /* the row last brought into view */

/* The form fields' font: the UI token at the UI family, so a ocg_field on our card
 * is not the one control in the app wearing the stock shell font (ARCH-97
 * — the platform owns the family, we own the scale). Rebuilt whenever the scale
 * changes, which is why form_font() is a function and not a one-shot global. */
static int        g_form_done;         /* the nested loop's exit */

/* The form fields' font: the UI token at the UI family, so a ocg_field on our card
 * is not the one control in the app wearing the stock shell font (ARCH-97
 * — the platform owns the family, we own the scale). Rebuilt whenever the scale
 * changes, which is why form_font() is a function and not a one-shot global. */
static int        g_form_result;

static char       g_form_title[128];

static ocg_text_field  *g_form_f;                           /* the CALLER's array */

static int        g_form_n;

/* The one text field with suggestions, and its list (ocg_modal_form_suggest_arm). */
static int         g_form_suggest_field = -1;
static const char *g_form_suggest;

static ocg_rectf g_form_erect[OCG_FORM_MAX_FIELDS];     /* where the painter put each */

/* The body the rows were last drawn in (Tab scrolls to a row in it). */
static ocg_rectf g_form_body;

static ocg_form_hits g_form_hits[OCG_FORM_MAX_FIELDS * 4];

static ocg_form_side g_form_side;

static void (*g_form_on_pick)(int field, int val);

static int         g_form_focus = -1;

static int         g_form_focus_btn;          /* the focused stop is the action button */

static int         g_form_action_field = -1;

static const char *g_form_action_label;

static const char *g_form_action_busy_label;

static int         g_form_action_busy;

static ocg_rectf       g_form_action_btn;

static void      (*g_form_on_action)(int field);

static ocg_rectf g_form_sel_box[OCG_FORM_MAX_FIELDS];

static int   g_form_sel_field = -1;      /* which field's list is open, -1 none */

static int   g_form_sel_scroll;          /* first visible row */

static ocg_form_sel_rows g_form_sel_rows[OCG_FORM_SEL_VISIBLE];

static int   g_n_form_sel_rows;

static int g_n_form_hits;

static int g_off_cmd = OCG_MODAL_NO_OFF;

static ocg_rectf g_close_btn;

static ocg_modal_btn g_btns[OCG_MODAL_MAX_BTNS];

static int g_n_modal_btns;

static int g_primary_cmd = -1;        /* what Enter fires */

/* The lines each multi-line ocg_field wrapped its opening value into, counted by
 * field_line_count once it had its width (form_dialog); 0 until then. Taken
 * once, so the box does not change height under someone typing in it. */
static int g_form_lines[OCG_FORM_MAX_FIELDS];

static int      g_confirm_act;

static uint64_t g_confirm_id;

static char     g_confirm_title[80];

static char     g_confirm_body[OCG_MODAL_CONFIRM_BODY_CAP];

static char     g_confirm_ok[32];

static ocg_rectf g_card;

void ocg_modal_confirm_open(ocg_window *hwnd, int act, uint64_t id, const char *title,
                         const char *body, const char *ok_label) {
    g_confirm_act = act; g_confirm_id = id;
    snprintf(g_confirm_title, sizeof g_confirm_title, "%s", title);
    snprintf(g_confirm_body,  sizeof g_confirm_body,  "%s", body);
    snprintf(g_confirm_ok,    sizeof g_confirm_ok,    "%s", ok_label ? ok_label : "Confirm");
    ocg_ui_modal_enter(hwnd, ocg_ui_confirm_open_ref());
}

/* What a reader announces for a footer button: its label, except where the
 * label leans on the dialog around it ("Remove all" of what). */
static const char *modal_btn_name(const ocg_mbtn *b) {
    return b->cmd == OCG_WSM_CMD_REMOVE_ALL ? "Remove all workspaces" : b->label;
}

void ocg_modal_button(ocg_gfx *rt, ocg_rectf r, const char *label, int kind) {
    int hot = ocg_draw_in_rect(r, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
    uint32_t tc = OCG_COL_TEXT;
    if (kind == OCG_MB_DANGER_PRIMARY) {
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_DANGER);
        if (hot) ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_TEXT, 1.0f);
        tc = OCG_COL_ON_ACCENT;
    } else if (kind == OCG_MB_PRIMARY) {
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, hot ? OCG_COL_ACCENT_DIM : OCG_COL_ACCENT);
        tc = OCG_COL_ON_ACCENT;
    } else if (kind == OCG_MB_DANGER) {
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_DANGER, 1.0f);
        tc = OCG_COL_DANGER;
    } else {
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    }
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_ui(), ocg_draw_rf(r.left, r.top + 1, r.right, r.bottom), tc);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
}

ocg_rectf ocg_modal_frame(ocg_gfx *rt, const ocg_modal_spec *s,
                               float W, float H) {
    ocg_rectf all = ocg_draw_rf(0, 0, W, H);
    ocg_gfx_fill(rt, ocg_draw_gr(all), 0x000000, 0.50f);

    /* Two sizes rather than free arithmetic: the old per-modal `cw = W - 160`
     * gave a six-row settings list a 720px card. */
    /* The card holds text, so it grows with it. At Largest text a fixed
     * 720x620 could not hold what it was asked to draw, and — since nothing
     * clipped — the overflow painted over the shell behind the card, with the
     * footer buttons underneath its own rows. */
    float want_w = OCG_UIS((s->size == OCG_MODAL_LG) ? 720.0f : 460.0f);
    /* Content-measured when the spec says so: the two-value enum gave a
     * three-ocg_field form a 300px card whatever its rows added up to, and the
     * status form's chip row was CLIPPED at the card's bottom edge. */
    float want_h = s->want_h > 0 ? OCG_UIS(s->want_h)
                                 : OCG_UIS((s->size == OCG_MODAL_LG) ? 620.0f : 300.0f);
    float cw = W - 96, ch = H - 96;
    /* "Too small to inset" is a question about the WINDOW, so it is asked of the
     * space the window offers, before the card is clamped to what it wants. Asked
     * after, a short card counted as a small window: a one-ocg_field form wants about
     * 206 DIPs, which is under 220, so at 100% scaling every short dialog was
     * stretched to the full height of the window. */
    int tiny_w = cw < 300, tiny_h = ch < 220;
    if (cw > want_w) cw = want_w;
    if (ch > want_h) ch = want_h;
    if (tiny_w) cw = W;
    if (tiny_h) ch = H;
    ocg_rectf card = ocg_draw_rf((W - cw) / 2, (H - ch) / 2, (W + cw) / 2, (H + ch) / 2);
    g_card = card;
    ocg_draw_fill_round(rt, card, OCG_R_OVERLAY, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, card, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);

    /* Title bar. The close button is a drawn hit-box, like everything else on
     * the card. */
    /* Title then subtitle, STACKED by the title's own height rather than by a
     * constant 30: at large text the two were drawn on top of each other, since
     * the title grew and the subtitle's offset did not. */
    int has_sub = (s->subtitle && s->subtitle[0]) ? 1 : 0;
    float title_line = OCG_UIS(30.0f);
    ocg_draw_text(rt, s->title, ocg_draw_display(),
              ocg_draw_rf(card.left + OCG_MODAL_PAD, card.top + OCG_UIS(10),
                 card.right - OCG_UIS(56), card.top + OCG_UIS(10) + title_line),
              OCG_COL_TEXT);
    /* The subtitle WRAPS, and the header grows to hold it. It was given a flat
     * OCG_UIS(20) — one line — so a card narrower than the sentence showed its first
     * few words and an ellipsis, which at 240 DPI is most of them. Measured
     * rather than assumed, and by the same call that draws it, so the two cannot
     * disagree; a two-line subtitle now costs the body two lines instead of
     * silently losing the text. */
    float sub_w = (card.right - OCG_UIS(56)) - (card.left + OCG_MODAL_PAD);
    float sub_h = has_sub ? ocg_draw_text_height(s->subtitle, ocg_draw_meta_w(), sub_w) : 0;
    if (has_sub && sub_h < OCG_UIS(20)) sub_h = OCG_UIS(20);
    /* The subtitle YIELDS when the card cannot afford it. At a large text size in
     * a small window the header and the footer together consume the whole card —
     * measured at 240 DPI with zoom and Largest text, the body came out NINE DIP
     * tall, which is a scroller over nothing. The subtitle is the only part of the
     * chrome that explains rather than does, so it is what goes; the title, the
     * close button and the buttons all still work without it. */
    if (has_sub && (ch - (OCG_UIS(10) + title_line + sub_h + OCG_UIS(12)) - OCG_MODAL_FOOT_H) < OCG_UIS(140)) {
        has_sub = 0;
        sub_h = 0;
    }
    if (has_sub)
        ocg_draw_text(rt, s->subtitle, ocg_draw_meta_w(),
                  ocg_draw_rf(card.left + OCG_MODAL_PAD, card.top + OCG_UIS(10) + title_line,
                     card.right - OCG_UIS(56), card.top + OCG_UIS(10) + title_line + sub_h),
                  OCG_COL_FAINT);
    /* Measured from the same numbers the title block was drawn with, so the body
     * starts BELOW it — OCG_MODAL_TITLE_H plus a constant under-counted once the
     * title grew, and the first row of every card was clipped by the divider. */
    float title_h = OCG_UIS(10) + title_line + sub_h + OCG_UIS(12);

    g_close_btn = ocg_draw_rf(card.right - OCG_UIS(44), card.top + OCG_UIS(12),
                           card.right - OCG_UIS(16), card.top + OCG_UIS(40));
    if (ocg_draw_in_rect(g_close_btn, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y()))
        ocg_draw_fill_round(rt, g_close_btn, OCG_R_CONTROL, OCG_COL_HOVER);
    /* The same glyph the members pane closes with (there is no Lucide X in the
     * vendored set), centred so the 28px box is the target rather than the mark. */
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "\xC3\x97", ocg_draw_ui(), g_close_btn, OCG_COL_MUTED);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
    ocg_draw_fill(rt, ocg_draw_rf(card.left, card.top + title_h - 1, card.right, card.top + title_h), OCG_COL_BORDER);

    /* Footer: a rule, then buttons right-to-left. Order is fixed here so no modal
     * invents its own: primary rightmost, danger pushed to the left edge. */
    g_n_modal_btns = 0;
    g_primary_cmd = -1;
    float foot_top = card.bottom - OCG_MODAL_FOOT_H;
    if (s->n_buttons > 0) {
        ocg_draw_fill(rt, ocg_draw_rf(card.left, foot_top, card.right, foot_top + 1), OCG_COL_BORDER);
        float bx = card.right - OCG_MODAL_PAD;
        for (int i = s->n_buttons - 1; i >= 0; i--) {
            const ocg_mbtn *b = &s->buttons[i];
            if (!b->label || !b->label[0]) continue;
            if (b->kind == OCG_MB_DANGER) continue;      /* placed separately, left */
            float bw = ocg_draw_btn_width(b->label);
            ocg_rectf r = ocg_draw_rf(bx - bw, foot_top + 14, bx, foot_top + 46);
            if (b->cmd == g_off_cmd) {
                /* Not yet: drawn, named for a reader, and no target for a click
                 * or Enter. */
                ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
                ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_ui()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, b->label, ocg_draw_ui(), ocg_draw_rf(r.left, r.top + 1, r.right, r.bottom), OCG_COL_FAINT);
                ocg_draw_ui()->align = ST_ALIGN_LEFT;
                bx = r.left - 10;
                continue;
            }
            ocg_modal_button(rt, r, b->label, b->kind);
            if (g_n_modal_btns < OCG_MODAL_MAX_BTNS) {
                g_btns[g_n_modal_btns].r = r;
                g_btns[g_n_modal_btns].cmd = b->cmd;
                g_btns[g_n_modal_btns].kind = b->kind;
                /* The word on the button IS its accessible name (REQ-290) — a
                 * button announced as "modal.button.1" tells a screen reader
                 * nothing and a test nothing it did not already know. */
                snprintf(g_btns[g_n_modal_btns].label,
                         sizeof g_btns[g_n_modal_btns].label, "%s", modal_btn_name(b));
                g_n_modal_btns++;
            }
            if (b->kind == OCG_MB_PRIMARY || b->kind == OCG_MB_DANGER_PRIMARY)
                g_primary_cmd = b->cmd;
            bx = r.left - 10;
        }
        /* Danger on the far left, away from the primary — a destructive button
         * beside "Save" is a misclick waiting to happen. */
        float dx = card.left + OCG_MODAL_PAD;
        for (int i = 0; i < s->n_buttons; i++) {
            const ocg_mbtn *b = &s->buttons[i];
            if (b->kind != OCG_MB_DANGER || !b->label || !b->label[0]) continue;
            float bw = ocg_draw_btn_width(b->label);
            ocg_rectf r = ocg_draw_rf(dx, foot_top + 14, dx + bw, foot_top + 46);
            ocg_modal_button(rt, r, b->label, OCG_MB_DANGER);
            if (g_n_modal_btns < OCG_MODAL_MAX_BTNS) {
                g_btns[g_n_modal_btns].r = r;
                g_btns[g_n_modal_btns].cmd = b->cmd;
                g_btns[g_n_modal_btns].kind = b->kind;
                /* Named as the others are (REQ-290): a danger button left
                 * nameless was announced as nothing, or as whatever this slot
                 * last held. */
                snprintf(g_btns[g_n_modal_btns].label,
                         sizeof g_btns[g_n_modal_btns].label, "%s", modal_btn_name(b));
                g_n_modal_btns++;
            }
            dx = r.right + 10;
        }
    }

    {   /* Clamped at the source too: a modal handed an inverted body draws its
         * rows at negative heights, which is the same defect one layer up. */
        float bt = card.top + title_h, bb = foot_top - 8;
        float bl = card.left + OCG_MODAL_PAD, br = card.right - OCG_MODAL_PAD;
        if (bb < bt) bb = bt;
        if (br < bl) br = bl;
        return ocg_draw_rf(bl, bt, br, bb);
    }
}

/* The text a field was given. */
static struct { char *buf; size_t cap; } g_form_longer[OCG_FORM_MAX_FIELDS];   /* the open form's; buf NULL for most */

void ocg_modal_form_longer(int field, char *buf, size_t cap) {
    if (field < 0 || field >= OCG_FORM_MAX_FIELDS) return;
    g_form_longer[field].buf = buf;
    g_form_longer[field].cap = cap;
}

static const char *form_given(const ocg_text_field *f) {
    ptrdiff_t i = g_form_f ? f - g_form_f : -1;
    return i >= 0 && i < g_form_n && g_form_longer[i].buf ? g_form_longer[i].buf : f->value;
}

/* `w` is the row's width. The count is the field's own where it has one; before
 * the ocg_field is placed it is estimated in the UI face at the width it will have
 * -- the box OCG_FORM_BOX_INSET in from each side, the text 9 in from that -- with a
 * line to spare, since the estimate and the ocg_field may wrap a long word
 * differently. */
static float form_multi_h(const ocg_text_field *f, float w) {
    /* The UI line pitch; the five-line floor is the box this ocg_field always had. */
    float lh = OCG_UIS(22.0f);
    float floor_h = OCG_UIS(22.0f) * (float)FORM_MULTI_MIN + OCG_UIS(8.0f);
    int lines = FORM_MULTI_MIN;
    if (f && form_given(f)[0]) {
        int i = (g_form_f && f >= g_form_f && f < g_form_f + g_form_n) ? (int)(f - g_form_f) : -1;
        int n = (i >= 0 && g_form_lines[i] > 0)
              ? g_form_lines[i]
              : ocg_draw_text_lines(form_given(f), ocg_draw_ui(), w - 2 * OCG_FORM_BOX_INSET - 18.0f - OCG_UIS(8.0f)) + 1;
        if (n > lines) lines = n;
        if (lines > FORM_MULTI_MAX) lines = FORM_MULTI_MAX;
    }
    float h = lh * (float)lines + OCG_UIS(12.0f);
    return h > floor_h ? h : floor_h;
}

/* The room a text field's hint takes below its box: its wrapped height, and
 * never less than the one line every hint was given before it wrapped. */
static float form_hint_h(const char *hint, float w) {
    float h = ocg_draw_text_height(hint, ocg_draw_meta_w(), w) + OCG_UIS(3.0f);
    return h > OCG_UIS(20.0f) ? h : OCG_UIS(20.0f);
}

/* The width a choice chip takes: one measure for ocg_modal_form_rowh's wrap and the
 * painter's. */
static float form_chip_w(const char *opt) {
    return ocg_draw_text_width(opt, ocg_draw_meta()) + FORM_CHIP_PAD_X;
}

/* Field `f`'s text as it stands: its editor's, while the form is open. */
static const char *form_live_text(const ocg_text_field *f) {
    if (g_form_f && f >= g_form_f && f < g_form_f + g_form_n && ocg_field_form_edit()[f - g_form_f])
        return ocg_field_form_edit()[f - g_form_f]->buf;
    return form_given(f);
}

/* The suggestions field `f` shows now: none once its text starts with one. */
static int form_suggestions(const ocg_text_field *f, oca_channel_prefix *p) {
    if (f->kind != OCG_FF_TEXT || !g_form_suggest || !g_form_suggest[0] || !g_form_f ||
        f != g_form_f + g_form_suggest_field) return 0;
    int n = oca_channel_prefixes_parse(g_form_suggest, p, OCA_CHANNEL_PREFIX_MAX);
    const char *t = form_live_text(f);
    for (int k = 0; k < n; k++)
        if (!strncmp(t, p[k].prefix, strlen(p[k].prefix))) return 0;
    return n;
}

/* The lines `n` suggestion chips wrap to in a row `w` wide. */
static int form_suggest_rows(const oca_channel_prefix *p, int n, float w) {
    int rows = 1;
    float bx = 0;
    for (int k = 0; k < n; k++) {
        float bw = form_chip_w(p[k].prefix);
        if (bx > 0 && bx + bw > w) { rows++; bx = 0; }
        bx += bw + FORM_CHIP_GAP_X;
    }
    return rows;
}

float ocg_modal_form_rowh(const ocg_text_field *f, float w) {
    /* A check's hint is its description, under the label (an agent's scopes,
     * a webhook's events): measured here as the painter draws it. */
    if (f->kind == OCG_FF_CHECK)
        return FORM_BOX_H + (f->hint && f->hint[0] ? form_hint_h(f->hint, w - FORM_CHECK_LBL_X) : 0) + FORM_CHECK_GAP;
    if (f->kind == OCG_FF_CHOICE) {
        /* Measured, and wrapped like the painter wraps: a five-option row at
         * Large text does not fit one line, and a height that ignores that is
         * how the last chips fell off the card. */
        int rows = 1;
        float bx = 0;
        const char *p2 = f->hint ? f->hint : "";
        int k = 0;
        while (*p2 && k < 8) {
            char opt[48]; int oi = 0;
            while (*p2 && *p2 != '|' && oi + 1 < (int)sizeof opt) opt[oi++] = *p2++;
            opt[oi] = '\0';
            if (*p2 == '|') p2++;
            float bw = form_chip_w(opt);
            if (bx > 0 && bx + bw > w) { rows++; bx = 0; }
            bx += bw + FORM_CHIP_GAP_X;
            k++;
        }
        return FORM_CHIP_TOP + (float)(rows - 1) * FORM_CHIP_PITCH + FORM_BOX_H + FORM_CHOICE_GAP;
    }
    /* A select's `hint` is its options, not a line under it: measured as one,
     * the time zone list wrapped to a row two hundred pixels tall and pushed
     * the read-aloud voice off the bottom of Edit profile. */
    if (f->kind == OCG_FF_SELECT) return FORM_BOX_TOP + FORM_BOX_H + FORM_ROW_GAP;
    /* A hint wraps, and its row grows by the lines it takes: one cut to a
     * single line lost the half of a sentence that said what to do. */
    float hint = (f->hint && f->hint[0]) ? form_hint_h(f->hint, w) : 0;
    if (f->kind == OCG_FF_MULTILINE)
        return FORM_BOX_TOP + form_multi_h(f, w) + hint + FORM_MULTI_GAP;
    oca_channel_prefix sp[OCA_CHANNEL_PREFIX_MAX];
    int ns = form_suggestions(f, sp);
    /* The hint's own gap above it, the chips' gap, their lines, and room
     * under them before the next label. */
    float chips = ns ? 2 * FORM_HINT_GAP + (float)(form_suggest_rows(sp, ns, w) - 1) * FORM_CHIP_PITCH + FORM_BOX_H + OCG_UIS(8.0f) : 0;
    return FORM_BOX_TOP + FORM_BOX_H + hint + chips + FORM_ROW_GAP;
}

/* Each row's top below the body's, and the rows' whole height, as ocg_modal_draw_form
 * lays them out in a body `w` wide: one count for the painter and for Tab's
 * scroll to a row out of sight. */
static float form_row_tops(float w, float *tops) {
    float total = 4;
    for (int i = 0; i < g_form_n; i++) { tops[i] = total; total += ocg_modal_form_rowh(&g_form_f[i], w); }
    return total;
}

void ocg_modal_draw_form(ocg_gfx *rt, ocg_rectf body) {
    g_n_form_hits = 0;
    g_n_form_sel_rows = 0;
    for (int i = 0; i < OCG_FORM_MAX_FIELDS; i++) g_form_sel_box[i] = ocg_draw_rf(0, 0, 0, 0);
    if (!g_form_f) return;
    /* Rows that do not fit the card scroll (the wheel moves g_form_scroll).
     * A row is drawn whole or not at all, so a text ocg_field is never half
     * under the edge with its keyboard still in it; and when the keyboard
     * moves to a row out of sight, the rows move to show it. */
    for (int i = 0; i < OCG_FORM_MAX_FIELDS; i++) g_form_erect[i] = ocg_draw_rf(0, 0, 0, 0);
    g_form_body = body;
    float tops[OCG_FORM_MAX_FIELDS], view = body.bottom - body.top;
    float total = form_row_tops(body.right - body.left, tops);
    g_form_scroll_max = total > view ? total - view : 0;
    {
        int fk = -1;
        for (int i = 0; i < g_form_n && fk < 0; i++)
            if ((ocg_field_form_edit()[i] && ocg_field_focus() == ocg_field_form_edit()[i]) || g_form_focus == i) fk = i;
        if (fk >= 0 && fk != g_form_scroll_focus) {
            float rb = (fk + 1 < g_form_n ? tops[fk + 1] : total);
            if (tops[fk] - 4 < g_form_scroll) g_form_scroll = tops[fk] - 4;
            else if (rb > g_form_scroll + view) g_form_scroll = rb - view;
        }
        g_form_scroll_focus = fk;
    }
    if (g_form_scroll > g_form_scroll_max) g_form_scroll = g_form_scroll_max;
    if (g_form_scroll < 0) g_form_scroll = 0;
    float y = body.top + 4 - g_form_scroll;
    for (int i = 0; i < g_form_n; i++) {
        const ocg_text_field *f = &g_form_f[i];
        float rh = ocg_modal_form_rowh(f, body.right - body.left);
        /* Whole or not at all: a row whose measured bottom crosses the body's is
         * skipped (half a pixel for rounding), and the measure is the drawn row. */
        if (g_form_scroll_max > 0 && (y < body.top - 0.5f || y + rh > body.bottom + 0.5f)) { y += rh; continue; }
        if (f->kind == OCG_FF_CHECK) {
            float cy0 = y + (FORM_BOX_H - FORM_CHECK_BOX) / 2;
            ocg_rectf box = ocg_draw_rf(body.left, cy0, body.left + FORM_CHECK_BOX, cy0 + FORM_CHECK_BOX);
            int on = atoi(f->value) != 0;
            ocg_draw_fill_round(rt, box, OCG_R_CONTROL, on ? OCG_COL_ACCENT : OCG_COL_INPUT);
            /* The ring says where the keyboard is, on a drawn ocg_field exactly as on
             * a text one -- without it, tabbing onto a check is invisible. */
            if (!on || g_form_focus == i)
                ocg_draw_stroke_round(rt, box, OCG_R_CONTROL,
                             g_form_focus == i ? OCG_COL_ACCENT : OCG_COL_BORDER,
                             g_form_focus == i ? 1.5f : 1.0f);
            if (on) {
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "\u2713", ocg_draw_meta(), box, OCG_COL_ON_ACCENT);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            ocg_draw_text(rt, f->label, ocg_draw_ui(), ocg_draw_rf(body.left + FORM_CHECK_LBL_X, y, body.right, y + FORM_BOX_H), OCG_COL_TEXT);
            if (f->hint && f->hint[0])
                ocg_draw_text(rt, f->hint, ocg_draw_meta_w(),
                              ocg_draw_rf(body.left + FORM_CHECK_LBL_X, y + FORM_BOX_H,
                                          body.right, y + FORM_BOX_H + form_hint_h(f->hint, body.right - body.left - FORM_CHECK_LBL_X)),
                              OCG_COL_MUTED);
            if (g_n_form_hits < (int)(sizeof g_form_hits / sizeof g_form_hits[0])) {
                /* The label is part of the target: a 20px box is not a click. */
                g_form_hits[g_n_form_hits].r = ocg_draw_rf(body.left, y, body.right, y + FORM_BOX_H);
                g_form_hits[g_n_form_hits].field = i;
                g_form_hits[g_n_form_hits].val = !on;
                g_n_form_hits++;
            }
            {   /* the box, a control a screen reader presses */
                char aid[32], nm[160];
                snprintf(aid, sizeof aid, "form.%d", i);
                snprintf(nm, sizeof nm, "%s, %s", f->label, on ? "on" : "off");
                ocg_draw_control(aid, nm, ocg_draw_rf(body.left, y, body.right, y + FORM_BOX_H));
            }
        } else if (f->kind == OCG_FF_CHOICE) {
            ocg_draw_text(rt, f->label, ocg_draw_ui_b(), ocg_draw_rf(body.left, y, body.right, y + FORM_LABEL_H), OCG_COL_TEXT);
            int cur = atoi(f->value), k = 0;
            float bx = body.left, cy = y + FORM_CHIP_TOP;
            const char *p2 = f->hint ? f->hint : "";
            while (*p2 && k < 8) {
                char opt[48]; int oi = 0;
                while (*p2 && *p2 != '|' && oi + 1 < (int)sizeof opt) opt[oi++] = *p2++;
                opt[oi] = '\0';
                if (*p2 == '|') p2++;
                float bw = form_chip_w(opt);
                /* Wrap, exactly as ocg_modal_form_rowh counted: a chip that would cross
                 * the body edge starts a new line instead of vanishing. */
                if (bx > body.left && bx + bw > body.right) { bx = body.left; cy += FORM_CHIP_PITCH; }
                ocg_rectf b = ocg_draw_rf(bx, cy, bx + bw, cy + FORM_BOX_H);
                int on = (k == cur);
                ocg_draw_chip_r(rt, b, opt, on);
                /* The chosen chip wears the ring when the row has the keyboard,
                 * so arrowing along a chip row is visible. */
                if (g_form_focus == i && on)
                    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_ACCENT, 1.5f);
                if (g_n_form_hits < (int)(sizeof g_form_hits / sizeof g_form_hits[0])) {
                    g_form_hits[g_n_form_hits].r = b;
                    g_form_hits[g_n_form_hits].field = i;
                    g_form_hits[g_n_form_hits].val = k;
                    g_n_form_hits++;
                }
                {   /* each choice a control a screen reader presses: it read the label alone */
                    char aid[32], nm[160];
                    snprintf(aid, sizeof aid, "form.%d.%d", i, k);
                    snprintf(nm, sizeof nm, "%s: %s%s", f->label, opt, on ? ", selected" : "");
                    ocg_draw_control(aid, nm, b);
                }
                bx = b.right + FORM_CHIP_GAP_X;
                k++;
            }
        } else if (f->kind == OCG_FF_SELECT) {
            ocg_draw_text(rt, f->label, ocg_draw_ui_b(), ocg_draw_rf(body.left, y, body.right, y + FORM_LABEL_H), OCG_COL_TEXT);
            float action_w = 0;
            if (i == g_form_action_field && g_form_on_action) {
                const char *lbl = g_form_action_busy ? g_form_action_busy_label : g_form_action_label;
                action_w = ocg_draw_text_width(lbl, ocg_draw_ui()) + OCG_UIS(28);
                g_form_action_btn = ocg_draw_rf(body.right - OCG_FORM_BOX_INSET - action_w, y + FORM_BOX_TOP,
                                       body.right - OCG_FORM_BOX_INSET, y + FORM_BOX_TOP + FORM_BOX_H);
                int hot = !g_form_action_busy && ocg_draw_in_rect(g_form_action_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y());
                ocg_draw_fill_round(rt, g_form_action_btn, OCG_R_CONTROL,
                           g_form_action_busy ? OCG_COL_INPUT : hot ? OCG_COL_HOVER : OCG_COL_INPUT);
                ocg_draw_stroke_round(rt, g_form_action_btn, OCG_R_CONTROL,
                             (g_form_focus == i && g_form_focus_btn) ? OCG_COL_ACCENT : OCG_COL_BORDER,
                             1.5f);
                ocg_draw_ui()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, lbl, ocg_draw_ui(), g_form_action_btn,
                          g_form_action_busy ? OCG_INK_ON(OCG_TH_FAINT, OCG_TH_INPUT)
                                             : OCG_INK_ON(OCG_TH_TEXT, hot ? OCG_TH_HOVER : OCG_TH_INPUT));
                ocg_draw_ui()->align = ST_ALIGN_LEFT;
                action_w += OCG_UIS(8);
            }
            ocg_rectf box = ocg_draw_rf(body.left + OCG_FORM_BOX_INSET, y + FORM_BOX_TOP,
                           body.right - OCG_FORM_BOX_INSET - action_w, y + FORM_BOX_TOP + FORM_BOX_H);
            int open = (g_form_sel_field == i) || (g_form_focus == i && !g_form_focus_btn);
            ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_INPUT);
            /* The accent ring while the list is open, matching what a focused
             * text ocg_field wears: the same "this control has the keyboard" cue,
             * because while a list is open it does. */
            ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, open ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.5f);
            g_form_sel_box[i] = box;
            char cur[96];
            if (!ocg_ui_sel_opt(f->hint, atoi(f->value), cur, sizeof cur)) cur[0] = '\0';
            ocg_draw_text(rt, cur, ocg_draw_ui(), ocg_draw_rf(box.left + FORM_TEXT_X, box.top + FORM_SEL_TEXT_Y,
                                        box.right - FORM_SEL_TEXT_R, box.bottom),
                      cur[0] ? OCG_COL_TEXT : OCG_COL_FAINT);
            /* A chevron, so the ocg_field reads as one that opens rather than one
             * you type into — the only thing distinguishing the two shapes. */
            ocg_draw_text(rt, open ? "▴" : "▾", ocg_draw_meta(),
                      ocg_draw_rf(box.right - FORM_SEL_CHEV_L, box.top + FORM_SEL_CHEV_Y,
                         box.right - FORM_SEL_CHEV_R, box.bottom), OCG_COL_FAINT);
            {   /* As a control (REQ-290): the list's box, pressed to open it.
                 * It was drawn and clickable and absent from the tree, so every
                 * picker built on a form (who, which channel) was out of reach. */
                char aid[32], nm[160];
                snprintf(aid, sizeof aid, "form.%d", i);
                snprintf(nm, sizeof nm, "%s: %s", f->label, cur[0] ? cur : "none chosen");
                ocg_draw_control(aid, nm, box);
            }
        } else {
            ocg_draw_text(rt, f->label, ocg_draw_ui_b(), ocg_draw_rf(body.left, y, body.right, y + FORM_LABEL_H), OCG_COL_TEXT);
            float bh = f->kind == OCG_FF_MULTILINE ? form_multi_h(f, body.right - body.left) : FORM_BOX_H;
            ocg_rectf box = ocg_draw_rf(body.left + OCG_FORM_BOX_INSET, y + FORM_BOX_TOP,
                           body.right - OCG_FORM_BOX_INSET, y + FORM_BOX_TOP + bh);
            ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_INPUT);
            /* The focused ocg_field gets the accent ring, so tabbing is visible: the
             * ocg_field itself draws no border. */
            int focused = (ocg_field_form_edit()[i] && ocg_field_focus() == ocg_field_form_edit()[i]);
            /* ONE weight for both states; only the COLOUR says which has focus.
             * A 1.0px stroke on a rounded rect antialiases to something so faint
             * at 100% that an unfocused ocg_field read as a half-drawn box beside
             * the focused one's crisp ring — reported as the ocg_field being broken,
             * which it was not: both rows draw through this same line. Weight
             * now says "this is a field", colour says "this one has the
             * keyboard", and the two facts stop competing. */
            ocg_draw_stroke_round(rt, box, OCG_R_CONTROL,
                         i == g_form_err_field ? OCG_COL_DANGER : focused ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.5f);
            g_form_erect[i] = box;
            {   /* The box, as a control (REQ-290): a text field reached by name,
                 * pressed into as a click is. A password's value is not said. */
                char aid[32], nm[200];
                snprintf(aid, sizeof aid, "form.%d", i);
                if (f->kind == OCG_FF_PASSWORD || !ocg_field_form_edit()[i]) snprintf(nm, sizeof nm, "%s", f->label);
                else snprintf(nm, sizeof nm, "%s: %s", f->label, ocg_field_form_edit()[i]->buf);
                ocg_draw_control(aid, nm, box);
            }
            if (ocg_field_form_edit()[i])
                ocg_field_draw(rt, ocg_field_form_edit()[i], ocg_draw_rf(box.left + FORM_TEXT_X, box.top + FORM_BOX_PAD_Y,
                                                  box.right - FORM_TEXT_X, box.bottom - FORM_BOX_PAD_Y), OCG_COL_TEXT);
            float under = box.bottom;
            if (f->hint && f->hint[0]) {
                float hint_bot = box.bottom + FORM_HINT_GAP + form_hint_h(f->hint, body.right - body.left);
                ocg_draw_text(rt, f->hint, ocg_draw_meta_w(),
                          ocg_draw_rf(body.left, box.bottom + FORM_HINT_GAP, body.right, hint_bot),
                          i == g_form_err_field ? OCG_COL_DANGER : OCG_COL_FAINT);
                under = hint_bot;
            }
            /* Its suggestions, one chip each, under the hint; each says what it
             * is for to a screen reader. */
            oca_channel_prefix sp[OCA_CHANNEL_PREFIX_MAX];
            int ns = form_suggestions(f, sp);
            float bx = body.left, cy = under + FORM_HINT_GAP;
            for (int k = 0; k < ns; k++) {
                float bw = form_chip_w(sp[k].prefix);
                if (bx > body.left && bx + bw > body.right) { bx = body.left; cy += FORM_CHIP_PITCH; }
                ocg_rectf b = ocg_draw_rf(bx, cy, bx + bw, cy + FORM_BOX_H);
                ocg_draw_chip_r(rt, b, sp[k].prefix, 0);
                if (g_n_form_hits < (int)(sizeof g_form_hits / sizeof g_form_hits[0])) {
                    g_form_hits[g_n_form_hits].r = b;
                    g_form_hits[g_n_form_hits].field = i;
                    g_form_hits[g_n_form_hits].val = OCG_FORM_SUGGEST_BASE + k;
                    g_n_form_hits++;
                }
                char aid[40], nm[160];
                snprintf(aid, sizeof aid, "form.%d.suggest.%d", i, k);
                snprintf(nm, sizeof nm, "Start with %s%s%s", sp[k].prefix, sp[k].desc[0] ? ": " : "", sp[k].desc);
                ocg_draw_control(aid, nm, b);
                bx = b.right + FORM_CHIP_GAP_X;
            }
        }
        y += rh;
    }
    /* Where the rows are, when there are more than fit: a thin bar on the
     * right edge, as long as the share that shows. */
    if (g_form_scroll_max > 0) {
        float th = view * view / total;
        float ty = body.top + (view - th) * (g_form_scroll / g_form_scroll_max);
        ocg_draw_fill_round(rt, ocg_draw_rf(body.right - 3, ty, body.right, ty + th), 1.5f, OCG_COL_BORDER);
    }

    /* The open list, drawn after every ocg_field so it covers the ones below it
     * rather than being covered by them — the whole reason it is a second pass
     * and not part of the OCG_FF_SELECT branch above. */
    if (g_form_sel_field >= 0 && g_form_sel_field < g_form_n) {
        const ocg_text_field *f = &g_form_f[g_form_sel_field];
        ocg_rectf box = g_form_sel_box[g_form_sel_field];
        int total = ocg_ui_sel_count(f->hint);
        float rowh = OCG_UIS(26.0f);
        /* How many rows FIT, not how many we would like. The body is clipped to
         * itself, so a panel taller than the body is not "mostly visible" — it
         * is cut, and cut flush against the clip it loses its border with the
         * rows (see OCG_FORM_BOX_INSET). Sizing to the space is what keeps the list
         * a list rather than a rectangle with one side. */
        float avail = (body.bottom - body.top) - 2 * OCG_FORM_BOX_INSET - 8;
        int fits = (int)(avail / rowh);
        int vis = total;
        if (vis > OCG_FORM_SEL_VISIBLE) vis = OCG_FORM_SEL_VISIBLE;
        if (vis > fits) vis = fits;
        if (vis > 0 && box.right > box.left) {
            float ph = (float)vis * rowh + 8;
            /* Below the field, or ABOVE it when there is not room. Wherever it
             * lands it stays OCG_FORM_BOX_INSET inside the body on both edges, so
             * its stroke is never flush with the clip. */
            float lo = body.top + OCG_FORM_BOX_INSET, hi = body.bottom - OCG_FORM_BOX_INSET - ph;
            float top = box.bottom + 2;
            if (top > hi) {
                float above = box.top - 2 - ph;
                top = (above >= lo) ? above : hi;
            }
            if (top < lo) top = lo;
            if (top > hi) top = hi;
            /* Never leave a SLIVER of another field's box showing. The panel is
             * opaque, so wherever its top edge lands inside a box, it covers all
             * of that box except the few pixels above — and a stray rounded
             * top edge four pixels above the panel's own reads as a doubled,
             * broken line rather than as a list over a field. So the panel
             * either clears a box completely or covers it completely: snap up
             * first, and only down if up will not fit. */
            for (int k = 0; k < g_form_n; k++) {
                if (k == g_form_sel_field) continue;
                ocg_rectf b2 = (g_form_f[k].kind == OCG_FF_SELECT) ? g_form_sel_box[k]
                                                           : g_form_erect[k];
                if (b2.right <= b2.left) continue;
                if (top <= b2.top || top >= b2.bottom) continue;   /* clear already */
                float up = b2.top - 2, down = b2.bottom + 2;
                if (up >= lo)        top = up;
                else if (down <= hi) top = down;
                break;              /* one adjustment; the rows are far enough apart */
            }
            ocg_rectf panel = ocg_draw_rf(box.left, top, box.right, top + ph);
            /* NO drop shadow. The time dropdown (draw_tp) casts one in
             * OCG_COL_RAIL, which is invisible against the dark sidebar it opens
             * over and a hard navy band against a white modal card — copying it
             * here put a heavy dark line under the list. A card-borne dropdown
             * gets its separation from its border, and from the surface it
             * covers being a different shade. */
            ocg_draw_fill_round(rt, panel, OCG_R_CONTROL, OCG_COL_BASE);
            ocg_draw_stroke_round(rt, panel, OCG_R_CONTROL, OCG_COL_BORDER, 1.5f);
            /* Clamp the scroll HERE, not at the wheel: the visible count depends
             * on the panel, and the panel is decided in this pass. */
            int maxs = total - vis; if (maxs < 0) maxs = 0;
            if (g_form_sel_scroll > maxs) g_form_sel_scroll = maxs;
            if (g_form_sel_scroll < 0) g_form_sel_scroll = 0;
            int cur = atoi(f->value);
            for (int k = 0; k < vis; k++) {
                int idx = g_form_sel_scroll + k;
                char opt[96];
                if (!ocg_ui_sel_opt(f->hint, idx, opt, sizeof opt)) break;
                ocg_rectf r2 = ocg_draw_rf(panel.left + 3, panel.top + 4 + (float)k * rowh,
                              panel.right - 3, panel.top + 4 + (float)(k + 1) * rowh);
                if (idx == cur) ocg_draw_fill_round(rt, r2, OCG_R_CONTROL, OCG_COL_SELECT);
                ocg_draw_text(rt, opt, ocg_draw_ui(), ocg_draw_rf(r2.left + 8, r2.top + 3, r2.right - 6, r2.bottom),
                          OCG_COL_TEXT);
                {   /* each choice, as a control (REQ-290) */
                    char aid[32], nm[120];
                    snprintf(aid, sizeof aid, "form.%d.%d", g_form_sel_field, idx);
                    snprintf(nm, sizeof nm, "%s%s", opt, idx == cur ? ", selected" : "");
                    ocg_draw_control(aid, nm, r2);
                }
                if (g_n_form_sel_rows < OCG_FORM_SEL_VISIBLE) {
                    g_form_sel_rows[g_n_form_sel_rows].r = r2;
                    g_form_sel_rows[g_n_form_sel_rows].val = idx;
                    g_n_form_sel_rows++;
                }
            }
        }
    }
}

void ocg_modal_form_collect(int save) {
    if (save && g_form_f)
        for (int i = 0; i < g_form_n; i++) {
            if (!ocg_field_form_edit()[i]) continue;       /* checks/choices are written on click */
            if (g_form_longer[i].buf) snprintf(g_form_longer[i].buf, g_form_longer[i].cap, "%s", ocg_field_form_edit()[i]->buf);
            else snprintf(g_form_f[i].value, sizeof g_form_f[i].value, "%s", ocg_field_form_edit()[i]->buf);
        }
    g_form_result = save ? 1 : 0;
    g_form_done = 1;
}

float ocg_modal_form_side_h(void) {
    return OCG_UIS(4.0f) + OCG_UIS(22.0f) + OCG_UIS(128.0f) + OCG_UIS(16.0f) + 2 * OCG_UIS(34.0f);
}

void ocg_modal_draw_form_side(ocg_gfx *rt, const oca_model *m, ocg_rectf col) {
    g_form_side.up_btn = ocg_draw_rf(0, 0, 0, 0);
    g_form_side.rm_btn = ocg_draw_rf(0, 0, 0, 0);
    if (!m) return;
    const char *nm = oca_model_user_name(m, g_form_side.uid);
    if (!nm || !nm[0]) nm = "user";
    float y = col.top + OCG_UIS(4.0f);
    ocg_draw_text(rt, "Profile photo", ocg_draw_ui_b(), ocg_draw_rf(col.left, y, col.right, y + OCG_UIS(20.0f)), OCG_COL_TEXT);
    y += OCG_UIS(22.0f);
    float cx = (col.left + col.right) / 2, d = OCG_UIS(128.0f);
    ocg_draw_user_avatar(rt, m, g_form_side.uid, nm, ocg_draw_rf(cx - d / 2, y, cx + d / 2, y + d),
                     ocg_draw_display());
    y += d + OCG_UIS(16.0f);
    /* Remove only when there is something to remove, as the self card had it. */
    int has = ocg_draw_avatar_of(m, g_form_side.uid) != 0;
    for (int k = 0; k < 1 + has; k++) {
        ocg_rectf b = ocg_draw_rf(col.left, y, col.right, y + OCG_UIS(28.0f));
        int hov = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hov) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, k ? "Remove photo" : "Upload photo", ocg_draw_meta(), b,
                  hov ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        if (k) g_form_side.rm_btn = b; else g_form_side.up_btn = b;
        y += OCG_UIS(34.0f);
    }
}

int ocg_modal_cal_rows(int yr, int mon) {
    struct tm first; memset(&first, 0, sizeof first);
    first.tm_year = yr - 1900; first.tm_mon = mon; first.tm_mday = 1;
    first.tm_hour = 12; first.tm_isdst = -1;
    mktime(&first);
    return (first.tm_wday + ocg_ui_sch_days_in(yr, mon) + 6) / 7;
}

void ocg_modal_cal_month_draw(ocg_gfx *rt, float cx, float y, int yr, int mon, const char *const ini[7],
                           ocg_calday_fn look, void *ctx, ocg_calday *out, int *n_out) {
    time_t nowt = ocg_ui_app_time(); struct tm nv; int ty = 0, tm_ = 0, td = 0;
    if (ocs_localtime_r(&nowt, &nv)) { ty = nv.tm_year + 1900; tm_ = nv.tm_mon; td = nv.tm_mday; }
    int oa = ocg_draw_meta()->align;
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    for (int i = 0; i < 7; i++)
        ocg_draw_text(rt, ini[i], ocg_draw_meta(), ocg_draw_rf(cx + i * OCG_SCH_CELL_W, y, cx + (i + 1) * OCG_SCH_CELL_W, y + OCG_UIS(20.0f)),
                  OCG_COL_FAINT);
    y += OCG_UIS(22.0f);
    struct tm first; memset(&first, 0, sizeof first);
    first.tm_year = yr - 1900; first.tm_mon = mon; first.tm_mday = 1;
    first.tm_hour = 12; first.tm_isdst = -1;
    mktime(&first);
    int lead = first.tm_wday, n = ocg_ui_sch_days_in(yr, mon);
    for (int d = 1; d <= n; d++) {
        int slot = lead + d - 1, row = slot / 7, col = slot % 7;
        ocg_rectf c = ocg_draw_rf(cx + col * OCG_SCH_CELL_W + OCG_UIS(2.0f), y + row * OCG_SCH_CELL_H + OCG_UIS(2.0f),
                     cx + (col + 1) * OCG_SCH_CELL_W - OCG_UIS(2.0f), y + (row + 1) * OCG_SCH_CELL_H - OCG_UIS(2.0f));
        int on = 0;
        int mark = look(yr, mon, d, &on, ctx);
        int today = yr == ty && mon == tm_ && d == td;
        int chosen = mark >= 2;
        /* The band: the cell's full width, so neighbours join into one bar; it
         * stops at a row's ends, at the month's ends, and halfway under the pills. */
        if (mark == 1 || mark == 3 || mark == 4) {
            float bl = cx + col * OCG_SCH_CELL_W, br = cx + (col + 1) * OCG_SCH_CELL_W;
            if (mark == 3) bl = (bl + br) / 2;
            if (mark == 4) br = (bl + br) / 2;
            ocg_rectf band = ocg_draw_rf(bl, c.top, br, c.bottom);
            int lend = col == 0 || d == 1, rend = col == 6 || d == n;
            if ((lend || rend) && mark == 1) {
                /* Round only the end that is one: the rounded bar clipped to
                 * that half, a square half for the side that goes on. The two
                 * halves do not overlap, so the tint stays even. */
                float mid = (band.left + band.right) / 2;
                ocg_rectf rl = ocg_draw_rf(band.left, band.top, lend ? mid : band.left, band.bottom);
                ocg_rectf rr = ocg_draw_rf(rend ? mid : band.right, band.top, band.right, band.bottom);
                if (lend) { ocg_gfx_clip_push(rt, ocg_draw_gr(rl)); ocg_draw_fill_round_a(rt, band, OCG_R_CONTROL, OCG_COL_ACCENT, 0.18f); ocg_gfx_clip_pop(rt); }
                if (rend) { ocg_gfx_clip_push(rt, ocg_draw_gr(rr)); ocg_draw_fill_round_a(rt, band, OCG_R_CONTROL, OCG_COL_ACCENT, 0.18f); ocg_gfx_clip_pop(rt); }
                ocg_draw_fill_rect_a(rt, ocg_draw_rf(lend ? mid : band.left, band.top, rend ? mid : band.right, band.bottom), OCG_COL_ACCENT, 0.18f);
            } else ocg_draw_fill_rect_a(rt, band, OCG_COL_ACCENT, 0.18f);
        }
        if (chosen)         ocg_draw_fill_round(rt, c, OCG_R_CONTROL, OCG_COL_ACCENT);
        else if (!mark && on && ocg_draw_in_rect(c, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, c, OCG_R_CONTROL, OCG_COL_HOVER);
        if (today && !chosen) ocg_draw_stroke_round(rt, c, OCG_R_CONTROL, OCG_COL_ACCENT, 1.0f);
        char num[4]; snprintf(num, sizeof num, "%d", d);
        ocg_draw_text(rt, num, ocg_draw_meta(), c, chosen ? OCG_COL_ON_ACCENT : on ? OCG_COL_TEXT : OCG_COL_FAINT);
        if (*n_out < 42) {
            out[*n_out].r = c; out[*n_out].y = yr; out[*n_out].m = mon; out[*n_out].d = d; out[*n_out].on = on;
            (*n_out)++;
        }
    }
    ocg_draw_meta()->align = oa;
}

/* Does field `i` take the keyboard through g_form_focus (a check, choice or
 * select) rather than as a text ocg_field through focus? */
static int form_field_is_drawn(int i) {
    if (i < 0 || i >= g_form_n) return 0;
    int k = g_form_f[i].kind;
    return k == OCG_FF_CHECK || k == OCG_FF_CHOICE || k == OCG_FF_SELECT;
}

/* Tab and Shift+Tab across every stop in the form: each field, plus the action
 * button beside one of them. Text fields take focus through ocg_field_focus_set; checks,
 * choices and selects hold it here, which is what makes them reachable at all. */
/* Scroll the form so row `i` is in view, in the body last drawn. A text ocg_field
 * in a row out of sight is hidden, and ocg_field_focus_set refuses a hidden field: Tab
 * onto one dropped the keyboard instead of moving it, and the rows never
 * scrolled to it. So the row is brought into view first, as ocg_modal_draw_form's
 * keep-in-view rule would, and its ocg_field shown; the next paint places it. */
static void form_scroll_to_row(int i) {
    float w = g_form_body.right - g_form_body.left, view = g_form_body.bottom - g_form_body.top;
    if (i < 0 || i >= g_form_n || w <= 0 || view <= 0) return;
    float tops[OCG_FORM_MAX_FIELDS];
    float total = form_row_tops(w, tops);
    float max = total > view ? total - view : 0;
    float rb = (i + 1 < g_form_n ? tops[i + 1] : total);
    if (tops[i] - 4 < g_form_scroll) g_form_scroll = tops[i] - 4;
    else if (rb > g_form_scroll + view) g_form_scroll = rb - view;
    if (g_form_scroll > max) g_form_scroll = max;
    if (g_form_scroll < 0) g_form_scroll = 0;
}

void ocg_modal_form_focus_step(ocg_window *owner, int dir) {
    (void)owner;
    if (!ocg_ui_form_open() || g_form_n <= 0) return;
    /* Where we are now: a focused text field, or a check/choice/select stop. */
    int at = g_form_focus;
    if (at < 0) {
        ocg_field *f = ocg_field_focus();
        for (int i = 0; i < g_form_n; i++) if (f && ocg_field_form_edit()[i] == f) { at = i; break; }
        if (at < 0) at = dir > 0 ? -1 : g_form_n;
    }
    for (int step = 0; step <= g_form_n + 1; step++) {
        /* The action button is a stop of its own, immediately after its field. */
        if (dir > 0 && !g_form_focus_btn && at == g_form_action_field && g_form_on_action) {
            g_form_focus = at; g_form_focus_btn = 1; ocg_field_focus_set(NULL); return;
        }
        if (dir < 0 && g_form_focus_btn) { g_form_focus_btn = 0; g_form_focus = at; ocg_field_focus_set(NULL); return; }
        g_form_focus_btn = 0;
        at += dir;
        if (at >= g_form_n) at = 0;
        if (at < 0) at = g_form_n - 1;
        if (dir < 0 && at == g_form_action_field && g_form_on_action) {
            g_form_focus = at; g_form_focus_btn = 1; ocg_field_focus_set(NULL); return;
        }
        if (ocg_field_form_edit()[at]) {
            g_form_focus = -1;
            form_scroll_to_row(at);
            ocg_field_show(ocg_field_form_edit()[at], 1);
            ocg_field_focus_set(ocg_field_form_edit()[at]);
            ocg_field_select_all(ocg_field_form_edit()[at]);
            return;
        }
        if (form_field_is_drawn(at)) { g_form_focus = at; ocg_field_focus_set(NULL); return; }
    }
}

int ocg_modal_form_focus_key(ocg_window *hwnd, int vk) {
    (void)hwnd;
    if (!ocg_ui_form_open() || g_form_focus < 0 || g_form_focus >= g_form_n) return 0;
    ocg_text_field *f = &g_form_f[g_form_focus];
    int nopt = 0;
    for (const char *p = f->hint; f->kind != OCG_FF_CHECK && p && *p; p++) if (*p == '|') nopt++;
    if (f->hint && f->hint[0] && f->kind != OCG_FF_CHECK) nopt++;
    int val = atoi(f->value);
    if (g_form_focus_btn) {
        if (vk == OCG_KEY_SPACE || vk == OCG_KEY_RETURN) {
            if (g_form_on_action && !g_form_action_busy) g_form_on_action(g_form_focus);
            return 1;
        }
        return 0;
    }
    if (f->kind == OCG_FF_CHECK && (vk == OCG_KEY_SPACE || vk == OCG_KEY_RETURN)) {
        snprintf(f->value, sizeof f->value, "%d", val ? 0 : 1);
        ocg_ui_invalidate();
        return 1;
    }
    if (f->kind == OCG_FF_SELECT && (vk == OCG_KEY_SPACE || vk == OCG_KEY_RETURN)) {
        g_form_sel_field = g_form_focus;
        g_form_sel_scroll = val - OCG_FORM_SEL_VISIBLE / 2;
        if (g_form_sel_scroll < 0) g_form_sel_scroll = 0;
        ocg_ui_invalidate();
        return 1;
    }
    if ((f->kind == OCG_FF_CHOICE || f->kind == OCG_FF_SELECT) &&
        (vk == OCG_KEY_LEFT || vk == OCG_KEY_RIGHT || vk == OCG_KEY_UP || vk == OCG_KEY_DOWN)) {
        int d = (vk == OCG_KEY_RIGHT || vk == OCG_KEY_DOWN) ? 1 : -1;
        int nv = val + d;
        if (nv < 0) nv = 0;
        if (nopt && nv >= nopt) nv = nopt - 1;
        if (nv != val) {
            snprintf(f->value, sizeof f->value, "%d", nv);
            if (g_form_on_pick) g_form_on_pick(g_form_focus, nv);
        }
        ocg_ui_invalidate();
        return 1;
    }
    return 0;
}

/* Returns 1 on OK with every field's `value` updated, 0 on Cancel.
 *
 * Synchronous, by a nested turn of the event loop (pump), because all sixteen
 * callers read the answer on the next line —
 * `if (ocg_modal_form_dialog(...)) oc_client_set_topic(...)`.
 * Turning that into a callback per site was the alternative and it buys nothing:
 * the loop is the same one the old GDI popup ran, and it already ran from inside
 * on_click, so re-entrancy here is not new. What IS new is that the sheet is the
 * app's own modal frame, so Esc, Enter, ✕, the scrim, the footer and the snapshot
 * rule all come from the same place as every other modal. */
/* Esc and Enter belong to the FRAME, but the focused text ocg_field gets the key
 * first. So each form field's `key` hook (this function) answers them, the way
 * the composer's key handling does. Without it Esc and Enter were dead in the
 * one modal where you are always typing. */
/* In a multi-line ocg_field Enter is a NEW LINE -- the thing prose needs -- so
 * submitting moves to Ctrl+Enter there, as it does in every editor that has
 * both. Esc still cancels from anywhere. */
static int form_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)shift;
    if (!ocg_ui_form_open()) return 0;
    if (key == OCG_KEY_RETURN && (!f->multi || ctrl)) { ocg_ui_modal_finish(1); return 1; }
    if (key == OCG_KEY_ESCAPE) { ocg_ui_modal_finish(0); return 1; }
    return 0;
}

int ocg_modal_form_dialog(ocg_window *owner, const char *title, ocg_text_field *f, int n) {
    if (!owner || !f || n <= 0) return 0;
    if (n > OCG_FORM_MAX_FIELDS) n = OCG_FORM_MAX_FIELDS;
    if (ocg_ui_form_open()) { ocg_modal_form_suggest_arm(-1, NULL); return 0; }   /* one at a time; see the header */

    g_form_f = f; g_form_n = n;
    snprintf(g_form_title, sizeof g_form_title, "%s", title ? title : "");
    memset(ocg_field_form_edit(), 0, OCG_FORM_MAX_FIELDS * sizeof(ocg_field *));
    for (int i = 0; i < OCG_FORM_MAX_FIELDS; i++) g_form_erect[i] = ocg_draw_rf(0, 0, 0, 0);

    /* The fields exist hidden and unplaced: the painter has not run yet, so
     * nobody knows where they go. ocg_ui_layout_natives shows them from the rects the
     * first paint records -- the same order the composer follows. */
    static ocg_field flds[OCG_FORM_MAX_FIELDS];
    for (int i = 0; i < n; i++) {
        if (f[i].kind != OCG_FF_TEXT && f[i].kind != OCG_FF_PASSWORD && f[i].kind != OCG_FF_MULTILINE) continue;
        ocg_field_init(&flds[i], NULL, f[i].kind == OCG_FF_MULTILINE, f[i].kind == OCG_FF_PASSWORD);
        flds[i].maxlen = (int)(g_form_longer[i].buf ? g_form_longer[i].cap : sizeof f[i].value) - 1;
        flds[i].key = form_key;
        ocg_field_form_edit()[i] = &flds[i];
        ocg_field_set(ocg_field_form_edit()[i], form_given(&f[i]));
    }

    g_form_done = 0; g_form_result = 0;
    /* No list is open when a form opens. It is per-form state, and a stale
     * ocg_field index from the last form would point into a different set of
     * fields — the same class of bug as a predicate whose default is a real
     * answer. */
    g_form_sel_field = -1; g_form_sel_scroll = 0;
    g_form_scroll = 0; g_form_scroll_max = 0; g_form_scroll_focus = -1;
    memset(g_form_lines, 0, sizeof g_form_lines);
    ocg_ui_modal_enter(owner, ocg_ui_form_open_ref());      /* paints once, so the rects exist */
    ocg_ui_layout_natives(owner);
    /* A multi-line ocg_field is as tall as its value's lines, and only the field,
     * placed at its width, can say how many it wraps them into
     * (ocg_field_line_count): count them, then paint and place once more at that
     * height. */
    {
        int counted = 0;
        for (int i = 0; i < n; i++)
            if (f[i].kind == OCG_FF_MULTILINE && ocg_field_form_edit()[i] && form_given(&f[i])[0]) {
                g_form_lines[i] = ocg_field_line_count(ocg_field_form_edit()[i], g_form_erect[i].right - g_form_erect[i].left - 18);
                counted = 1;
            }
        if (counted) {
            ocg_ui_invalidate();
            ocg_ui_paint_now();
            ocg_ui_layout_natives(owner);
        }
    }
    g_form_focus = -1; g_form_focus_btn = 0;
    /* The field a refusal named, when the form comes back for it to be put
     * right; else the first. Starting on the first sent the correction into
     * whichever field came first -- out of office's From instead of its
     * Back on -- and the form was refused again. */
    int first = -1;
    if (g_form_err_field >= 0 && g_form_err_field < n && ocg_field_form_edit()[g_form_err_field]) first = g_form_err_field;
    for (int i = 0; first < 0 && i < n; i++) if (ocg_field_form_edit()[i]) first = i;
    if (first >= 0) {
        ocg_field_show(ocg_field_form_edit()[first], 1);
        ocg_field_focus_set(ocg_field_form_edit()[first]);
        ocg_field_select_all(ocg_field_form_edit()[first]);
    }

    /* Synchronous, by a nested turn of the one loop: Tab, Esc and Enter are
     * answered where every key is (on_event), so the loop does not second-guess
     * them. */
    while (!g_form_done && !g_quit) ocg_ui_pump_once();

    for (int i = 0; i < n; i++)
        if (ocg_field_form_edit()[i]) { ocg_field_show(ocg_field_form_edit()[i], 0); ocg_field_form_edit()[i] = NULL; }
    g_form_sel_field = -1;
    g_form_err_field = -1;                 /* the next form starts with nothing wrong */
    g_form_f = NULL; g_form_n = 0;
    memset(g_form_longer, 0, sizeof g_form_longer);
    g_form_side.on = 0;
    g_form_side.up_btn = g_form_side.rm_btn = ocg_draw_rf(0, 0, 0, 0);
    ocg_modal_form_suggest_arm(-1, NULL);
    ocg_field_focus_set(NULL);
    ocg_ui_layout_natives(owner);
    ocg_ui_invalidate();
    return g_form_result;
}

/* This component's state, as the other components reach it. */
int  ocg_modal_quit(void) { return g_quit; }
void ocg_modal_quit_set(int on) { g_quit = on; }
void ocg_modal_form_err_field_set(int field) { g_form_err_field = field; }
float      ocg_modal_form_scroll(void) { return g_form_scroll; }
void       ocg_modal_form_scroll_set(float y) { g_form_scroll = y; }
float      ocg_modal_form_scroll_max(void) { return g_form_scroll_max; }
char      *ocg_modal_form_title(void) { return g_form_title; }
ocg_text_field *ocg_modal_form_f(void) { return g_form_f; }
int        ocg_modal_form_n(void) { return g_form_n; }
const ocg_rectf *ocg_modal_form_erect(void) { return g_form_erect; }
const ocg_form_hits *ocg_modal_form_hits(void) { return g_form_hits; }
ocg_form_side *ocg_modal_form_side(void) { return &g_form_side; }
void ocg_modal_form_on_pick_set(void (*fn)(int field, int val)) { g_form_on_pick = fn; }
void ocg_modal_form_picked(int field, int val) { if (g_form_on_pick) g_form_on_pick(field, val); }

void ocg_modal_form_suggest_arm(int field, const char *list) { g_form_suggest_field = field; g_form_suggest = list; }

void ocg_modal_form_suggest(int field, int k) {
    if (!g_form_f || field < 0 || field >= g_form_n || !ocg_field_form_edit()[field]) return;
    oca_channel_prefix sp[OCA_CHANNEL_PREFIX_MAX];
    if (field != g_form_suggest_field) return;
    int n = oca_channel_prefixes_parse(g_form_suggest, sp, OCA_CHANNEL_PREFIX_MAX);
    if (k < 0 || k >= n) return;
    const char *t = ocg_field_form_edit()[field]->buf;
    for (int j = 0; j < n; j++)
        if (!strncmp(t, sp[j].prefix, strlen(sp[j].prefix))) { t += strlen(sp[j].prefix); break; }
    char out[1024];
    snprintf(out, sizeof out, "%s%s", sp[k].prefix, t);
    ocg_field_set(ocg_field_form_edit()[field], out);
    ocg_field_focus_set(ocg_field_form_edit()[field]);
}
int         ocg_modal_form_focus(void) { return g_form_focus; }
int         ocg_modal_form_action_field(void) { return g_form_action_field; }
void        ocg_modal_form_action_field_set(int field) { g_form_action_field = field; }
void        ocg_modal_form_action_label_set(const char *label) { g_form_action_label = label; }
const char *ocg_modal_form_action_text(void) {
    const char *l = g_form_action_busy ? g_form_action_busy_label : g_form_action_label;
    return l ? l : "";
}
void        ocg_modal_form_action_busy_label_set(const char *label) { g_form_action_busy_label = label; }
int         ocg_modal_form_action_busy(void) { return g_form_action_busy; }
void        ocg_modal_form_action_busy_set(int busy) { g_form_action_busy = busy; }
ocg_rectf   ocg_modal_form_action_btn(void) { return g_form_action_btn; }
void ocg_modal_form_on_action_set(void (*fn)(int field)) { g_form_on_action = fn; }
int  ocg_modal_form_has_action(void) { return g_form_on_action != NULL; }
void ocg_modal_form_act(int field) { if (g_form_on_action) g_form_on_action(field); }
const ocg_rectf *ocg_modal_form_sel_box(void) { return g_form_sel_box; }
int   ocg_modal_form_sel_field(void) { return g_form_sel_field; }
void  ocg_modal_form_sel_field_set(int field) { g_form_sel_field = field; }
int   ocg_modal_form_sel_scroll(void) { return g_form_sel_scroll; }
void  ocg_modal_form_sel_scroll_set(int row) { g_form_sel_scroll = row; }
const ocg_form_sel_rows *ocg_modal_form_sel_rows(void) { return g_form_sel_rows; }
int   ocg_modal_n_form_sel_rows(void) { return g_n_form_sel_rows; }
int ocg_modal_n_form_hits(void) { return g_n_form_hits; }
void ocg_modal_off_cmd_set(int cmd) { g_off_cmd = cmd; }
ocg_rectf ocg_modal_close_btn(void) { return g_close_btn; }
void      ocg_modal_close_btn_set(ocg_rectf r) { g_close_btn = r; }
const ocg_modal_btn *ocg_modal_btns(void) { return g_btns; }
int  ocg_modal_n_modal_btns(void) { return g_n_modal_btns; }
void ocg_modal_n_modal_btns_set(int n) { g_n_modal_btns = n; }
int ocg_modal_primary_cmd(void) { return g_primary_cmd; }
int      ocg_modal_confirm_act(void) { return g_confirm_act; }
void     ocg_modal_confirm_act_set(int act) { g_confirm_act = act; }
uint64_t ocg_modal_confirm_id(void) { return g_confirm_id; }
void     ocg_modal_confirm_id_set(uint64_t id) { g_confirm_id = id; }
char    *ocg_modal_confirm_title(void) { return g_confirm_title; }
char    *ocg_modal_confirm_body(void) { return g_confirm_body; }
char    *ocg_modal_confirm_ok(void) { return g_confirm_ok; }
ocg_rectf ocg_modal_card(void) { return g_card; }
void      ocg_modal_card_set(ocg_rectf r) { g_card = r; }
