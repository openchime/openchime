/* The workspace checklist (CLIENT.md, "Getting started"): for an owner or an
 * admin, at the foot of the sidebar, five steps that tick themselves from what
 * the client knows -- a channel of their own, someone invited, a message
 * posted, a profile picture, notifications on on this device -- with how many
 * are done. Ticks stick once seen, kept in the workspace's client setting
 * OCG_CHECKLIST_KEY; the checklist can be put away for good, kept in
 * OCG_CHECKLIST_DONE_KEY: so every device agrees. It goes when all five are
 * done. */
#ifndef OCG_CHECKLIST_H
#define OCG_CHECKLIST_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "oca/onboarding.h"

#define OCG_CHECKLIST_KEY      "ws_checklist"
#define OCG_CHECKLIST_DONE_KEY "ws_checklist_done"
#define OCG_CHECKLIST_STEPS OCA_SETUP_STEPS

/* Its height, 0 when it is not shown. */
float ocg_checklist_h(const oca_model *m);
/* Draw it in `r`, and keep what it has seen ticked. */
void  ocg_checklist_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf r);
/* A press: its close (put it away for good). 1 when it was its. */
int   ocg_checklist_click(float x, float y);

#endif /* OCG_CHECKLIST_H */
