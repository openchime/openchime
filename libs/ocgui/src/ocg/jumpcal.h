/* Jump to date: the calendar card and landing on the day. */
#ifndef OCG_JUMPCAL_H
#define OCG_JUMPCAL_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/summary.h"
#include "ocg/feedback.h"

/* ---- Jump to date: the day, on a calendar ------------------------------------
 *
 * "A date..." in the jump menu: a ocg_field that takes a typed date and one month
 * to pick from, with the arrows to page it. Days after today are faint and take
 * no click: nothing has been said on them yet. The day opens at the reader's
 * local midnight; Jump stays grey until a day is picked or typed. Opened over
 * a thread, the thread stays open under it and the jump is in its replies. */
uint64_t  ocg_jumpcal_jc_cid(void);
/* ---- Jump to date: the day, on a calendar ------------------------------------
 *
 * "A date..." in the jump menu: a ocg_field that takes a typed date and one month
 * to pick from, with the arrows to page it. Days after today are faint and take
 * no click: nothing has been said on them yet. The day opens at the reader's
 * local midnight; Jump stays grey until a day is picked or typed. Opened over
 * a thread, the thread stays open under it and the jump is in its replies. */
uint64_t  ocg_jumpcal_jc_parent(void);
int       ocg_jumpcal_jc_y(void);
int       ocg_jumpcal_jc_m(void);
int       ocg_jumpcal_jc_d(void);
ocg_field *ocg_jumpcal_jc_edit(void);
ocg_rectf  ocg_jumpcal_jc_erect(void);
ocg_rectf  ocg_jumpcal_jc_prev(void);
ocg_rectf  ocg_jumpcal_jc_next(void);
const ocg_calday *ocg_jumpcal_jc_days(void);     /* ocg_jumpcal_n_jc_days() of them */
int       ocg_jumpcal_n_jc_days(void);
const char *ocg_jumpcal_jc_err(void);
void        ocg_jumpcal_jc_err_set(const char *err);
/* The reply the thread pane is to scroll to and flash, once it is drawn there;
 * given up at the deadline when the thread never shows it. */
uint64_t  ocg_jumpcal_thr_jump_deadline(void);

/* Jump to a date: the four common ones as single choices, and any date on a
 * calendar. Run through the channel menu (41..45), as it is about one
 * conversation; `parent` is the thread in it to search, 0 for the main scroll. */
void ocg_jumpcal_jump_menu_open(ocg_window *hwnd, uint64_t cid, uint64_t parent, float x, float y);
/* Ask where `day_ms` falls in conversation `cid`, or in its thread `parent`
 * (0 for the main scroll); the tick opens the answer. */
void ocg_jumpcal_date_jump(uint64_t cid, uint64_t parent, uint64_t day_ms);
/* The daemon has answered a jump to a date: open the conversation at that
 * message, as a permalink does, or scroll the open thread to that reply, and
 * say so when it is not on the day asked. */
void ocg_jumpcal_date_jump_land(ocg_window *hwnd, const oca_model *m);
void ocg_jumpcal_open(ocg_window *hwnd, uint64_t cid, uint64_t parent);
float ocg_jumpcal_body_h(void);
void ocg_jumpcal_draw_jumpcal(ocg_gfx *rt, ocg_rectf body);
/* A click on the card. Returns 1 for any click inside it. */
int ocg_jumpcal_click(ocg_window *hwnd, int x, int y);

#endif /* OCG_JUMPCAL_H */
