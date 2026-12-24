/* The message menu: copy, edit, delete, reminders, download and export, and
 * the keyboard's route to it. */
#ifndef OCG_MESSAGEMENU_H
#define OCG_MESSAGEMENU_H

#include "ocg/ui.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/palette.h"
#include "ocg/reactions.h"
#include "ocg/reminders.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"
#include "ocg/transcript.h"

/* The message a Delete took away, for its toast's Undo: the daemon holds it a
 * short while and gives it back to whoever deleted it (REQ-052). */
typedef struct { uint64_t cid, mid; } ocg_undo_delete;

ocg_undo_delete *ocg_messagemenu_undo_delete(void);
/* REQ-287: who the "add them" confirmation would add, and where. Kept beside the
 * confirmation rather than read from the model when it runs, because the model
 * moves on — another send, another notice — and a confirmation must act on what
 * it asked about. */
const uint64_t *ocg_messagemenu_mention_add(void);     /* ocg_messagemenu_n_mention_add() of them */
int      ocg_messagemenu_n_mention_add(void);
uint64_t ocg_messagemenu_mention_cid(void);

/* Open a cut message: a folded one is unfolded on every device (and shown
 * whole here); a long one is shown whole in this view. */
void ocg_messagemenu_msg_open_cut(uint64_t mid, int kind);
void ocg_messagemenu_downloads_tick(const oca_model *m);
/* The message context menu. Built into the app's own floating menu — see
 * the MENU_* comment for why it stopped being a TrackPopupMenu.
 *
 * `cx`/`cy` are CLIENT DIPs, not screen pixels: the custom menu is drawn by us, in
 * our own coordinate space. The native version needed ClientToScreen; passing those
 * screen coordinates here would put the menu wherever the window happens to sit. */
/* Delete message `mid` in `chan` as its menu's Delete does: "Message deleted."
 * with Undo. The menu and Ctrl+Z in an empty message box share it. */
void ocg_messagemenu_delete(uint64_t chan, uint64_t mid);
void ocg_messagemenu_show_msg_menu(ocg_window *hwnd, const oca_model *m, uint64_t mid, float cx, float cy);
/* The thumbnail kebab's actions. `ocg_menu_target()` is the attachment id; the entry
 * is found again by id rather than held as a pointer, because the model can be
 * rebuilt between opening the menu and clicking it. */
void ocg_messagemenu_thumb_menu_run(ocg_window *hwnd, int cmd);
/* Run a message-menu command against ocg_menu_target(). Split from the builder because
 * the custom menu returns through the click router, not from a blocking call. */
void ocg_messagemenu_msg_menu_run(ocg_window *hwnd, int cmd);
/* A click on the quick-reaction row. Separate from ocg_messagemenu_msg_menu_run because the row's
 * cells are not menu commands — they are indices into the user's quick set. */
void ocg_messagemenu_msg_menu_react(int idx);
/* The pointer, spoken through SDL (SDL owns the cursor over the client
 * area): 0 arrow, 1 I-beam, 2 hand. Cursors are created once and set
 * only on change — SDL_SetCursor per mouse move would be free anyway, but the
 * intent reads better as an edge. */
void ocg_messagemenu_cursor_want(int kind);
/* The notice for a message that named people it could not reach (REQ-287),
 * with "and N more" when a group named more than the notice lists (REQ-308).
 * `update`: the total arrived after the notice opened, so an open notice's text
 * is brought up to it rather than a second one opened. */
void ocg_messagemenu_unresolved_notice(ocg_window *hwnd, const oca_model *m, int update);

#endif /* OCG_MESSAGEMENU_H */
