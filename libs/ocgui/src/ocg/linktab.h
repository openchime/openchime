/*
 * OpenChime GUI — a bookmark shown as a tab (REQ-397): a message's link shows
 * the message where it is, with its files and replies, as its thread does; one
 * this person cannot see, or in another workspace, has a card that says so, the
 * second with Open. A web address is never a tab.
 */

#ifndef OCG_LINKTAB_H
#define OCG_LINKTAB_H

#include "ocg/ui.h"
#include "ocg/draw.h"

/* The card, in `reg`; and a press on its Open, 1 when it was one. */
void ocg_linktab_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
int  ocg_linktab_click(ocg_window *hwnd, float x, float y);

#endif /* OCG_LINKTAB_H */
