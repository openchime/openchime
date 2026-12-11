/* An edited message's earlier versions (REQ-051), opened from its "(edited)". */
#ifndef OCG_VERSIONS_H
#define OCG_VERSIONS_H

#include "ocg/ui.h"
#include "ocg/draw.h"

/* Ask for `mid`'s versions and open the dialog; it fills in when they come. */
void ocg_versions_open(ocg_window *hwnd, uint64_t channel_id, uint64_t mid);
/* The dialog's body: newest first, each earlier version marked against the
 * one that replaced it. */
void ocg_versions_draw(ocg_gfx *rt, ocg_rectf body);

#endif
