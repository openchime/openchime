/* The header and tab strip, the banner, and the find bar. */
#ifndef OCG_HEADER_H
#define OCG_HEADER_H

#include "ocg/ui.h"
#include "ocg/admin.h"
#include "ocg/bars.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/history.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/msgtext.h"
#include "ocg/prefs.h"
#include "ocg/search.h"
#include "ocg/feedback.h"
#include "ocg/workspaces.h"

/* The window-wide bar above the rail, the sidebar and the view (ocg_ui_scene_dy()):
 * back and forward at its left, the one search ocg_field in its middle, help at
 * its right. With the rail it is one frame of one colour around the scene. */
#define OCG_TOPBAR_H    OCG_UIS(40.0f)

oca_chan_colors *ocg_header_colors(void);
ocg_rectf ocg_header_retry_btn(void);
/* The channel's name in its header, which opens Channel properties. */
ocg_rectf ocg_header_name_btn(void);
int  ocg_header_banner_on(void);
void ocg_header_banner_on_set(int on);
int  ocg_header_banner_action(void);
/* What the banner's button says ("" with none). */
const char *ocg_header_banner_label(void);
ocg_rectf ocg_header_top_clear(void);
/* Help, at the bar's right end: a menu of the keyboard shortcuts, what is new
 * and about, each the existing action. */
ocg_rectf ocg_header_top_help(void);
ocg_rectf ocg_header_dms_new_btn(void);
ocg_rectf ocg_header_unread_jump(void);
ocg_rectf ocg_header_members_btn(void);
/* Add people, beside the member count (REQ-031): opens the members pane with
 * the people picker. Not in DMs. */
ocg_rectf ocg_header_addppl_btn(void);
/* Back and forward (navigation history), at the header's left. */
ocg_rectf ocg_header_hist_back_btn(void);
/* Back and forward (navigation history), at the header's left. */
ocg_rectf ocg_header_hist_fwd_btn(void);
ocg_rectf ocg_header_hist_list_btn(void);       /* History: the recent places */
const ocg_rectf *ocg_header_tab_r(void);           /* OCG_TAB_COUNT of them */
/* The channel's bookmarks, beside the tabs, as Slack has them: a chip each
 * (`n` shown, each with its index into the channel's list), "+N" for the rest
 * that do not fit, and + for those who may add one. Zero rects when absent. */
typedef struct { ocg_rectf r; int ix; } ocg_bm_chip;
const ocg_bm_chip *ocg_header_bm_chips(int *n);
const ocg_bm_chip *ocg_header_link_tabs(int *n);   /* those shown as tabs */
ocg_rectf ocg_header_bm_more(void);
ocg_rectf ocg_header_bm_add(void);
/* Whether this person may change the channel's bookmarks: an admin or an
 * owner, or one of its managers. */
int ocg_header_bm_may_edit(const oca_model *m, const oca_channel *c);
ocg_rectf ocg_header_memchip(void);
void      ocg_header_memchip_set(ocg_rectf r);
/* Talking mode (REQ-291, ARCH-111): the header toggle, and what is being read
 * aloud right now. The player BORROWS the bytes, so they are held here for as
 * long as it runs and freed with it. */
ocg_rectf ocg_header_listen_btn(void);
void      ocg_header_listen_btn_set(ocg_rectf r);
ocg_rectf ocg_header_sum_hdr_btn(void);
int  ocg_header_tab_hover(void);
void ocg_header_tab_hover_set(int tab);
const char *ocg_header_top_ph(void);

/* A press in the top bar, above the scene's zero. A modal or the palette owns
 * the window meanwhile; an open menu closes, as a press anywhere outside it
 * does. */
int ocg_header_topbar_click(ocg_window *hwnd, int x, int y);
void ocg_header_draw_topbar(ocg_gfx *rt, const oca_model *m, float W);
void ocg_header_topbar_help_open(void);
void ocg_header_topbar_clear(ocg_window *hwnd);
/* Where the sidebar's filter box is, in DIP. The painter draws its container
 * here and the ocg_field inside it — one source, so they cannot disagree at a scale
 * nobody tested. */
/* The find box gives up its right end to the Unreads toggle, and both derive
 * from here so the chip and the ocg_field inside the box cannot overlap. */
ocg_rectf ocg_header_find_box(void);
ocg_rectf ocg_header_unread_chip_box(void);
/* Esc returns the keyboard to the composer. F6 and Alt+arrows are message-loop
 * shortcuts (SHORTCUTS), not the field's. */
int ocg_header_find_key(ocg_field *f, int key, int ctrl, int shift);
void ocg_header_find_changed(ocg_field *f);
void ocg_header_draw_header(ocg_gfx *rt, const oca_model *m, float x0, float w);
/* The channel tab strip. Returns its height so the caller can push content
 * down; zero when there is no channel to have tabs for. */
float ocg_header_draw_tabbar(ocg_gfx *rt, const oca_model *m, float x0, float w);
/* The connection banner (REQ-263): a strip under the header whenever we are not
 * authenticated, naming the state and offering an immediate retry. `last_error`
 * carries the specific reason when the net thread has one ("could not reach the
 * server", the reconnect countdown, a changed certificate); without one we fall
 * back to the phase. Returns its height so the caller can push content down. */
float ocg_header_draw_banner(ocg_gfx *rt, const oca_model *m, float x0, float w, float top_off);

#endif /* OCG_HEADER_H */
