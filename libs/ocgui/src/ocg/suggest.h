/* "Organise your sidebar?" (CLIENT.md, "The sidebar's suggestions"): for a
 * person with no sections of their own, a card at the sidebar's foot with the
 * sections the daemon sees their channels could have, each ticked or not.
 * Create makes the ticked ones; Not now puts the card away for good, in the
 * client setting OCG_SUGGEST_KEY, so on every device. Nothing is ever moved
 * without being asked: a channel joined later stays where it is. */
#ifndef OCG_SUGGEST_H
#define OCG_SUGGEST_H

#include "ocg/ui.h"
#include "ocg/draw.h"

#define OCG_SUGGEST_KEY "sb.suggest_dismissed"

/* Once a tick: asked for once each sign-in, when the card could show. */
void  ocg_suggest_tick(const oca_model *m);
/* Its height, 0 when it is not shown. */
float ocg_suggest_h(const oca_model *m);
void  ocg_suggest_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf r);
/* A press on one of its boxes or buttons: 1 when it was its. */
int   ocg_suggest_click(float x, float y);

#endif /* OCG_SUGGEST_H */
