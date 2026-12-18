/* The drawn text fields: one-line and multi-line fields, their selection,
 * caret, keys and drawing, and the search box. */
#ifndef OCG_FIELD_H
#define OCG_FIELD_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "ocw/scopes.h"   /* OCW_SCOPES_MAX: a token's form lists every scope */

/* ---- the drawn text fields ----------------------------------------------
 * Every box you type a line into -- the sidebar filter, search, the palette,
 * the emoji search, the sign-in fields, a form's fields -- is drawn here, with
 * sdltext for its measurement, exactly as the composer is (ARCH-98). They were
 * native EDIT children once; a child window composited over the scene punched
 * through every overlay drawn above it, and a native control is the one thing
 * a second platform cannot reuse. The chrome around a ocg_field (its box, border
 * and icon) stays with the view that draws it; the ocg_field draws its text,
 * selection and caret into the rect the view hands it. */
#define OCG_FIELD_BUF 8192   /* 2,000 characters of any script, for a snippet's text (REQ-226) */

#define OCG_PX(v)   ((int)((float)(v) * (float)ocg_ui_dpi() / 96.0f + 0.5f))   /* DIP -> device */

/* A scene y to device pixels in the window: the bar above it counted. */
#define OCG_PXY(v)      OCG_PX((float)(v) + ocg_ui_scene_dy())

/* And twenty more: a workspace's own profile fields (PROFILE_FIELDS), shown
 * on the same screen after the built-in seven; a form taller than its card
 * scrolls (ocg_modal_draw_form). */
/* A profile's form, or a token's: its two names and every scope. */
#define OCG_FORM_MAX_FIELDS (7 + (int)OCW_MAX_PROFILE_FIELDS > 2 + OCW_SCOPES_MAX ? \
                             7 + (int)OCW_MAX_PROFILE_FIELDS : 2 + OCW_SCOPES_MAX)

typedef struct { int32_t x, y; } ocg_ipoint;

typedef struct ocg_field {
    char   buf[OCG_FIELD_BUF];          /* UTF-8 */
    int    len, caret, anchor;      /* bytes; the selection is [min, max) */
    int    multi, password;
    int    visible, enabled;
    int    maxlen;                  /* bytes the text may grow to */
    ocg_rectf  box;                     /* the text rect it was last placed in (DIPs) */
    float  scroll;                  /* single-line: DIPs scrolled left; multi: scrolled up */
    const char *placeholder;
    int  (*key)(struct ocg_field *, int key, int ctrl, int shift);   /* the owner's keys; 1 = taken */
    void (*changed)(struct ocg_field *);
    struct ocg_fmtw *fmt;               /* NULL: the UI token */
    uint32_t ph_ink; int ph_ink_on; /* the placeholder's colour, when not OCG_COL_FAINT */
    char   comp[128]; int comp_len; /* an IME composition in progress */
    uint64_t blink;                 /* the caret's phase reference */
    int    dragging;
    int    lines;                   /* multi: wrapped lines at the last draw */
} ocg_field;

/* ---- a one-line text field ---------------------------------------------
 * The rich editor (ed_*) is a single global instance bound to the composer, so a
 * second ocg_field cannot borrow it; before this, the To: query was a bare char[] you
 * could only append to and byte-delete from the end. That is not a text field: no
 * caret, no insertion point, no selection, no clipboard, and one Backspace left a
 * half-finished UTF-8 sequence behind.
 *
 * Byte indices into UTF-8, stepped on character boundaries. Kept small and
 * self-contained so the palette and the find bar can adopt it next. */
typedef struct {
    char buf[80];
    int  len;       /* bytes, never inside a character */
    int  caret;     /* byte index of the insertion point */
    int  anchor;    /* the other end of the selection; == caret when there is none */
    ocg_wch pending;  /* a high surrogate waiting for its pair */
} ocg_tfield;

/* Who has the keyboard: a drawn field, or NULL for the window itself (the
 * composer, the menus, the shortcuts). What SetFocus/GetFocus did for the
 * native children, as one variable. */
ocg_field *ocg_field_focus(void);
ocg_field **ocg_field_form_edit(void);          /* OCG_FORM_MAX_FIELDS of them */
/* The composer is OURS now (ARCH-98): no RichEdit, no child window. The
 * declarations sit up here because the shell — drafts, the send button, the
 * autocomplete, the picker, F6 — talks to it from above its definition. */
