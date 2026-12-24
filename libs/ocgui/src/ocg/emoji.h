/* The emoji picker and the emoji search. */
#ifndef OCG_EMOJI_H
#define OCG_EMOJI_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/reactions.h"

#define OCG_EMOJI_HEADER_H    OCG_UIS(56.0f)

/* ---- search boxes ------------------------------------------------------------
 * Six of them -- find a conversation, search messages, files, people, Jump to
 * and emoji -- and each is a drawn ocg_field inside chrome drawn here. They are one
 * control: the same height, the same glyph in the same place, and the same text,
 * the UI face at the UI size (form_font()), so none is smaller or stranger than
 * the text around it. The box follows the text scale; the field's text goes in
 * ocg_field_search_text_box() of it. */
#define OCG_SEARCH_BOX_H OCG_UIS(30.0f)

/* Who the picked emoji is FOR. The mid alone could not say "the status
 * dialog's emoji slot", and the target also decides where the panel anchors
 * and whether it may float over a modal. */
enum { OCG_PICK_COMPOSER = 0, OCG_PICK_REACT, OCG_PICK_STATUS, OCG_PICK_QUICK };

typedef struct { ocg_rectf r; const char *emoji; } ocg_pick_cells;

/* The skin-tone swatches along the picker's header. Six, always in the same
 * order, so the one you want is in the same place every time. */
typedef struct { ocg_rectf r; int tone; } ocg_pick_tones;

/* Custom-emoji shortcodes in a body (REQ-072): where each one is, in BYTES,
 * and which image it names. Byte offsets are sdltext's native unit, so the
 * reserved box and the image drawn over it cannot disagree. Returns how many
 * there are, which may exceed `max`: the first `max` are written to `out`, as
 * oct_rt_scan does, so a NULL `out` counts them. */
typedef struct { size_t at, len; uint64_t aid; } ocg_emoji_run;

enum { OCG_ADM_STORAGE = 0, OCG_ADM_AUDIT, OCG_ADM_INVITES, OCG_ADM_GROUPS, OCG_ADM_ALERTS, OCG_ADM_EMOJI, OCG_ADM_USAGE, OCG_ADM_BLOCKS, OCG_ADM_PFIELDS,
       OCG_ADM_AGENTS, OCG_ADM_CONNECTIONS, OCG_ADM_WEBHOOKS, OCG_ADM_MEMBERS, OCG_ADM_LINKIFIERS, OCG_ADM_EMAIL, OCG_ADM_APPS, OCG_ADM_COUNT };

int  ocg_emoji_adm_tab(void);
void ocg_emoji_adm_tab_set(int tab);
/* At scale 1; recomputed by composer_remeasure(), which scale_apply() now calls
 * — a static initialiser cannot hold a runtime expression. */
float ocg_emoji_composer_h(void);
void  ocg_emoji_composer_h_set(float h);
int   ocg_emoji_pick_hover(void);
void  ocg_emoji_pick_hover_set(int cell);
ocg_rectf ocg_emoji_pick_manage(void);
const char *ocg_emoji_q(void);
/* The row the keyboard is on, -1 before any key, and the list it moves in; as
 * the Workspaces dialog's, `reveal` asks the next paint to scroll it into view. */
int  ocg_emoji_focus(void);
void ocg_emoji_focus_set(int row);
int  ocg_emoji_reveal(void);
void ocg_emoji_reveal_set(int on);
ocg_rectf ocg_emoji_search_box(void);
void      ocg_emoji_search_box_set(ocg_rectf box);
uint64_t ocg_emoji_pick_mid(void);
void     ocg_emoji_pick_mid_set(uint64_t mid);
int      ocg_emoji_pick_target(void);
void     ocg_emoji_pick_target_set(int target);
int      ocg_emoji_pick_quick_slot(void);
void     ocg_emoji_pick_quick_slot_set(int slot);
float    ocg_emoji_pick_scroll(void);
void     ocg_emoji_pick_scroll_set(float y);
ocg_rectf ocg_emoji_pick_panel(void);
const ocg_pick_cells *ocg_emoji_pick_cells(void);  /* ocg_emoji_n_pick_cells() of them */
int      ocg_emoji_n_pick_cells(void);
const ocg_pick_tones *ocg_emoji_pick_tones(void);  /* ocg_emoji_n_pick_tones() of them */
int      ocg_emoji_n_pick_tones(void);

/* Admin > Custom emoji's search box, on the same rules: its own view and tab. */
void ocg_emoji_layout_emoji_find(ocg_window *hwnd);
void ocg_emoji_efind_changed(ocg_field *f);
/* Esc gives the keyboard back to the pane; Down, Enter and Tab take it on to the
 * rows, where ocg_admin_emoji_admin_key has it. */
int ocg_emoji_efind_key(ocg_field *f, int key, int ctrl, int shift);
/* The emoji picker: a search box over a category-sectioned grid. Anchored above
 * the composer like the autocomplete popover, so both "insert an emoji" paths
 * appear in the same place. */
void ocg_emoji_draw_emoji_picker(ocg_gfx *rt, float x0, float w, float h);
/* The emoji this person picks (REQ-265), for the picker's "Frequently used":
 * per account and workspace, in the GUI's synced bucket under its own key, as
 * status.recents is. Its value is read from the model when the picker opens,
 * and only when it differs from the one last read, so a pick saved since --
 * which the model may not have heard back yet -- is not undone by it. */
void ocg_emoji_usage_load(const oca_model *m);
/* A pick noted: a catalogue emoji by its base shortcode (a toned pick as its
 * base, ocg_reactions_quick_name_for), a workspace one as ":name:". Saved only once the
 * account's settings have arrived (settings_synced): noted before then, it
 * would be written over the stored usage the snapshot is about to bring. */
void ocg_emoji_usage_note(const char *emoji);
/* The status dialog's variant: same picker, anchored to the emoji button and
 * allowed to float over the card that opened it (the time-picker pattern). */
void ocg_emoji_picker_open_status(ocg_window *hwnd, ocg_rectf anchor);
/* A quick-reaction slot's variant: the same floating picker, over Preferences. */
void ocg_emoji_picker_open_quick(ocg_window *hwnd, int slot, ocg_rectf anchor);
/* The picker FLOATS over a modal card, anchored to the control that opened it,
 * when a modal owns it: the status dialog's emoji button, or a quick-reaction
 * slot in Preferences. Every place that treats the picker as the card's
 * companion rather than the composer's asks this, so a new modal owner is one
 * line here rather than a hunt for every comparison. */
int ocg_emoji_picker_floats(void);
int ocg_emoji_runs(const char *utf8, ocg_emoji_run *out, int max);

#endif /* OCG_EMOJI_H */
