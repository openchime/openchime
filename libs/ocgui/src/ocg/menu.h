/* Context menus and dropdowns: their items, layout, keyboard and submenus. */
#ifndef OCG_MENU_H
#define OCG_MENU_H

#include "ocg/ui.h"
#include "ocg/draw.h"

#define OCG_DIPF(v) ((float)(v) * 96.0f / (float)ocg_ui_dpi())                 /* device -> DIP */

#define OCG_MI_ITEM(cmd, label)    ocg_menu_mi_add(OCG_MK_ITEM, (cmd), (label), 0)

#define OCG_MI_ITEM_D(cmd, label)  ocg_menu_mi_add(OCG_MK_ITEM, (cmd), (label), 1)

#define OCG_MI_SECTION(label)      ocg_menu_mi_add(OCG_MK_SECTION, 0, (label), 0)

#define OCG_MI_SEP()               ocg_menu_mi_add(OCG_MK_SEP, 0, NULL, 0)

/* OCG_MK_EMOJIROW is one row holding the quick reactions side by side, each its own
 * hit-box (it predates the flyout below and stays a row — six separate rows
 * would bury the rest of the message actions).
 * OCG_MK_USERHEADER / OCG_MK_STATUSROW / OCG_MK_SUB exist for the profile popover: an
 * identity header, an input-styled "Update your status" row, and the ONE
 * deliberate nested flyout in the app — Pause notifications. Append-only. */
enum { OCG_MK_ITEM = 0, OCG_MK_SECTION, OCG_MK_SEP, OCG_MK_EMOJIROW,
       OCG_MK_USERHEADER,   /* avatar + name + presence; display-only */
       OCG_MK_STATUSROW,    /* input-look status row; dispatches its cmd */
       OCG_MK_SUB };        /* arms the flyout instead of dispatching */

struct ocg_menuitem { int kind, cmd, icon, danger; char label[72]; };

typedef struct { float top, bot; int cmd, kind; const char *label; } ocg_mirows;

typedef struct { float top, bot; int cmd; char label[48]; } ocg_subrows;

const char **ocg_menu_react_emo(void);          /* 6 of them, ocg_menu_n_quick() set */
int   ocg_menu_n_quick(void);
void  ocg_menu_n_quick_set(int n);
int        ocg_menu_port(void);
void       ocg_menu_port_set(int port);
oca_sidebar_opts *ocg_menu_sb(void);
/* The sidebar's options (stars and sections), saved to the account's settings. */
void ocg_menu_sb_save(void);
const struct ocg_menuitem *ocg_menu_mi(void);   /* ocg_menu_n_mi() of them */
int   ocg_menu_n_mi(void);
void  ocg_menu_n_mi_set(int n);
float ocg_menu_x(void);
void  ocg_menu_x_set(float x);
float ocg_menu_y(void);
void  ocg_menu_y_set(float y);
float ocg_menu_w(void);
void  ocg_menu_w_set(float w);
int   ocg_menu_hover(void);
void  ocg_menu_hover_set(int item);
void  ocg_menu_headerblock_set(int on);
uint64_t ocg_menu_target(void);
void     ocg_menu_target_set(uint64_t id);
uint64_t ocg_menu_target2(void);
void     ocg_menu_target2_set(uint64_t id);
const ocg_rectf *ocg_menu_emoji(void);          /* ocg_menu_n_menu_emoji() of them */
int   ocg_menu_n_menu_emoji(void);
const ocg_mirows *ocg_menu_mirows(void);        /* ocg_menu_n_mirows() of them */
int   ocg_menu_n_mirows(void);
/* The pause-notifications flyout (the app's one submenu): its own state, on
 * the More-flyout pattern — g_menu stays a single panel. */
int   ocg_menu_sub_open(void);
void  ocg_menu_sub_open_set(int cmd);
int   ocg_menu_sub_hover(void);
void  ocg_menu_sub_anchor_top_set(float y);
ocg_rectf ocg_menu_sub_panel(void);
const ocg_subrows *ocg_menu_subrows(void);      /* ocg_menu_n_subrows() of them */
int   ocg_menu_n_subrows(void);

int ocg_menu_move(int d);
/* Is a context menu open about this? The row it was opened on stays lit while it
 * is: the pointer leaves the row for the menu, which clears the row's hover, and
 * a menu with nothing marked beside it does not say what it will act on. Asked
 * from the menu's own kind and target, so there is no second record to clear. */
int ocg_menu_about(int kind, uint64_t target);
void ocg_menu_show_channel_menu(ocg_window *hwnd, const oca_model *m, uint64_t cid, float cx, float cy);
float ocg_menu_total_height(void);
void ocg_menu_mi_add(int kind, int cmd, const char *label, int danger);
void ocg_menu_mi_swatch(int cmd, const char *label, int color);
float ocg_menu_item_h(int kind);
/* Widen the open menu to its longest label, up to `maxw`: a width fixed at the
 * call site cut "Reset password and two-step sign-in..." in the member menu,
 * and any label at a larger text size. Called once the items are added and
 * before the panel is placed. Never narrower than the width it was given. */
void ocg_menu_fit(float maxw);
/* `H` the window's height: a menu taller than it scrolls, by the wheel
 * (ocg_menu_scroll_by: 1 when it took it) or as the keyboard moves through it;
 * a row past its edge is not there to press (ocg_menu_in_view). */
void ocg_menu_draw_menu(ocg_gfx *rt, float H);
int  ocg_menu_scroll_by(float dy);
int  ocg_menu_in_view(float y);
void ocg_menu_submenu_close(void);
/* The pause-notifications flyout: the app's one submenu, drawn ABOVE the menu
 * panel (render order) and anchored beside its parent row. Rows are plain
 * items; hover is paint-time (the scene repaints every tick). */
void ocg_menu_draw_submenu(ocg_gfx *rt, float W, float H);
/* The flyout under the keyboard: its rows are recorded by the paint above, so
 * this walks what is actually drawn. */
void ocg_menu_sub_move(int d);
/* Open the highlighted parent's flyout without a pointer. The anchor is the
 * drawn row's top, which is what the mouse path uses; the rows are matched by
 * command, since the drawn list holds only the rows that have one. */
void ocg_menu_sub_open_cmd(int cmd);
void ocg_menu_sub_open_from_keyboard(void);

#endif /* OCG_MENU_H */
