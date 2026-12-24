/* The in-app notification window: its toasts, their stack, hover, clicks and
 * actions (REQ-138). */
#ifndef OCG_TOASTS_H
#define OCG_TOASTS_H

#include "ocg/ui.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/prefs.h"
#include "ocg/feedback.h"
#include "ocg/workspaces.h"

/* ---- the notification window (REQ-138) -----------------------------------
 *
 * A SECOND WINDOW, and that is the whole point. `toast_push` above draws inside
 * the shell and stays exactly as it is -- it is in-app feedback ("Forwarded to
 * #x", a refused send), which only means anything while you are looking at the
 * app. A NOTIFICATION is the opposite case by definition: it exists for when
 * you are not. Since closing the window now hides it, the shell's resting state
 * is invisible, so a notification drawn inside it reaches nobody.
 *
 * Borderless, topmost, and NOACTIVATE -- it must never steal focus from what you
 * are typing into. TOOLWINDOW keeps it out of the taskbar and out of Alt+Tab.
 *
 * It draws through the same oc_gfx primitives and the same sdltext as the shell
 * (ARCH-80), on its own SDL renderer and its own raster cache -- see
 * OCG_TXT_TARGET_TOAST at cap_blit. Implemented HERE rather than in its own
 * translation unit because it needs the fonts, the colour tokens and the draw
 * helpers, every one of which is static to this file; exporting them to buy a
 * separate .c would be a larger change than the window itself.
 */
#define OCG_NTOAST_MAX   3

/* What a toast's one action does (ocp_fb_toast.action_id). */
enum { OCG_FBA_NONE = 0, OCG_FBA_UNDO_DRAFT, OCG_FBA_RETRY, OCG_FBA_UNDO_DELETE };

/* Hit-boxes, captured during paint: the card, its close and its action. */
typedef struct { uint32_t id; ocg_rectf card, close, action; } ocg_toast_hit;

typedef struct {
    char      title[128], body[256];
    uint64_t  ws_slot, channel_id;
    uint64_t born;
} ocg_nt;

const ocg_toast_hit *ocg_toasts_toast_hit(void);  /* ocg_toasts_n_toast_hit() of them */
int  ocg_toasts_n_toast_hit(void);
ocg_window *ocg_toasts_nt_win(void);
ocg_nt *ocg_toasts_nt(void);                      /* OCG_NTOAST_MAX of them, ocg_toasts_n_nt() set */
int  ocg_toasts_n_nt(void);
void ocg_toasts_n_nt_set(int n);
void ocg_toasts_nt_hover_set(int i);
void ocg_toasts_nt_close_hover_set(int i);
/* Toasts (feedback.h), drawn last so nothing can hide them. A card sized to
 * what it says: an icon by kind, the text wrapped rather than cut, the one
 * action if there is one, and a close button -- the newest nearest the edge it
 * grows from, at the place the preference names. The pointer on one holds it
 * (ocp_fb_hold), so the one being read is not the one that leaves. */
void ocg_toasts_toast_area_l_set(float x);
/* Toasts (feedback.h), drawn last so nothing can hide them. A card sized to
 * what it says: an icon by kind, the text wrapped rather than cut, the one
 * action if there is one, and a close button -- the newest nearest the edge it
 * grows from, at the place the preference names. The pointer on one holds it
 * (oc_fb_hold), so the one being read is not the one that leaves. */
void ocg_toasts_toast_area_r_set(float x);
void ocg_toasts_toast_area_t_set(float y);
float ocg_toasts_toast_floor(void);
void  ocg_toasts_toast_floor_set(float y);

/* Expire elapsed toasts, and turn a *new* model error into one. Called each tick
 * before painting (the tick repaints unconditionally, so nothing is returned). */
void ocg_toasts_toast_tick(const oca_model *m);
/* What a toast's BUTTON did, arriving on the COM activator's thread.
 *
 * It does not act. The model, the client and every rect belong to the UI
 * thread, so this hands the string over as a message and returns -- the same
 * discipline the net thread already follows. Acting here would be a data race
 * with the frame being painted.
 *
 * `reply` is what the user typed into the toast, and this is the only route by
 * which it can arrive: an <input>'s text reaches a COM activator and nothing
 * else. Protocol activation, which carries the toast body's own click, cannot.
 *
 * Where the platform hands back the click itself (the freedesktop server's
 * "default" action), its argument is the notification's openchime:// link,
 * and it is followed as the same click arriving by protocol would be. */
void ocg_toasts_toast_action_cb(const char *arg, const char *reply);
/* A click on a row opens what it was about; on its cross, dismisses it.
 * (The coordinates arrive in DIPs; the hit-tests speak device pixels.) */
void ocg_toasts_nt_click(int mx, int my);
void ocg_app_nt_hover(int mx, int my);
/* Whether DWM accepted the rounded-corner request. Reported rather than
 * assumed: the attribute is silently ignored on Windows 10, and the toast
 * cannot be photographed from outside -- a desktop capture over RDP comes back
 * black, for the same reason the rect above is reported from in here. */
int ocg_toasts_nt_create(void);
/* Bottom-right of the WORK AREA, not the screen: over the taskbar is where a
 * notification is least readable and most in the way. */
void ocg_toasts_nt_layout(void);
void ocg_toasts_nt_paint(void);
/* Expire on the shell's tick. Hovering holds a notification open, because the
 * one you are reading is the one about to vanish. */
void ocg_toasts_nt_tick(void);
void ocg_toasts_nt_report(void);
/* Toasts, bottom-right of the window, newest nearest the composer. Drawn last so
 * nothing can hide them, and clipped to nothing else — they are the surface of
 * last resort for telling the user something failed. */
void ocg_toasts_draw_toasts(ocg_gfx *rt, float W, float H);
/* A click on a toast: its action, its close, or -- anywhere else on the card --
 * nothing, so reading one never dismisses it by accident. 1 if it was ours. */
int ocg_toasts_toast_click(int x, int y);

#endif /* OCG_TOASTS_H */
