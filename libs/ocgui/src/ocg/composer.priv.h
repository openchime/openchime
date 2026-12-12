/* What the parts of composer share and nothing else uses (STRUCTURE.md §4). */
#ifndef OCG_COMPOSER_PRIV_H
#define OCG_COMPOSER_PRIV_H

#include "ocg/composer.h"

#define OCG_COMPOSER_PAD    OCG_UIS(12.0f)    /* box inner */

/* ONE measure for every icon button in the box, the formatting row's and the
 * action row's alike, so the two rows read as one control: the same plate, the
 * same icon, the same pitch, starting where the icon lines up with the text's
 * left edge. They were built to two measures (24 and 34, inset 8 and 12), and the
 * icons of one row neither lined up with nor matched the other's. */
#define OCG_COMPOSER_BTN    OCG_UIS(28.0f)    /* the square buttons, both rows */

#define OCG_COMPOSER_PITCH  (OCG_COMPOSER_BTN + OCG_UIS(2.0f))

/* The formatting row: Slack puts it at the TOP of the input, above the text,
 * and so do we — the bottom row already holds attach/emoji/mention/send, and a
 * second row of small buttons beside them would read as one undifferentiated
 * strip of chrome instead of two jobs. */
#define OCG_COMPOSER_TB     OCG_UIS(32.0f)    /* the formatting toolbar row */

/* The action row lives BELOW the text, which is Slack's shape and the reason the
 * text can be the full width of the box: buttons beside the ocg_field took a third of
 * a narrow window away from the thing you are actually typing into, and made the
 * ocg_field one line tall whatever the box did. */
#define OCG_COMPOSER_ACTIONS OCG_UIS(38.0f)

/* Between the text and the action row. It was zero — the ocg_field grew DOWN from the
 * top of the box and the icons were anchored UP from the bottom, and the two
 * expressions met at exactly the same coordinate. That is not a layout, it is a
 * coincidence: any disagreement at all between ocg_emoji_composer_h() and the field's real
 * line height — a stale height, a font whose natural height exceeds the spacing we
 * ask for, a rounding step at a scale nobody tried — puts the text INSIDE the
 * icons, which is what it did. A real gap, plus the clamp in
 * ocg_composer_geom(), makes the collision impossible rather than unlikely. */
#define OCG_COMPOSER_GAP    OCG_UIS(6.0f)

/* The action row's gutter — the inset from the composer box's edges to the "+"
 * on the left and the send split-button on the right. It was a bare 6 at four
 * call sites while the text ocg_field above used OCG_COMPOSER_PAD (12), so the buttons
 * sat closer to the box edge than the text they belong to and the two ends
 * could drift apart independently. One name, one number, and the row now lines
 * up with the field: same inset, same edge. */
#define OCG_COMPOSER_GUTTER OCG_COMPOSER_PAD

extern uint64_t ocg_composer_preview_ch;
extern ocg_rectf ocg_composer_cmp_hint_anchor;
extern int   ocg_composer_cmp_hint_below;
extern ocv_rec_result ocg_composer_rec_res;
extern ocv_audio_device   ocg_composer_vm_mics[8];
extern int          ocg_composer_vm_nmics;
extern int          ocg_composer_vm_mic;
extern ocg_wch       ocg_composer_nm_saved[OCG_DRAFT_TEXT_MAX];
/* Out of office (REQ-122), said at the composer before sending: the other
 * person of the DM, or someone the text mentions, is away. Worked out again
 * when the text or the conversation changes, and each second, so the note
 * goes when the absence ends with nothing sent. Under any hint, which says
 * something more pressing. */
extern char     ocg_composer_ooo_note[420];
extern int      ocg_composer_ooo_note_dirty;

/* ...and it is only there in the rich editor. In plain text the
 * toolbar would be a row of buttons for markup you are already looking at, and
 * leaving its 30px behind would be a gap with nothing in it. The height is a
 * question rather than a constant because every consumer — the box, the field's
 * origin, the growth measurement — has to ask it and get the same answer. */
float ocg_composer_tb(void);
/* The formatting toolbar belongs to the rich editor. In plain text it would
 * offer buttons for markup already on screen, and the honest shape of that mode
 * is a plain box. */
