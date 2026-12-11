/* The first-run tour (CLIENT.md, "Help"): three steps pointing at the sidebar,
 * the message box and the search field, each with Next and Skip. It shows once
 * the synced settings have arrived and `tour_done` is not among them; finishing
 * or skipping sets it, so it is not shown again on any device of this client
 * type. "Show the tour" in the Help menu shows it again. Under the test
 * harness it is off unless OPENCHIME_DEV_HARNESS_TOUR=on, so the flows that are
 * not about it never see it. */
#ifndef OCG_TOUR_H
#define OCG_TOUR_H

#include "ocg/draw.h"
#include "oca/model.h"

#define OCG_TOUR_STEPS   3
#define OCG_TOUR_SETTING "tour_done"

void ocg_tour_start(void);                       /* from its first step, whatever was set */
void ocg_tour_tick(const oca_model *m);          /* the first run's: starts it when due */
void ocg_tour_draw(ocg_gfx *rt, float W, float H);
int  ocg_tour_open(void);
int  ocg_tour_click(float x, float y);           /* 1 when the tour took it */
int  ocg_tour_key(int key);                      /* Escape skips, Enter goes on; 1 when taken */

#endif /* OCG_TOUR_H */
