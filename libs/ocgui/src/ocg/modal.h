/* The modal frame and forms: the card, its buttons, form rows and fields, the
 * confirm dialog, and the month calendar both date cards draw. */
#ifndef OCG_MODAL_H
#define OCG_MODAL_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "ocg/field.h"

#define OCG_FORM_BOX_INSET 1.0f

#define OCG_FORM_SEL_VISIBLE 8               /* rows on screen; the rest scroll */

/* Modal content inset. One number, so no two modals disagree about their gutter.
 * Up here rather than beside the frame because the two-paned Preferences has to
 * undo it to bleed its category column to the card edge. */
#define OCG_MODAL_PAD    OCG_UIS(24.0f)

#define OCG_MODAL_MAX_BTNS 4

#define OCG_MODAL_NO_OFF (-1000)

#define OCG_MODAL_FOOT_H  OCG_UIS(60.0f)

#define OCG_SCH_CELL_W  OCG_UIS(40.0f)

#define OCG_SCH_CELL_H  OCG_UIS(34.0f)

/* OCG_FF_MULTILINE is OCG_FF_TEXT for PROSE: several lines, where Enter is a new line
 * rather than "submit" (Ctrl+Enter submits instead). A drawn `field` like every
 * other text ocg_field here (ocg_field_init with `multi` set), so it wraps and scrolls
 * in the box the form gives it. */
enum { OCG_FF_TEXT = 0, OCG_FF_PASSWORD, OCG_FF_CHECK, OCG_FF_CHOICE, OCG_FF_SELECT, OCG_FF_MULTILINE };

typedef struct {
    int         kind;
    const char *label;
    const char *hint;              /* OCG_FF_CHOICE: "a|b|c"; else an optional sub-label */
    /* Sized for the LONGEST thing any form edits: a channel description
     * (OCW_MAX_DESCRIPTION is 1000). It was 256, for a full topic (250) -- and at
     * 192 before that the dialog silently truncated the very value it was
     * editing. A buffer sized to the ocg_field it was written for is how that
     * happens again the next time a longer one is added. */
    char        value[1024];       /* in: initial; out: the result (OCG_FF_CHECK/CHOICE: "0".."n") */
} ocg_text_field;

/* Text field `field` of the next form edits `buf`, of `cap` bytes (OCG_FIELD_BUF
 * at most), in place of its `value`: a text that may be longer than that. */
void ocg_modal_form_longer(int field, char *buf, size_t cap);

/* Beginnings to suggest for text field `field`, "prefix:description,..." (a
 * channel's name prefixes), as chips under it while its text starts with none
 * of them; choosing one starts the text with it. Armed by the caller
 * immediately before ocg_modal_form_dialog, as the photo column is, and
 * disarmed by it on every way out. `list` is borrowed until then. */
void ocg_modal_form_suggest_arm(int field, const char *list);

/* A form hit whose `val` is at least this is a suggestion chip, the k-th. */
#define OCG_FORM_SUGGEST_BASE 1000
/* Field `field`'s text started with its k-th suggestion, any other it had
 * taken off; the keyboard in it. */
void ocg_modal_form_suggest(int field, int k);

/* One hit-box per clickable non-text control: a checkbox, or one chip of a choice. */
typedef struct { ocg_rectf r; int field, val; } ocg_form_hits;

/* An optional photo column beside the fields (REQ-240: identity includes the
 * picture). Armed by the caller immediately before ocg_modal_form_dialog, and disarmed by
 * ocg_modal_form_dialog on every way out, so it can never outlive the one form it was set
 * for. Its buttons dispatch ordinary commands and take effect at once — a photo
 * is uploaded and claimed as it is chosen, not held until OK. */
typedef struct { int on; uint64_t uid; int upload_cmd, remove_cmd; ocg_rectf up_btn, rm_btn; } ocg_form_side;

typedef struct { ocg_rectf r; int val; } ocg_form_sel_rows;

enum { OCG_WSM_CMD_REMOVE_ALL = 2703 };   /* the Workspaces footer's Remove all */

/* OCG_MB_DANGER is pushed to the far LEFT, away from a form's Save — a destructive
 * button beside the commit is a misclick waiting to happen. OCG_MB_DANGER_PRIMARY is for
 * a CONFIRMATION, where the destructive action *is* the affirmative: it sits in the
 * primary slot on the right, because putting Cancel there and "Revoke" on the far
 * left reads as though Cancel were the thing being asked for. */
enum { OCG_MB_NORMAL = 0, OCG_MB_PRIMARY, OCG_MB_DANGER, OCG_MB_DANGER_PRIMARY };