int  ocg_field_ed_focus(void);
void ocg_field_ed_focus_set(int on);
ocg_field *ocg_field_wsm_q(void);
/* Channel properties' member search, a modal field as the filter box is. */
void ocg_field_chp_q_set(ocg_field *f);
void       ocg_field_wsm_q_set(ocg_field *f);
/* New call's subject and people search: clicked into, as any field is. */
void       ocg_field_cpick_set(ocg_field *subject, ocg_field *q);
ocg_field *ocg_field_wsu_edit(void);
void       ocg_field_wsu_edit_set(ocg_field *f);
void ocg_field_tgt_blink_set(uint64_t at_ms);
/* The caret's rect, in the coordinate space of `box`. */
/* g_caret_placed (declared above, with the paint pass that clears it): a caret
 * nobody placed this frame belongs to a ocg_field that is no longer on screen, and
 * ed_caret_kill forgets it -- otherwise it would stay wherever it was last put.
 * That is the bar once left sitting at the bottom of the Drafts pane. */
int    ocg_field_caret_owned(void);
void   ocg_field_caret_owned_set(int on);
ocg_ipoint *ocg_field_caret_at(void);
void   ocg_field_caret_h_set(int h);
ocg_field **ocg_field_sr_edit(void);            /* 2 of them */
ocg_field *ocg_field_pc_q(void);
void       ocg_field_pc_q_set(ocg_field *f);
ocg_field **ocg_field_pc_opt(void);             /* OCW_POLL_MAX_OPTIONS of them */
ocg_field *ocg_field_pc_time(void);
void       ocg_field_pc_time_set(ocg_field *f);
ocg_field  *ocg_field_te_field(void);
ocg_field *ocg_field_status_edit(void);
void       ocg_field_status_edit_set(ocg_field *f);
int  ocg_field_caret_placed(void);
void ocg_field_caret_placed_set(int on);
ocg_field *ocg_field_si_e_ws(void);
void       ocg_field_si_e_ws_set(ocg_field *f);
ocg_field *ocg_field_si_e_user(void);
void       ocg_field_si_e_user_set(ocg_field *f);
ocg_field *ocg_field_si_e_pass(void);
void       ocg_field_si_e_pass_set(ocg_field *f);
ocg_field *ocg_field_pal_edit(void);
void       ocg_field_pal_edit_set(ocg_field *f);
/* The time dropdown. Slack's is a scrolling list of half-hours, which the action
 * menus cannot be: they are a fixed panel capped at 28 items and 48 would neither
 * fit the array nor the screen. So this is its own small control — the same
 * widget Slack uses, not a different design.
 *
 * `field` is what is being edited: 0/1 the base window's start/end, else
 * 2 + day*2 + (0 start, 1 end). */
int         ocg_field_tp_field(void);
float       ocg_field_tp_scroll(void);
void        ocg_field_tp_scroll_set(float y);
ocg_rectf   ocg_field_tp_panel(void);
const ocg_rectf *ocg_field_tp_rows(void);       /* ocg_field_n_tp_rows() of them */
int         ocg_field_n_tp_rows(void);
ocg_field *ocg_field_find(void);
void       ocg_field_split_set(ocg_field *f);   /* the split pane's message box (split.h) */
void       ocg_field_find_set(ocg_field *f);
ocg_field *ocg_field_efind(void);
void       ocg_field_efind_set(ocg_field *f);
ocg_field *ocg_field_srch(void);
void       ocg_field_srch_set(ocg_field *f);
ocg_field **ocg_field_sf_date(void);            /* 3 of them */
ocg_field *ocg_field_pick_edit(void);
void       ocg_field_pick_edit_set(ocg_field *f);

/* Where a search box's text goes, inside the chrome ocg_field_search_box_draw() drew:
 * after the glyph, up to the right inset. */
ocg_rectf ocg_field_search_text_box(ocg_rectf box);
void ocg_field_search_box_draw(ocg_gfx *rt, ocg_rectf box, uint32_t ocg_draw_fill);
void ocg_field_tf_clear(ocg_tfield *t);
/* A word boundary for Ctrl+Left/Right and Ctrl+Backspace: runs of spaces, then a
 * run of non-spaces, which is what every other ocg_field on the platform does. */
int ocg_field_tf_word_left(const ocg_tfield *t, int i);
int ocg_field_tf_word_right(const ocg_tfield *t, int i);
/* One typed UTF-16 unit (SDL text input, split by ocg_ui_to_w). Surrogate pairs arrive
 * as two units and are joined here —
 * converting each half on its own dropped every astral character silently. */
int ocg_field_tf_char(ocg_tfield *t, ocg_wch ch);
/* The caret position for a click at `x`, measured against the same format the
 * ocg_field draws with, so the caret lands where the pointer is. */
