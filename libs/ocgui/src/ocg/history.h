/* Navigation history: back and forward through what the window showed. */
#ifndef OCG_HISTORY_H
#define OCG_HISTORY_H

#include "ocg/ui.h"
#include "ocg/crash.h"
#include "ocg/draw.h"

/* Transcript message hit-boxes (context menu + text selection). bx/by = the body
 * layout's top-left; cw = its wrap width — enough to re-hit-test on mouse events.
 *
 * left/right are NOT decoration. A row used to be a y-band only, so every hit
 * test against it matched the whole width of the window: hovering the Activity
 * list, or the members pane, lit up whatever message happened to share that
 * line, and right-clicking there opened that message's menu. Exactly the defect
 * the members-pane fix landed, in a second place. A hit-box that stores one
 * axis will be asked about both. */
typedef struct { float top, bot, left, right, bx, by, cw; uint64_t mid; } ocg_msgrow;

/* Recent places (History, Ctrl+Shift+Y): up to `max` indexes into the place
 * history, newest first, each place once, not the current one. The menu of
 * them, opened at (x, y); and a row of it, OCG_HISTORY_CMD_BASE + its index,
 * gone to as Back would. */
#define OCG_HISTORY_CMD_BASE 2770
int  ocg_history_recent(int *idx, int max);
void ocg_history_recent_menu_open(float x, float y);
/* ...under the top bar's History button, which says where it is as it draws. */
void ocg_history_recent_menu_open_at_button(void);
void ocg_history_list_btn_x_set(float x);
void ocg_history_recent_menu_run(int cmd);
float  ocg_history_scroll(void);
void   ocg_history_scroll_set(float y);
float *ocg_history_scroll_ref(void);
#define OCG_HISTORY_MSGROWS_MAX 600
ocg_msgrow *ocg_history_msgrows(void);        /* OCG_HISTORY_MSGROWS_MAX of them, ocg_history_n_msgrows() set */
/* The transcript region those rows were laid out in, captured with them: a row's
 * rect is in the list's coordinates and may start above it or end below it.
 * `g_msglist_drawn` says the transcript was drawn THIS frame -- set by
 * draw_msglist, cleared each paint, the way g_caret_placed is. The rows outlive
 * the frame that made them, so without it a view that draws no transcript at all
 * published the last one's rows: elements at coordinates nothing painted, which
 * is precisely what the tree must not contain. */
ocg_rectf ocg_history_msglist_reg(void);
void      ocg_history_msglist_reg_set(ocg_rectf reg);
int  ocg_history_msglist_drawn(void);
void ocg_history_msglist_drawn_set(int drawn);
void ocg_history_msglist_cid_set(uint64_t cid);
int  ocg_history_n_msgrows(void);
void ocg_history_n_msgrows_set(int n);
int *ocg_history_n_msgrows_ref(void);
/* jump-to-message. A search hit names a message, not just a channel, so
 * clicking one arms a jump: the transcript scrolls that message into view and
 * flashes it. The jump survives a few frames because the channel's history is
 * usually still in flight when the click lands — `g_jump_deadline` is what turns
 * "not loaded yet" into an honest failure instead of a silent no-op. */
uint64_t ocg_history_jump_mid(void);
void     ocg_history_jump_mid_set(uint64_t mid);
/* The jump is going BACK to a place (navigation history): the message goes to
 * the top of the pane, where it was, and nothing flashes -- it is not news. */
int  ocg_history_jump_quiet(void);
void ocg_history_jump_quiet_set(int quiet);
uint64_t ocg_history_jump_fetched(void);
void     ocg_history_jump_fetched_set(uint64_t mid);
uint64_t ocg_history_jump_deadline(void);
void     ocg_history_jump_deadline_set(uint64_t at_ms);

void ocg_history_hist_track(void);
/* A jump to `mid` in `cid` (now selected): a place of its own, even in the
 * conversation already open. */
void ocg_history_hist_jump(uint64_t cid, uint64_t mid);
int ocg_history_hist_can(int d);
void ocg_history_hist_go(int d);
void ocg_history_hist_goto_seq(uint32_t seq);
/* A different workspace is a different history. */
void ocg_history_hist_reset(void);

#endif /* OCG_HISTORY_H */
