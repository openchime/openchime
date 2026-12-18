/* Admin > Apps (docs/details/APPS.md §9): the apps installed and the uploads
 * waiting, each told in words before it is approved; a package uploaded from
 * a file; an install's secrets shown once; the delegate keys. An owner's or
 * admin's page. */
#ifndef OCG_APPS_H
#define OCG_APPS_H

#include <stdint.h>

#include "oca/model.h"
#include "ocg/a11y.h"
#include "ocg/draw.h"

/* A button as drawn: where, what it does, and its name for the accessibility tree. */
typedef struct { ocg_rectf r; int kind; uint64_t id; char aid[OCG_ACC_AID_MAX]; char name[96]; } ocg_appbtn;

/* The page, into `body`. */
void ocg_apps_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf body);
/* Entered: the list and the delegate keys asked for, the last note cleared. */
void ocg_apps_enter(void);
/* Each frame: an install's secrets, or a refusal, taken from the model to show. */
void ocg_apps_tick(void);
/* The buttons as drawn, each pressable by a click or the accessibility tree. */
const ocg_appbtn *ocg_apps_btns(void);
int  ocg_apps_n_btns(void);
void ocg_apps_press(ocg_window *hwnd, int kind, uint64_t id);
/* An uninstall or a delegate key's removal, confirmed. */
void ocg_apps_confirmed(int act, uint64_t id);

#endif
