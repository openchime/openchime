/* Keyboard shortcuts: the table, their dispatch, and the shortcuts page. */
#ifndef OCG_SHORTCUTS_H
#define OCG_SHORTCUTS_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/admin.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/jumpcal.h"
#include "ocg/menu.h"
#include "ocg/messagemenu.h"
#include "ocg/msgtext.h"
#include "ocg/palette.h"
#include "ocg/prefs.h"
#include "ocg/search.h"
#include "ocg/feedback.h"
#include "ocg/voice.h"
#include "ocg/workspaces.h"

typedef struct { float top, bot; uint64_t cid; int header; int sec; char label[96]; } ocg_rows;

/* Sidebar row hit-boxes, captured during paint for on_lbutton_down. */
/* Sidebar rows come from the shared core helper (oca_model_sidebar), so the GUI
 * and the TUI group, filter and sort identically. A row is either a section
 * header or a conversation. */
#define OCG_SHORTCUTS_ROWS_MAX 512
ocg_rows *ocg_shortcuts_rows(void);               /* OCG_SHORTCUTS_ROWS_MAX of them */
int  ocg_shortcuts_n_rows(void);
void ocg_shortcuts_n_rows_set(int n);

/* `key` is an OCK_ name (or the letter); `up` a release; `alt` the Alt key
 * held; `rep` the auto-repeat of a held key. */
int ocg_shortcuts_accel_dispatch(ocg_window *hwnd, int key, int up, int alt, int rep);
void ocg_shortcuts_draw_keys(ocg_gfx *rt, ocg_rectf reg);

#endif /* OCG_SHORTCUTS_H */
