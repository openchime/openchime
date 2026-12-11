/* The rail and the sidebar: workspaces, sections, channels and DMs, their
 * menus and colours. */
#ifndef OCG_SIDEBAR_H
#define OCG_SIDEBAR_H

#include "ocg/ui.h"
#include "ocg/admin.h"
#include "ocg/calls.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/header.h"
#include "ocg/jumpcal.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/shortcuts.h"
#include "ocg/status.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"
#include "ocg/workspaces.h"

#define OCG_SB_SETTING_KEY OCG_MENU_SB_KEY

/* A person's channel colours (oca_chan_colors): their own key in this client's
 * bucket, read whenever the model's value changes (colors_sync). */
#define OCG_COLORS_SETTING_KEY "colors"

#define OCG_RAIL_IH OCG_UISW(68.0f)     /* rail item pitch — pixel-matched to Slack (center-to-center) */

enum { OCG_NAV_SWITCHER = -2, OCG_NAV_NEW = -3, OCG_NAV_PROFILE = -4, OCG_NAV_MORE = -5 };

/* Rail item hit-boxes, captured during paint. `act` >=0 is a VIEW_*, <0 a NAV_*. */
typedef struct { float top, bot; int act; } ocg_navrows;

typedef struct { float top, bot; int act; } ocg_moreflyrows;

/* The Home sidebar's destinations shelf (REQ-228): where each row landed, so a
 * click can find it, and which one the pointer is over. */
typedef struct { float top, bot; int view; } ocg_shelf_rows;

/* The DMs list (second column, in the DMs view).
 *
 * Keyed on the DM **channel**, not on a person. That distinction is invisible
 * today — every DM has exactly one peer — and decisive the moment group DMs land
 * (REQ-056): a three-person conversation has no single person to hang a row off,
 * which is why Slack's rows carry several names. Our schema already agrees:
 * migration 0019 keys a DM on `dm_key`, the sorted participant SET, so a
 * person-keyed list would have been a dead end against our own storage.
 *
 * Starting a new conversation is the compose button, not a row per human — the
 * reference lists conversations only. */
typedef struct { ocg_rectf r; uint64_t cid; } ocg_dmrows;

ocg_rectf ocg_sidebar_sb_unread_chip(void);
void      ocg_sidebar_sb_unread_chip_set(ocg_rectf r);
float ocg_sidebar_sb_scroll(void);
void  ocg_sidebar_sb_scroll_set(float y);
float ocg_sidebar_sb_content(void);
float ocg_sidebar_sb_view(void);
int   ocg_sidebar_sb_hover_sec(void);
void  ocg_sidebar_sb_hover_sec_set(int sec);
uint64_t ocg_sidebar_sb_hover_cid(void);
void     ocg_sidebar_sb_hover_cid_set(uint64_t cid);
ocg_rectf ocg_sidebar_sb_kebab(void);
void  ocg_sidebar_sb_menu_sec_set(int sec);
const ocg_dmrows *ocg_sidebar_dmrows(void);              /* ocg_sidebar_n_dmrows() of them */
int ocg_sidebar_n_dmrows(void);
ocg_rectf ocg_sidebar_dm_compose_btn(void);
const ocg_gui_chan_count *ocg_sidebar_lchan(void);       /* 64 of them */
const ocg_rectf *ocg_sidebar_lchan_rows(void);           /* ocg_sidebar_n_lchan_rows() of them */
int ocg_sidebar_n_lchan_rows(void);
const ocg_shelf_rows *ocg_sidebar_shelf_rows(void);      /* ocg_sidebar_n_shelf() of them */
int  ocg_sidebar_n_shelf(void);
void ocg_sidebar_n_shelf_set(int n);
int  ocg_sidebar_shelf_hover(void);
void ocg_sidebar_shelf_hover_set(int row);
int  ocg_sidebar_await_webhook(void);
void ocg_sidebar_await_webhook_set(int on);
ocg_rectf ocg_sidebar_ws_dot(void);
ocg_rectf ocg_sidebar_ws_hdr_btn(void);
ocg_rectf ocg_sidebar_hdr_compose(void);
int  ocg_sidebar_nav_hover(void);
void ocg_sidebar_nav_hover_set(int act);
const ocg_navrows *ocg_sidebar_navrows(void);            /* ocg_sidebar_n_navrows() of them */
int  ocg_sidebar_n_navrows(void);
void ocg_sidebar_n_navrows_set(int n);
const ocg_moreflyrows *ocg_sidebar_moreflyrows(void);    /* ocg_sidebar_n_moreflyrows() of them */
int ocg_sidebar_n_moreflyrows(void);

void ocg_sidebar_draw_dm_list(ocg_gfx *rt, const oca_model *m, float h);
void ocg_sidebar_draw_later_sidebar(ocg_gfx *rt, const oca_model *m, float h);
void ocg_sidebar_draw_sidebar(ocg_gfx *rt, const oca_model *m, float h);
void ocg_sidebar_opts_save(void);
void ocg_sidebar_opts_load(const oca_model *m);
void ocg_sidebar_open_section_menu(ocg_window *hwnd, int sec);
void ocg_sidebar_channel_menu_run(ocg_window *hwnd, int cmd);
/* Several conversations at once: the selection (Ctrl- and Shift-click), its
 * menu, and leaving its channels once asked (OCG_CONF_LEAVE_MANY). */
int  ocg_sidebar_sel_n(void);
int  ocg_sidebar_sel_has(uint64_t cid);
void ocg_sidebar_sel_clear(void);
void ocg_sidebar_sel_click(uint64_t cid, int ctrl, int shift);
void ocg_sidebar_bulk_menu_open(ocg_window *hwnd, float x, float y);
void ocg_sidebar_bulk_leave(void);
/* Where the painter actually put a rail item. Menus anchor to this rather than
 * recomputing the geometry from the window height — which is what the New menu did,
 * and it was wrong by a whole rail item (it counted three up from the bottom when
 * New is two up), leaving the menu floating in the middle of the sidebar with a
 * 90px gap to the button that opened it. The painter already knows; ask it. */
int ocg_sidebar_rail_rect_of(int act, float *top, float *bot);
/* Extra height the You slot claims when a status emoji is set: the emoji is
 * a FULL-SIZE element stacked above the avatar — reserved space, never a
 * badge squeezed into leftover pixels. 0 when there is no status emoji. */
float ocg_sidebar_you_slot_extra(const oca_model *m);
void ocg_sidebar_draw_rail(ocg_gfx *rt, const oca_model *m, float h);
/* The "More" overflow flyout: a floating list of the folded rail items, anchored
 * beside the More icon. Drawn last so it floats over the pane. */
void ocg_sidebar_draw_more_flyout(ocg_gfx *rt);

#endif /* OCG_SIDEBAR_H */
