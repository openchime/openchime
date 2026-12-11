/* The command palette: switching, searching and picking a conversation, and
 * forwarding or moving a message to it. */
#ifndef OCG_PALETTE_H
#define OCG_PALETTE_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/workspaces.h"

/* The palette's "Go to" entries, one per rail view but Home (ocg_dispatch_view_go). */
enum { OCG_GOTO_CMD_DMS = 2730, OCG_GOTO_CMD_ACTIVITY, OCG_GOTO_CMD_FILES, OCG_GOTO_CMD_LATER, OCG_GOTO_CMD_ADMIN };

/* A palette hit is either a menu command or a channel to select, never both. */
typedef struct { ocg_rectf r; int cmd; uint64_t cid; } ocg_pal_rows;

/* Forwarding (REQ-057): the message chosen in the kebab, waiting for a
 * destination. The palette picks the destination — it already lists every
 * conversation, so a forward needs no new picker. */
uint64_t ocg_palette_fwd_mid(void);
void     ocg_palette_fwd_mid_set(uint64_t mid);
/* Forwarding (REQ-057): the message chosen in the kebab, waiting for a
 * destination. The palette picks the destination — it already lists every
 * conversation, so a forward needs no new picker. */
void     ocg_palette_fwd_cid_set(uint64_t cid);
/* Moving (REQ-053) the same way: the message and where it is, waiting for the
 * palette's choice, then the choice while the narrowing confirmation asks. */
uint64_t ocg_palette_move_mid(void);
void     ocg_palette_move_mid_set(uint64_t mid);
void     ocg_palette_move_cid_set(uint64_t cid);
/* Moving (REQ-053) the same way: the message and where it is, waiting for the
 * palette's choice, then the choice while the narrowing confirmation asks. */
uint64_t ocg_palette_move_to(void);
int      ocg_palette_pal_accepting(void);
/* Command palette. Every action on the rail and in the menus is
 * mouse-only today; this is the same catalogue reached by keyboard, plus
 * channel and DM quick-switch so Ctrl+K also answers "take me to X". */
void ocg_palette_pal_sel_set(int row);
ocg_rectf ocg_palette_pal_panel(void);
const ocg_pal_rows *ocg_palette_pal_rows(void);   /* ocg_palette_n_pal_rows() of them */
int  ocg_palette_n_pal_rows(void);

/* The move's destination is chosen (REQ-053). A move into a private channel
 * can put the message in front of fewer people than read it now, so that is
 * said, in words, before anything is sent; into a public one it simply goes. */
void ocg_palette_move_send(uint64_t mid, uint64_t to);
/* Each tick: says "Moved to #x." once the server has moved the message asked for. */
void ocg_palette_move_tick(const oca_model *m);
void ocg_palette_open(ocg_window *hwnd);
/* The palette as the list of help articles (help.h): its search over their
 * titles and texts; choosing one opens it. */
void ocg_palette_open_help(ocg_window *hwnd);
/* Run the highlighted row. Closing FIRST matters: several commands open a modal
 * form, and the palette must not still be on screen behind it. */
void ocg_palette_accept(ocg_window *hwnd);
void ocg_palette_draw_palette(ocg_gfx *rt, const oca_model *m, float W, float H);
/* The palette's keys: Esc closes, Enter runs the row, the arrows move. */
int ocg_palette_pal_key(ocg_field *f, int key, int ctrl, int shift);
void ocg_palette_pal_changed(ocg_field *f);

#endif /* OCG_PALETTE_H */