/* ---- the modal frame ------------------------------------------------------
 *
 * Every modal shares one frame, because before this they shared nothing: four
 * D2D cards each computing its own geometry, six middle-column panes borrowing the
 * modal header (and its "Esc to close" caption, which is not even a modal
 * concept), sixteen native GDI popups, and four MessageBoxes. Same product, five
 * dialog idioms.
 *
 * The frame owns the scrim, the card, the title bar with a real close button, the
 * footer rule and the button row. A caller draws only its content and never
 * decides where any of that goes.
 *
 * **Explicit commit, not live-apply.** A settings modal declares snapshot/restore,
 * and the frame copies the values on open so Cancel can put them back. This is the
 * whole reason to have a footer: with live-apply, "Cancel" either does nothing —
 * so why is it there — or has to undo changes nobody recorded. The previous
 * Preferences had no buttons at all and expected you to press Esc, which is the
 * dead end that started this.
 *
 * Not every modal is a form. Workspaces performs immediate, irreversible actions
 * (sign out, remove) and Shortcuts is read-only; both simply have no snapshot and
 * a single dismissing button. The frame supports both rather than pretending
 * everything is a settings sheet.
 */
enum { OCG_MODAL_SM = 0, OCG_MODAL_LG };

typedef struct { const char *label; uint8_t kind; int cmd; } ocg_mbtn;

typedef struct {
    const char *title;
    const char *subtitle;                  /* optional; NULL or "" for none */
    uint8_t     size;                       /* OCG_MODAL_SM | OCG_MODAL_LG */
    ocg_mbtn     buttons[OCG_MODAL_MAX_BTNS];    /* laid out right-to-left */
    int         n_buttons;
    void      (*snapshot)(void);            /* NULL when the modal is not a form */
    void      (*restore)(void);
    void      (*commit)(void);
    float       want_h;                     /* content-measured height in DIPs;
                                             * 0 = the size class's default. A
                                             * REQUEST, clamped to the window —
                                             * never a floor. */
} ocg_modal_spec;

typedef struct { ocg_rectf r; int cmd; uint8_t kind; char label[32]; } ocg_modal_btn;

/* A day a calendar card drew (ocg_modal_cal_month_draw): where, which, whether it can be picked. */
typedef struct { ocg_rectf r; int y, m, d, on; } ocg_calday;

/* ---- one month of a calendar, as both date cards draw it --------------------
 * Weekday initials, then the month's days in rows of seven, Sunday first.
 * `look` says of each day whether it can be picked and how it is marked: 2
 * chosen on its own, 3 the first day of a range, 4 its last, 1 inside it, 0
 * none of these. A range is one band through its rows, with a pill at each
 * end; today is ringed. Each day's cell goes into `out` (42 at most). */
typedef int (*ocg_calday_fn)(int y, int m, int d, int *on, void *ctx);

/* The main window and the keyboard's view of it. */
int  ocg_modal_quit(void);
void ocg_modal_quit_set(int on);
/* The ocg_field whose hint says what is wrong with its value: drawn in red, the
 * border with it, so the problem is shown where it is (REQ-263). -1: none.
 * Set by the caller asking again; form_dialog clears it as it returns. */
void ocg_modal_form_err_field_set(int field);
float      ocg_modal_form_scroll(void);
void       ocg_modal_form_scroll_set(float y);
float      ocg_modal_form_scroll_max(void);
char      *ocg_modal_form_title(void);
ocg_text_field *ocg_modal_form_f(void);                 /* ocg_modal_form_n() of them, the caller's */
int        ocg_modal_form_n(void);
const ocg_rectf *ocg_modal_form_erect(void);            /* one a field */
const ocg_form_hits *ocg_modal_form_hits(void);         /* ocg_modal_n_form_hits() of them */
ocg_form_side *ocg_modal_form_side(void);
/* Called when an OCG_FF_CHOICE or OCG_FF_SELECT ocg_field is set to option `val` by a click,
 * while a form is open. NULL for most forms; set around the one call that needs
 * it and cleared after. */
void ocg_modal_form_on_pick_set(void (*fn)(int field, int val));
void ocg_modal_form_picked(int field, int val);          /* tells whoever asked, if anyone did */
/* WHICH FIELD HAS THE KEYBOARD, when it is not a text field. A text ocg_field holds
 * the keyboard through g_focus; this form's checks, chips and selects are not
 * fields -- so Tab once walked straight past the time zone and the read-aloud
 * voice, and the only way to either was the mouse. This is the ring that
 * includes them: -1 when a text ocg_field has focus, otherwise the check, choice or
 * select's index (or its action button). */
