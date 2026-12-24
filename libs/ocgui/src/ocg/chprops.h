/* Channel properties: one dialog for a channel's details and settings. */
#ifndef OCG_CHPROPS_H
#define OCG_CHPROPS_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "ocg/field.h"

/* Its tabs, in order. */
enum { OCG_CHP_ABOUT = 0, OCG_CHP_MEMBERS, OCG_CHP_INTEGRATIONS, OCG_CHP_SETTINGS, OCG_CHP_TABS };
/* Its footer's Copy: the channel's id, to the clipboard. */
enum { OCG_CHP_CMD_COPY = 2741 };

/* Open it on channel `cid` at `tab`, over whatever is open; a DM opens none. */
void     ocg_chprops_open(ocg_window *hwnd, uint64_t cid, int tab);
uint64_t ocg_chprops_cid(void);
int      ocg_chprops_tab(void);
/* Its title and subtitle (the channel's id) for the frame. */
const char *ocg_chprops_title(void);
const char *ocg_chprops_subtitle(void);
/* The body, inside the frame; a press in it; a key (Left and Right change the
 * tab while no field takes them). 1 when taken. */
void ocg_chprops_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf body);
int  ocg_chprops_click(ocg_window *hwnd, float x, float y);
int  ocg_chprops_key(ocg_window *hwnd, int key);
/* The Members tab's search box: its field, and where it was last drawn. */
ocg_field *ocg_chprops_q(void);
ocg_rectf  ocg_chprops_qbox(void);
/* Closed: its field hidden, its state let go. */
void ocg_chprops_closed(void);

#endif /* OCG_CHPROPS_H */
