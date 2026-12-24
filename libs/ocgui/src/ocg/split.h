/* Split view: a second conversation beside the main one, with its own
 * header, transcript and message box (CLIENT.md, "Split view"). It takes the
 * right-hand part of the conversation column, OCG_SPLIT_FRAC_DEFAULT of it
 * by default and between OCG_SPLIT_FRAC_MIN and OCG_SPLIT_FRAC_MAX by its
 * divider, and only where the window is at least OCG_SPLIT_MIN_W wide.
 * Opening a thread, from either pane, closes it; closing the thread does not
 * open it again. */
#ifndef OCG_SPLIT_H
#define OCG_SPLIT_H

#include "ocg/ui.h"
#include "ocg/draw.h"

#define OCG_SPLIT_MIN_W        1100.0f   /* points, the window's width */
#define OCG_SPLIT_FRAC_DEFAULT 0.40f
#define OCG_SPLIT_FRAC_MIN     0.30f
#define OCG_SPLIT_FRAC_MAX     0.60f

/* The conversation in the split pane, 0 for none. */
uint64_t ocg_split_channel(void);
/* Open `ch` in the split pane: refused, with a word why, when the window is
 * narrower than OCG_SPLIT_MIN_W. A thread open in the main pane is closed. */
void ocg_split_open(ocg_window *hwnd, uint64_t ch);
void ocg_split_close(void);
/* Where the split pane begins, for a conversation column from `left` to
 * `right`; `right` when there is no split. */
float ocg_split_left(float left, float right);
/* Draw it in `reg` (from the divider to the column's right edge, from under
 * the header to the window's bottom). Marks its conversation read as the
 * main pane does. */
void ocg_split_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* A press at (x, y): the Close button, the divider (a drag begins), or the
 * message box (it takes the keyboard). 1 when it was the split pane's. */
int  ocg_split_press(float x, float y);
/* The pointer moved with the button held: the divider follows, within its
 * bounds, the column being `left` to `right`. 1 while dragging. */
int  ocg_split_drag(float x, float left, float right);
int  ocg_split_release(void);
/* Is (x, y) over the split pane's transcript? Its wheel scrolls that. */
int  ocg_split_over(float x, float y);
void ocg_split_scroll(float dy);
/* Its message box has the keyboard; give it the keyboard (F6 moves between
 * the two panes' boxes). */
int  ocg_split_focused(void);
void ocg_split_focus(void);
/* The message box, set up once at start (ocg_dispatch_fields_create). */
void ocg_split_fields_create(void);

#endif /* OCG_SPLIT_H */
