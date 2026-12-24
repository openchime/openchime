/* Interactions with an app's blocks (docs/details/APPS.md §7.2): what a click
 * on a button, a menu, a picker or an input in a message does; an app's modal
 * and its Home tab, shown in the right-hand pane with the blocks drawn, and
 * submitted or closed from there. */
#ifndef OCG_APPVIEWS_H
#define OCG_APPVIEWS_H

#include <stdint.h>

#include "oca/model.h"
#include "ocg/draw.h"
#include "ocg/ui.h"

/* A view's blocks are owned, in the blocks' hits and values, by its id with
 * this bit: never a message's. */
#define OCG_AV_OWNER(id) ((uint64_t)(id) | (1ull << 63))

/* Each frame: a modal the daemon opened shows the pane; the last one closed
 * hides it. */
void ocg_appviews_watch(const oca_model *m);
/* App `bot`'s Home tab, asked for and shown in the pane. */
void ocg_appviews_home_open(uint64_t bot);
/* The pane's title, and its body into `reg`. */
const char *ocg_appviews_title(const oca_model *m);
void ocg_appviews_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* A click: on a block of a message or of the pane's view, or on the pane's
 * Submit or Cancel. 1 when it was one. */
int ocg_appviews_click(ocg_window *hwnd, float x, float y);
/* Block hit `i` (ocg_blocks_hits) pressed, as a click or from the
 * accessibility tree. */
void ocg_appviews_press(ocg_window *hwnd, int i);
/* The element's confirmation answered yes (OCG_CONF_APP_ACTION). */
void ocg_appviews_confirmed(void);
/* Each tick: an external select's options, come from its app, to choose
 * from; or why there are none, said. */
void ocg_appviews_tick(ocg_window *hwnd);
/* Esc in the pane: the modal closed, as Cancel. 1 when it was. */
int ocg_appviews_escape(void);

#endif