int         ocg_modal_form_focus(void);
/* An ACTION beside one field: a button that does something with the value the
 * ocg_field currently holds, rather than on the way out of the form. The voice
 * picker needs one -- you choose a voice by hearing it, and hearing it is a
 * request to the daemon that takes a moment and can fail. The ocg_field owns the
 * label and the busy state so the button can say which it is in. */
int         ocg_modal_form_action_field(void);
void        ocg_modal_form_action_field_set(int field);
void        ocg_modal_form_action_label_set(const char *label);
const char *ocg_modal_form_action_text(void);          /* what the action's button reads now */
void        ocg_modal_form_action_busy_label_set(const char *label);
int         ocg_modal_form_action_busy(void);
void        ocg_modal_form_action_busy_set(int busy);
ocg_rectf   ocg_modal_form_action_btn(void);
void ocg_modal_form_on_action_set(void (*fn)(int field));
int  ocg_modal_form_has_action(void);
void ocg_modal_form_act(int field);                      /* runs the action, if there is one */
const ocg_rectf *ocg_modal_form_sel_box(void);          /* one a field */
int   ocg_modal_form_sel_field(void);
void  ocg_modal_form_sel_field_set(int field);
int   ocg_modal_form_sel_scroll(void);
void  ocg_modal_form_sel_scroll_set(int row);
const ocg_form_sel_rows *ocg_modal_form_sel_rows(void); /* ocg_modal_n_form_sel_rows() of them */
int   ocg_modal_n_form_sel_rows(void);
int ocg_modal_n_form_hits(void);
void ocg_modal_off_cmd_set(int cmd);
/* Frame-owned hit-boxes, valid after a paint. */
ocg_rectf ocg_modal_close_btn(void);
void      ocg_modal_close_btn_set(ocg_rectf r);
const ocg_modal_btn *ocg_modal_btns(void);              /* ocg_modal_n_modal_btns() of them */
int  ocg_modal_n_modal_btns(void);
void ocg_modal_n_modal_btns_set(int n);
int ocg_modal_primary_cmd(void);
int      ocg_modal_confirm_act(void);
void     ocg_modal_confirm_act_set(int act);
uint64_t ocg_modal_confirm_id(void);
void     ocg_modal_confirm_id_set(uint64_t id);
char    *ocg_modal_confirm_title(void);
#define OCG_MODAL_CONFIRM_BODY_CAP 2048
char    *ocg_modal_confirm_body(void);                  /* OCG_MODAL_CONFIRM_BODY_CAP bytes */
char    *ocg_modal_confirm_ok(void);
ocg_rectf ocg_modal_card(void);
void      ocg_modal_card_set(ocg_rectf r);

void ocg_modal_confirm_open(ocg_window *hwnd, int act, uint64_t id, const char *title,
                         const char *body, const char *ok_label);
/* One dialog button in rect `r`, of kind MB_*: the footer's, and any dialog's
 * own buttons that should read as the same control. */
void ocg_modal_button(ocg_gfx *rt, ocg_rectf r, const char *label, int kind);
/* Draw the frame and return the CONTENT rect, already inset. */
ocg_rectf ocg_modal_frame(ocg_gfx *rt, const ocg_modal_spec *s,
                               float W, float H);
float ocg_modal_form_rowh(const ocg_text_field *f, float w);
void ocg_modal_draw_form(ocg_gfx *rt, ocg_rectf body);
/* Close the form: collect on OK, leave the caller's values alone on Cancel. Both
 * paths go through ocg_ui_modal_finish so ✕, the scrim, Esc and the footer cannot end up
 * meaning three different things. */
void ocg_modal_form_collect(int save);
float ocg_modal_form_side_h(void);
void ocg_modal_draw_form_side(ocg_gfx *rt, const oca_model *m, ocg_rectf col);
/* How many rows of seven the month takes: five most months, six now and then, four once a decade. */
int ocg_modal_cal_rows(int yr, int mon);
void ocg_modal_cal_month_draw(ocg_gfx *rt, float cx, float y, int yr, int mon, const char *const ini[7],
                           ocg_calday_fn look, void *ctx, ocg_calday *out, int *n_out);
void ocg_modal_form_focus_step(ocg_window *owner, int dir);
/* The keys a drawn ocg_field answers once it has focus: change the value, open the
 * list, press the button. Returns 1 when the key was the form's. */
int ocg_modal_form_focus_key(ocg_window *hwnd, int vk);
int ocg_modal_form_dialog(ocg_window *owner, const char *title, ocg_text_field *f, int n);

#endif /* OCG_MODAL_H */