int ocg_composer_toolbar_on(void);
/* How tall one line of the ocg_field actually is.
 *
 * COMPOSER_LINE is 20 and was used as the answer everywhere. It is not the
 * answer: ocg_draw_fonts_build gives body UNIFORM line spacing of 22 DIP times the
 * text scale, so the real line is 22 at rest and more when the user zooms — and
 * the constant stayed 20. A one-line composer therefore drew a 22 DIP line into
 * a 20 DIP box, which clipped the bottom of every line and, worse, made the
 * caret-visibility scroll below UNSATISFIABLE: no offset can put both edges of
 * a caret taller than its view inside that view, so the two branches took turns
 * and the whole line plus the caret oscillated by the difference, forever, at
 * the caret-blink repaint rate. Reported as "text jumping up and down" and
 * measured at 3.8 DIP with one zoom step applied.
 *
 * Asked of the FORMAT rather than a layout: the format is where the value is
 * set, and a layout's height depends on the box whose height we are computing. */
float ocg_composer_ed_line_h(void);
void ocg_composer_ed_intent_clear(void);
/* A body about to be sent that opens a spoiler and never closes it would show
 * what its writer meant to hide (MARKDOWN.md §1d): it is not sent, and the caret
 * goes to where the spoiler opens. Returns 1 when it refused `b`. */
int ocg_composer_ed_refuse_open_spoiler(const char *b);
/* Every mutation goes through here, so undo can never miss one. */
void ocg_composer_ed_begin_edit(void);
/* A character for `t`, which the slot now owns; 0 (and `t` freed) when every
 * slot is still in use. */
ocg_wch ocg_composer_ed_tab_new(oca_table *t);
int  ocg_composer_ed_caret_pos(void);
int ocg_composer_ed_get(ocg_wch *out, int cap);
/* How many WRAPPED lines the text occupies, so the box can grow with it. */
int ocg_composer_ed_lines(float w);
/* A table into the ocg_field at the caret as a card (MARKDOWN.md §6), on a line of
 * its own, the caret after it; one edit, so undo takes it back. The ocg_field owns
 * `t` either way. Returns 1 when it went in. */
int ocg_composer_ed_tab_insert(ocg_window *hwnd, oca_table *t);
void ocg_composer_pastechoice_close(void);
/* A printable character. Returns 1 when consumed. */
int ocg_composer_grp_pick_has_keys(void);
/* The index of the card for slot character `ch` in the buffer, or -1. */
int ocg_composer_ed_tab_index(ocg_wch ch);
/* The field's text, selection, caret, composition underline and placeholder.
 * `box` is the text area the composer chrome laid out. */
void ocg_composer_ed_draw(ocg_gfx *rt, ocg_rectf box);
int ocg_composer_dict_offered(void);
/* Free talk posts, so it is not offered where nothing may be posted (REQ-035). */
int ocg_composer_dict_free_offered(void);
void ocg_composer_vm_send(ocg_window *hwnd);
/* ---- the formatting toolbar --------------------------------------
 * Seven buttons, drawn rather than iconised. B / I / S are the letterforms
 * themselves — the style IS the icon, which is why every editor since the first
 * one has drawn them this way and why no icon set improves on it. The four
 * block forms are line work: at 24 px a stroked rectangle is crisper than a
 * glyph, and they are shapes rather than letters in every toolbar too. */
void ocg_composer_fmt_bar(ocg_gfx *rt, float x, float y, float w, float th, uint32_t c);
/* Where the icon goes inside a button: the glyph size, centred, shrinking with a
 * button that had to shrink. */
ocg_rectf ocg_composer_glyph(ocg_rectf b);
/* The first button's left edge: its icon starts where the text does. */
float ocg_composer_row_x(float bx0);
/* The action row's tooltip, if the pointer has rested on one of `first`..`last`. */
void ocg_composer_draw_act_tip(ocg_gfx *rt, int first, int last, float lim0, float lim1);
void ocg_composer_draw_fmt_toolbar(ocg_gfx *rt, float bx0, float by0, float bx1);
/* THE ONE SOURCE for the composer's inner geometry.
 *
 * ocg_composer_draw_composer and ocg_composer_layout_composer each derived the box, the ocg_field and the action
 * row from the same constants, separately — two copies of an arithmetic that has
 * to agree exactly, in two functions four thousand lines apart. They did agree,
 * right up until the field's real line height stopped matching the height the box
 * had been measured for, and then the text was drawn over the icons while the hit
 * rect said it was not. Neither copy was wrong on its own; having two of
 * them was.
 *
 * `field` is clamped to stop OCG_COMPOSER_GAP short of the action row whatever the
 * inputs say. If that leaves nothing, it comes back empty rather than inverted —
 * every consumer already handles empty, and none handles right < left.
 */