int ocg_field_tf_hit(const ocg_tfield *t, ocg_fmtw *fmt, float x0, float x);
/* The field's own keys. Returns 1 when it took the key — the caller must not let
 * anything it declines reach another field. */
int ocg_field_tf_key(ocg_tfield *t, ocg_window *hwnd, int vk, int ctrl, int shift);
/* Selection behind, text, then the caret on top. `x0` is the text's left edge. */
void ocg_field_tf_draw(ocg_gfx *rt, const ocg_tfield *t, ocg_fmtw *fmt, ocg_rectf box, float x0,
                    uint32_t ink, int focused);
void ocg_field_init(ocg_field *f, const char *placeholder, int multi, int password);
void ocg_field_set(ocg_field *f, const char *utf8);
void ocg_field_select_all(ocg_field *f);
void ocg_field_show(ocg_field *f, int on);
int ocg_field_line_count(ocg_field *f, float w);
int ocg_field_key(ocg_field *f, int key, int ctrl, int shift);
int ocg_field_text_input(ocg_field *f, const char *utf8);
void ocg_field_editing(ocg_field *f, const char *utf8);
/* Text, selection, composition and caret inside `box`; the view drew the
 * chrome. The ocg_field remembers `box` for hit-testing. */
void ocg_field_draw(ocg_gfx *rt, ocg_field *f, ocg_rectf box, uint32_t ink);
/* The fields a pointer can reach this frame: the modal's own on top, then
 * the palette, then the shell's boxes -- and none of the shell's while a
 * modal covers the window. A press outside every ocg_field returns the keyboard
 * to the window, as clicking a native window did. */
int ocg_field_fields_mouse(int kind, float x, float y);
void ocg_field_focus_set(ocg_field *f);
/*
 * A self-drawn text ocg_field still has to give the platform a caret where it
 * draws one. The system caret is what screen readers and magnifiers track;
 * without it they cannot follow typing at all. caret_place tells the platform
 * twice over, with the same rect: oc_plat_text_input_area (where an IME puts
 * its candidates) and oc_plat_text_caret (the system caret, created and moved
 * but never shown -- the drawn caret is the one people see). The composer
 * comes through ed_caret_sync, every other drawn ocg_field through field_draw.
 * `ocg_field_caret_owned()`, `ocg_field_caret_at()` and the height (`ocg_field_caret_h_set`) are our own record of having
 * done so and where, so an unchanged caret is not re-sent.
 *
 * `area` is the caret in window pixels, as a ocg_field draws it. Placed this
 * frame, so the paint pass keeps it; re-sent only when it moved or changed
 * height. */
void ocg_field_caret_place(SDL_Rect area);
/* Move `delta` conversations through the sidebar as it is currently shown, so
 * the order matches what the eye sees — the section order, sort and filter all
 * apply. `unread_only` skips everything already read, which is the "next thing
 * that wants me" move rather than plain next.
 *
 * Reuses the same core helper the sidebar draws from; walking m->channels
 * directly would drift from the visible order the moment a sort changed. */
/* Show the main window AND take the keyboard.
 *
 * `ShowWindow` alone is not enough here, and the reason is specific rather than
 * superstitious: when the client auto-connects, the window is deliberately held
 * back until the saved geometry arrives (up to 1.5 s below), so it is shown LATE
 * — and Windows will not activate a window shown by a process that does not
 * already own the foreground. The window then sits visible but inactive,
 * `GetFocus()` returns NULL for our thread, and the composer's auto-focus — which
 * is gated on exactly that — never fires. Every keystroke is dropped until the
 * user clicks, which is what the idle-focus comment further down describes and
 * what this closes properly. */
void ocg_field_show_and_focus(ocg_window *hwnd);
/* every channel's notification level, editable in place. The prefs are
 * server-synced (REQ-130/131) and were reachable only one channel at a time from
 * a context menu, so there was no way to review them. */
/* One right-aligned All/Mentions/None chip group, registering its own hit-boxes.
 * Shared by the per-channel rows and the global default (cid 0) so the two cannot
 * drift apart in either look or behaviour. */

/* One time field: a bordered box with the time and a chevron, which is what a
 * dropdown looks like natively and what Slack's schedule uses. Returns its rect
 * so the caller can register the hit-box. */
ocg_rectf ocg_field_time_field(ocg_gfx *rt, float x, float y, const char *label);
/* The time dropdown: 48 half-hours, scrolling, clamped to the window. Slack's is
 * the same list; the app's action menus could not be it, being a fixed panel
 * capped at 28 items. */
void ocg_field_draw_time_picker(ocg_gfx *rt, float W, float H);
void ocg_field_time_picker_open(int field, float x, float y, uint16_t current);

#endif /* OCG_FIELD_H */
