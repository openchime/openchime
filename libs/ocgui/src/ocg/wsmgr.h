/* The workspace manager: the list of workspaces and what can be done to each. */
#ifndef OCG_WSMGR_H
#define OCG_WSMGR_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/workspaces.h"

typedef struct { ocg_rectf r; int row, act; } ocg_wsmgr_hit;

enum { OCG_WSM_GO = 0, OCG_WSM_SIGNOUT, OCG_WSM_FORGET, OCG_WSM_PICK };

ocg_rectf ocg_wsmgr_wsm_qbox(void);
const char *ocg_wsmgr_confirm_ws(void);
const ocg_wsmgr_hit *ocg_wsmgr_hits(void);      /* ocg_wsmgr_n_wsmgr_hits() of them */
int ocg_wsmgr_n_wsmgr_hits(void);
/* The list scrolls (shared overlay offset, OCG_OVL_WSMGR), so a hit-box can sit under
 * the footer or above the header: a click counts only inside this rect. */
ocg_rectf ocg_wsmgr_list(void);
/* The row the keyboard is on, -1 before any key. `reveal` asks the next paint to
 * scroll it into view -- the geometry only exists there. */
void ocg_wsmgr_focus_set(int row);

/* One row's button, pressed -- by a click or by an invoke through the tree. */
void ocg_wsmgr_act(ocg_window *hwnd, int row, int act);
/* The Workspaces dialog's keys: the arrows, Page Up/Down, Home and End move a row
 * focus that the paint keeps in view, Enter opens that row's workspace (or signs
 * in to it), and Delete asks to remove it. With no row chosen, Enter and Esc stay
 * the frame's. Returns 1 when the key was the list's. Rows are the filtered,
 * ordered view (wsmgr_view). */
int ocg_wsmgr_key(ocg_window *hwnd, int vk);
/* The filter box's keys. Typing filters; Up, Down, Page Up and Page Down move
 * through the rows without leaving the box; Enter opens the row chosen, or the
 * first that matches once something is typed; Delete at the end of the text,
 * where it would delete nothing, removes the row chosen. Esc is the frame's. */
int ocg_wsmgr_wsm_q_key(ocg_field *f, int key, int ctrl, int shift);
/* A new filter is a new list: from its top, with no row chosen. */
/* Typing in the Workspaces dialog filters, wherever the keyboard was in it: a
 * key typed with no ocg_field focused (after a click on a row) goes to the box. */
void ocg_wsmgr_wsm_claim_text(void);
void ocg_wsmgr_wsm_q_changed(ocg_field *f);
void ocg_wsmgr_draw_wsmgr(ocg_gfx *rt, ocg_rectf reg);

#endif /* OCG_WSMGR_H */