void ocg_composer_geom(float bx0, float bx1, float h,
                          ocg_rectf *box, ocg_rectf *field, float *act_y);
/* One voice-input button. Live, it is filled -- danger red for the microphone
 * held open, the accent for free talk -- and ringed while speech is heard, so the
 * open microphone is never a secret (REQ-296). */
void ocg_composer_dict_draw_btn(ocg_gfx *rt, ocg_rectf r, int icon, int live, uint32_t live_col);
/* "Tuesday, September 15 at 9:00 AM" — in the user's own time format. */
void ocg_composer_sch_describe(uint64_t at, char *out, size_t cap);
/* Say `note` at the question, as a note: what the broadcast check says while
 * the poll waits in its card (bc_say). */
void ocg_composer_pc_say(const char *note);
/* Whether the card, open or under the confirmation, still holds the new poll
 * whose question `q` the broadcast check held for conversation `cid`. */
int ocg_composer_pc_holds(uint64_t cid, const char *q);
/* The first person among the new message's chips who is out of office now,
 * for the composer's notice (REQ-122). */
const oca_member *ocg_composer_tgt_ooo_member(const oca_model *m, uint64_t now);
/* Returns 1 when the key was the picker's. Called before the composer sees it,
 * and only while the To: ocg_field has focus.
 *
 * The QUERY's keys come first and are the field's own (ocg_field_tf_key): caret movement,
 * selection, clipboard, and deleting in either direction. What the ocg_field declines
 * is the picker's — the list, the chips, and the two keys that leave. Nothing
 * falls past this function while the To: ocg_field has focus. */
int ocg_composer_tgt_key(ocg_window *hwnd, int vk, int ctrl, int shift);
int ocg_composer_tgt_char(ocg_wch ch);
/* Leave the pane the way you came in. The draft is flushed first -- the pane's
 * own draft, through ocg_composer_draft_flush's redirect -- so nothing typed is lost, and the
 * view returns to the conversation that was open. */
void ocg_composer_newmsg_close(ocg_window *hwnd);
/* The conversation the pane's recipients already are, which its send is
 * checked against (ocg_composer_bc_gate, REQ-221): a channel, or the DM with the one person
 * named. 0 for one the send makes -- a DM not opened yet, a group DM, an
 * encrypted DM -- which is checked once it exists, where the text goes into
 * it (OCG_BCS_OPENED). */
uint64_t ocg_composer_newmsg_target(uint64_t at);
int ocg_composer_ftray_waiting(void);
float ocg_composer_tray(void);
/* Add bytes held in memory -- an image pasted from the clipboard -- to the tray
 * of the open conversation, under `name`. Takes ownership of `data`. */
void ocg_composer_ftray_add_mem(ocg_window *hwnd, const char *name, uint8_t *data, size_t len);
/* Post the waiting files of the open conversation with `text` (may be empty),
 * into the thread when one is open. Returns 1 if it went. */
int ocg_composer_ftray_post(const char *text);
/* The tray's height in New message's box, 0 with no file in it; and the tray
 * drawn at the top of a box from bx0 to bx1. */
float ocg_composer_nm_tray(void);
void ocg_composer_ftray_draw(ocg_gfx *rt, float bx0, float by0, float bx1);
/* New message's files, from its Send until they are posted. Held for `cid`, or
 * 0 until the conversation is there; _opened once it is; _post then posts those
 * held for it with `text`, 1 if there were any (what cannot be posted waits in
 * that conversation's tray, its text with it). _back: those held for `held` wait in
 * conversation `to`'s tray again, 0 New message's. */
void ocg_composer_ftray_nm_hold(uint64_t cid);
int  ocg_composer_ftray_nm_post(uint64_t cid, const char *text);
/* Whether New message's send would open an encrypted DM. */
int ocg_composer_nm_e2e_on(void);
void ocg_composer_ooo_note_refresh(void);
void ocg_composer_hint_draw(ocg_gfx *rt);

#endif /* OCG_COMPOSER_PRIV_H */
