/* The in-app notification window: its toasts, their stack, hover, clicks and
 * actions (REQ-138). */

#include "ocg/toasts.h"
#include "ocg/platform.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/prefs.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "ocg/workspaces.h"

/* Banner states this client can be in (ocp_fb_banner.id). */
enum { FBB_CONNECTION = 1, FBB_DEMO };

#define TOAST_GAP      OCG_UIS(10.0f)

#define NTOAST_MS    8000            /* longer than the in-app toast: this one is read cold */

#define NTOAST_W     360.0f

#define NTOAST_PAD   12.0f

#define NTOAST_VPAD  12.0f           /* vertical; see nt_measure */

#define NTOAST_GAP   8.0f

#define NTOAST_ICON  OCG_UIS(28.0f)

/* The tallest a row can get, so the window can be created once and only moved.
 * Not a layout constant -- the layout is measured -- just an upper bound. */
#define NTOAST_HMAX  OCG_UIS(160.0f)

/* Where everything in one row goes. ONE function, because a notification laid
 * out twice is a notification whose icon and text disagree — and because the
 * offsets were fixed pixels against a fixed 92pt card, which left two lines of
 * text floating in the top half with fifty points of dead air beneath and got
 * worse at every larger text size. Now the row is as tall as its content. */
typedef struct { float h, icon_x, icon_y, text_x, title_y, title_h, body_y, body_h,
                 close_x, close_y, close_sz; } nt_geom;

static ocg_toast_hit g_toast_hit[OCP_FB_TOASTS];

static int  g_n_toast_hit;

static ocg_window        g_nt_win;

static ocg_nt g_nt[OCG_NTOAST_MAX];

static int  g_n_nt;

static int  g_nt_hover = -1;         /* hovering holds it open */

static int  g_nt_close_hover = -1;   /* the close box under the pointer, -1 none */

static float g_toast_area_l;      /* the conversation pane, for centring */

static float g_toast_area_r;

static float g_toast_area_t;                      /* under the header, tab strip and banner */

static float g_toast_floor;                       /* a view's own controls start here; 0: none */

void ocg_toasts_toast_tick(const oca_model *m) {
    ocp_fb_tick(ocg_feedback_fb(), ocg_feedback_now());
    /* Keyed on the sequence, not the text: repeating a failing action must
     * notify again, or the second attempt reads as having worked. */
    if (m && m->error_seq != ocg_workspaces_err_seq()) {
        ocg_workspaces_err_seq_set(m->error_seq);
        snprintf(ocg_workspaces_err_seen(), OCG_WORKSPACES_ERR_SEEN_CAP, "%s", m->last_error);
        /* Divide the two surfaces by what the failure *is*, so the same sentence
         * never appears twice: a connection problem is a persistent state and
         * belongs to the banner (which is on screen exactly when !authed), while
         * anything that goes wrong mid-session — a refused send, a rate limit, a
         * storage refusal — has no persistent home and needs the toast. */
        if (ocg_workspaces_err_seen()[0] && m->authed) ocg_feedback_failed(ocg_workspaces_err_seen());
    }
    /* The connection is a STATE, so it is a banner, said once as it starts and
     * gone when it ends -- never a toast, which would say it again and again. */
    if (m && !m->authed) {
        /* A LIVE countdown. The core's error string states the delay once per
         * backoff, so the number in it never moved -- it read as a hung client.
         * The deadline ticks because the model carries it, and the same clock
         * source is used on both sides so the two cannot disagree. */
        char live[192];
        /* Signing in once the workspace has answered: CONNECTED comes with the
         * sign-in's success, so keyed on it the banner said Connecting… throughout. */
        const char *why = m->last_error[0] ? m->last_error
                        : !m->connected && !m->greeted ? "Connecting\u2026"
                                                       : "Signing in\u2026";
        uint64_t left = oca_model_reconnect_in(m, oca_model_now_ms());
        if (left > 0) {
            snprintf(live, sizeof live, "Connection lost: reconnecting in %llus\u2026",
                     (unsigned long long)((left + 999) / 1000));
            why = live;
        } else if (m->reconnect_at_ms || m->retrying) {
            why = "Reconnecting\u2026";
        }
        /* Amber while a connection is plausibly coming back, red once the core
         * has told us something concrete went wrong -- the distinction the user
         * acts on. */
        ocp_fb_banner_set(ocg_feedback_fb(), FBB_CONNECTION, m->last_error[0] ? OCP_FB_ERROR : OCP_FB_WARN, why,
                         "Retry now", OCG_FBA_RETRY);
    } else {
        ocp_fb_banner_clear(ocg_feedback_fb(), FBB_CONNECTION);
    }
    /* A public demo says so, all the time it is open (AUTH.md §8.12). */
    if (m && m->authed && m->workspace_mode == OCW_WS_MODE_DEMO)
        ocp_fb_banner_set(ocg_feedback_fb(), FBB_DEMO, OCP_FB_INFO,
                         "This is a public demo: everyone here can read what you post, and it is all erased every night.",
                         NULL, 0);
    else
        ocp_fb_banner_clear(ocg_feedback_fb(), FBB_DEMO);
}

void ocg_toasts_toast_action_cb(const char *arg, const char *reply) {
    if (arg && !strncmp(arg, "openchime://", 12)) {
        ocg_plat_handoff("url", arg);
        return;
    }
    char payload[1200];
    snprintf(payload, sizeof payload, "%s\n%s", arg ? arg : "", reply ? reply : "");
    ocg_plat_handoff("action", payload);
}

static nt_geom nt_measure(const char *title, const char *body) {
    nt_geom g;
    g.icon_x = NTOAST_PAD + 2;
    g.text_x = g.icon_x + NTOAST_ICON + OCG_UIS(10.0f);
    /* A CLOSE BOX, top-right. The OS backend gets one for free -- the shell owns
     * a toast's attribution area and puts a close and a context menu there, and
     * an app cannot draw into it. This window has no shell behind it, so it
     * draws its own; without it the only way to be rid of a notification is to
     * wait it out or open the conversation you were not ready to read. */
    g.close_sz = OCG_UIS(16.0f);
    g.close_x  = NTOAST_W - NTOAST_PAD - g.close_sz;
    g.close_y  = OCG_UIS(8.0f);
    /* The text stops short of it, or a long name runs under the cross. */
    float tw = g.close_x - g.text_x - OCG_UIS(8.0f);
    g.title_h = ocg_draw_text_height(title && title[0] ? title : "x", ocg_draw_ui_b(), tw);
    /* The body WRAPS, to two lines. A message is arbitrary text and clipping it
     * at one line is how a notification shows you half a sentence. */
    g.body_h  = ocg_draw_text_height(body && body[0] ? body : "x", ocg_draw_meta_w(), tw);
    float two = 2.0f * ocg_draw_text_height("x", ocg_draw_meta_w(), tw);
    if (g.body_h > two) g.body_h = two;
    float content = g.title_h + g.body_h;
    if (content < NTOAST_ICON) content = NTOAST_ICON;   /* never shorter than the mark */
    /* A SMALL pad, because the line boxes already carry their own leading.
     * At the full 12 the card read bottom-heavy: above the title you see the
     * padding alone, but below the body you see the padding PLUS that line's
     * trailing leading, so the same number top and bottom does not look the
     * same. The text's own metrics supply most of the breathing room; this is
     * what is left over. */
    g.h = content + 2.0f * OCG_UIS(NTOAST_VPAD);
    if (g.h > NTOAST_HMAX) g.h = NTOAST_HMAX;
    /* Icon and text share one centre line, which is the whole fix. */
    g.icon_y  = (g.h - NTOAST_ICON) / 2.0f;
    g.title_y = (g.h - (g.title_h + g.body_h)) / 2.0f;
    g.body_y  = g.title_y + g.title_h;
    return g;
}

/* Open what a notification is about: restore the shell, switch workspace if the
 * message was not in the visible one, select the conversation. The same three
 * steps a permalink takes, and the same ones the tray balloon's click will. */
static void nt_activate(int i) {
    if (i < 0 || i >= g_n_nt) return;
    uint64_t ws = g_nt[i].ws_slot, cid = g_nt[i].channel_id;
    g_n_nt = 0;
    if (g_nt_win.sdl) SDL_HideWindow(g_nt_win.sdl);
    if (ocg_bars_main()) {
        ocg_field_show_and_focus(ocg_bars_main());
        if ((int)ws != ocg_composer_ws_active() && (int)ws < ocg_workspaces_n_wss()) { ocg_workspaces_ws_save_active(); ocg_workspaces_ws_load((int)ws); }
        if (cid) { ocg_ui_view_set(OCG_VIEW_HOME); ocg_ui_close_overlays(); ocg_ui_select_channel(cid); }
        ocg_ui_invalidate();
    }
}

/* Which row a click landed on. Walked rather than divided: the rows are no
 * longer a uniform height, so `y / row_h` would pick the wrong one the moment
 * a message wrapped -- and pick it silently, opening the wrong conversation. */
static int nt_row_at(int y_px) {
    float y = (float)y_px / ((float)ocg_ui_dpi() / 96.0f), top = 0;
    for (int i = 0; i < g_n_nt; i++) {
        float h = nt_measure(g_nt[i].title, g_nt[i].body).h;
        if (y >= top && y < top + h) return i;
        top += h + NTOAST_GAP;
    }
    return -1;
}

/* The close box under a point, or -1. Asked before the row's own click, because
 * the cross sits inside the row and dismissing is not opening. */
static int nt_close_at(int x_px, int y_px) {
    float sc = (float)ocg_ui_dpi() / 96.0f;
    float x = (float)x_px / sc, y = (float)y_px / sc, top = 0;
    for (int i = 0; i < g_n_nt; i++) {
        nt_geom g = nt_measure(g_nt[i].title, g_nt[i].body);
        if (y >= top && y < top + g.h) {
            if (x >= g.close_x && x <= g.close_x + g.close_sz &&
                y >= top + g.close_y && y <= top + g.close_y + g.close_sz) return i;
            return -1;
        }
        top += g.h + NTOAST_GAP;
    }
    return -1;
}

/* Dismiss ONE notification, leaving the rest. */
static void nt_drop(int i) {
    if (i < 0 || i >= g_n_nt) return;
    for (int k = i; k < g_n_nt - 1; k++) g_nt[k] = g_nt[k + 1];
    g_n_nt--;
    ocg_toasts_nt_report();
    g_nt_hover = g_nt_close_hover = -1;
    if (!g_n_nt) { if (g_nt_win.sdl) SDL_HideWindow(g_nt_win.sdl); }
    else { ocg_toasts_nt_layout(); ocg_toasts_nt_paint(); }
}

void ocg_toasts_nt_click(int mx, int my) {
    int ci = nt_close_at(OCG_PX(mx), OCG_PX(my));
    if (ci >= 0) { nt_drop(ci); return; }
    nt_activate(nt_row_at(OCG_PX(my)));
}

void ocg_app_nt_hover(int mx, int my) {
    g_nt_hover = nt_row_at(OCG_PX(my));
    g_nt_close_hover = nt_close_at(OCG_PX(mx), OCG_PX(my));
    ocg_toasts_nt_paint();                      /* the cross lights under the pointer */
}

int ocg_toasts_nt_create(void) {
    if (g_nt_win.sdl) return 1;
    /* No second window on the web (WEB.md): a page has one canvas, and a
     * notification there is the Notification API's. The in-app toasts carry
     * the news meanwhile. */
    if (!ocg_plat_own_windows()) return 0;
    /* Created at the size it will actually be: the stack only ever grows
     * downward from one row, so the full height is knowable here. Borderless,
     * topmost, never focusable -- it must never steal the caret from what you
     * are typing into -- and a utility window, so it is out of the taskbar. */
    float sc0 = (float)ocg_ui_dpi() / 96.0f;
    int w0 = (int)(NTOAST_W * sc0);
    int h0 = (int)((NTOAST_HMAX + NTOAST_GAP) * sc0) * OCG_NTOAST_MAX;
    g_nt_win.sdl = SDL_CreateWindow("", w0, h0,
                                    SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALWAYS_ON_TOP | SDL_WINDOW_UTILITY |
                                    SDL_WINDOW_NOT_FOCUSABLE | SDL_WINDOW_HIDDEN);
    if (!g_nt_win.sdl) return 0;
    /* Let the platform round it: the card cannot round its own fill, since
     * there is no colour that is right against an arbitrary desktop. */
    ocg_plat_window_round(g_nt_win.sdl);
    g_nt_win.ren = SDL_CreateRenderer(g_nt_win.sdl, NULL);
    if (!g_nt_win.ren) return 0;
    g_nt_win.g = ocg_gfx_create(g_nt_win.ren);
    if (!g_nt_win.g) return 0;
    ocg_draw_gfx_for()[OCG_TXT_TARGET_TOAST] = g_nt_win.g;
    ocg_draw_gfx_for()[OCG_TXT_TARGET_MAIN]  = ocg_draw_gfx();
    return 1;
}

/* How tall the stack actually is, measured — the rows differ, because each is
 * as tall as what it says. */
static float nt_stack_h(void) {
    float t = 0;
    for (int i = 0; i < g_n_nt; i++)
        t += nt_measure(g_nt[i].title, g_nt[i].body).h + NTOAST_GAP;
    return t > 0 ? t - NTOAST_GAP : 0;
}

void ocg_toasts_nt_layout(void) {
    if (!g_nt_win.sdl) return;
    /* THE WORK AREA OF THE MONITOR THE MAIN WINDOW IS ON: a card placed
     * relative to a screen corner has to ask the per-monitor question. */
    SDL_Rect wa = { 0, 0, 1280, 720 };
    SDL_DisplayID disp = ocg_bars_main() && ocg_bars_main()->sdl ? SDL_GetDisplayForWindow(ocg_bars_main()->sdl) : 0;
    if (!disp) disp = SDL_GetPrimaryDisplay();
    SDL_GetDisplayUsableBounds(disp, &wa);
    float sc = (float)ocg_ui_dpi() / 96.0f;
    /* CEIL, not truncate: 53 DIP at 1.5 is 79.5, and a window of 79 clips the
     * half pixel the bottom border lives in. */
    int w = (int)ceilf(NTOAST_W * sc);
    int h = (int)ceilf(nt_stack_h() * sc);
    if (h <= 0) h = (int)ceilf(NTOAST_HMAX * sc);
    /* SIZED TO THE STACK; the corner of the work area, both axes, with nothing
     * subtracted -- the bounds already exclude the taskbar. */
    SDL_SetWindowSize(g_nt_win.sdl, w, h);
    SDL_SetWindowPosition(g_nt_win.sdl, wa.x + wa.w - w, wa.y + wa.h - h);
    /* SDL took the window's size when it wrapped the app_win *-- which was the 10x10
     * the window was created at, because it cannot be positioned until we know
     * how many notifications it holds. Without this the renderer keeps clipping
     * to 10x10 and the window paints a corner of the accent bar and nothing
     * else, which is exactly what it did. */
}

void ocg_toasts_nt_paint(void) {
    if (!g_nt_win.g || !g_n_nt) return;
    int prev = ocg_draw_txt_target();
    ocg_draw_txt_target_set(OCG_TXT_TARGET_TOAST);
    ocg_gfx_set_scale(g_nt_win.g, (float)ocg_ui_dpi() / 96.0f);
    ocg_gfx_begin(g_nt_win.g, OCG_COL_INPUT);
    float top = 0;
    for (int i = 0; i < g_n_nt; i++) {
        nt_geom g = nt_measure(g_nt[i].title, g_nt[i].body);
        /* THE FILL BLEEDS TO THE EDGE; ONLY THE STROKE IS INSET.
         *
         * Insetting the whole card was the previous attempt, and it left a
         * one-DIP margin of the window's clear colour outside the border --
         * white on white, invisible against a light background and a visible
         * sliver against the taskbar, which read as the card sitting too low.
         *
         * A stroke is centred on its path, so it needs half its width inside
         * the surface and no more. Half of 1.0 is 0.5. */
        ocg_rectf r = ocg_draw_rf(0, top, NTOAST_W, top + g.h);
        ocg_draw_fill(g_nt_win.g, r, g_nt_hover == i ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(g_nt_win.g, ocg_draw_rf(r.left + 0.5f, r.top + 0.5f,
                                  r.right - 0.5f, r.bottom - 0.5f), OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
        ocg_draw_fill(g_nt_win.g, ocg_draw_rf(r.left, r.top, r.left + 4, r.bottom), OCG_COL_ACCENT);
        /* The APP'S MARK, not its name. Windows already labels its own toasts
         * with the application, and spending a line on "OpenChime" says the one
         * thing the icon already says. */
        float ix = r.left + g.icon_x, iy = r.top + g.icon_y;
        float pad = OCG_UIS(6.0f);
        ocg_draw_fill_round(g_nt_win.g, ocg_draw_rf(ix, iy, ix + NTOAST_ICON, iy + NTOAST_ICON), OCG_R_CONTROL, OCG_COL_ACCENT);
        ocg_draw_lucide(g_nt_win.g, OCP_ICON_DMS,
                    ocg_draw_rf(ix + pad, iy + pad, ix + NTOAST_ICON - pad, iy + NTOAST_ICON - pad),
                    OCG_COL_ON_ACCENT);
        float tx = r.left + g.text_x, tr = r.right - NTOAST_PAD;
        ocg_draw_text(g_nt_win.g, g_nt[i].title, ocg_draw_ui_b(),
                  ocg_draw_rf(tx, r.top + g.title_y, tr, r.top + g.title_y + g.title_h), OCG_COL_TEXT);
        ocg_draw_text(g_nt_win.g, g_nt[i].body, ocg_draw_meta_w(),
                  ocg_draw_rf(tx, r.top + g.body_y, tr, r.top + g.body_y + g.body_h), OCG_COL_MUTED);
        {
            ocg_rectf cb = ocg_draw_rf(r.left + g.close_x, r.top + g.close_y,
                          r.left + g.close_x + g.close_sz, r.top + g.close_y + g.close_sz);
            int on = (g_nt_close_hover == i);
            if (on) ocg_draw_fill_round(g_nt_win.g, cb, OCG_R_CONTROL, OCG_COL_HOVER);
            float k = g.close_sz * 0.3f;
            uint32_t cc = on ? OCG_COL_TEXT : OCG_COL_MUTED;
            ocg_gfx_line(g_nt_win.g, cb.left + k, cb.top + k, cb.right - k, cb.bottom - k, 1.4f, cc, 1.0f);
            ocg_gfx_line(g_nt_win.g, cb.right - k, cb.top + k, cb.left + k, cb.bottom - k, 1.4f, cc, 1.0f);
        }
        top += g.h + NTOAST_GAP;
    }
    ocg_gfx_end(g_nt_win.g);
    ocg_draw_txt_target_set(prev);
}

/* What OpenChime's own notification window holds, as the harness records it:
 * a window of its own is out of the main window's tree, so the stack's channels
 * (top first) and the newest's words are told each time it changes. */
void ocg_toasts_nt_report(void) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (!ocg_plat_harness_active()) return;
    char list[256] = "", t[256], b[512];
    size_t o = 0;
    for (int i = 0; i < g_n_nt && o + 24 < sizeof list; i++)
        o += (size_t)snprintf(list + o, sizeof list - o, "%s%llu", i ? "," : "", (unsigned long long)g_nt[i].channel_id);
    ocg_plat_harness_esc(g_n_nt ? g_nt[g_n_nt - 1].title : "", t, sizeof t);
    ocg_plat_harness_esc(g_n_nt ? g_nt[g_n_nt - 1].body : "", b, sizeof b);
    ocg_plat_harness_event("own_toasts", "\"channels\":[%s],\"title\":\"%s\",\"body\":\"%s\"", list, t, b);
#endif
}

void ocg_toasts_nt_tick(void) {
    if (!g_n_nt) return;
    ocg_toasts_nt_paint();                    /* cheap: three rects and two strings */
    uint64_t now = ocg_ui_now_ms();
    int changed = 0;
    for (int i = g_n_nt - 1; i >= 0; i--) {
        if (i == g_nt_hover) continue;
        if (now - g_nt[i].born < NTOAST_MS) continue;
        for (int k = i; k < g_n_nt - 1; k++) g_nt[k] = g_nt[k + 1];
        g_n_nt--; changed = 1;
    }
    if (!changed) return;
    ocg_toasts_nt_report();
    if (g_n_nt == 0) { if (g_nt_win.sdl) SDL_HideWindow(g_nt_win.sdl); }
    else { ocg_toasts_nt_layout(); ocg_toasts_nt_paint(); }
}

void ocg_toasts_draw_toasts(ocg_gfx *rt, float W, float H) {
    g_n_toast_hit = 0;
    float view_floor = g_toast_floor;
    g_toast_floor = 0;              /* this frame's: the next frame's view says again */
    if (!ocg_feedback_fb()->n) return;
    float pane_l = g_toast_area_r > g_toast_area_l ? g_toast_area_l : OCG_RAIL_W;
    float pane_r = g_toast_area_r > g_toast_area_l ? g_toast_area_r : W;
    float cw = OCG_UIS(420.0f);
    if (cw > pane_r - pane_l - 32) cw = pane_r - pane_l - 32;
    if (cw < OCG_UIS(200.0f)) cw = OCG_UIS(200.0f);
    /* An open dialog owns the middle of the window: the stack goes to the
     * window's bottom edge, centred under the card, whatever the preference --
     * centred because a footer's buttons sit at its right. Where the window is
     * too short for that the newest still shows, over the footer's empty middle
     * -- and it is clicked before the dialog is, so it can always be closed. */
    int dialog = ocg_modal_card().right > ocg_modal_card().left;
    if (dialog) { pane_l = 0; pane_r = W; }
    float left = dialog || ocg_prefs_pref_toastpos() == OCG_TOASTPOS_BOTTOM_CENTRE ? (pane_l + pane_r - cw) / 2
                                                                     : W - cw - 20;
    int down = !dialog && ocg_prefs_pref_toastpos() == OCG_TOASTPOS_TOP_RIGHT;  /* stacks downward from the top */
    /* Above the composer where there is one; at the bottom of the window where
     * the view has none (a list, a report), or a dialog covers it. */
    /* ...above a view's own row of controls (the call view's), where it has one. */
    float floor_y = dialog ? H - OCG_UIS(4.0f)
                  : view_floor > 0 ? view_floor
                  : ocg_composer_ed_box().right > ocg_composer_ed_box().left ? H - ocg_emoji_composer_h() : H - OCG_UIS(12.0f);
    /* Top right starts under the tab strip and any banner, never over them. */
    float top_y = g_toast_area_t > OCG_EMOJI_HEADER_H ? g_toast_area_t : OCG_EMOJI_HEADER_H;
    float ceil_y = dialog ? ocg_modal_card().bottom + TOAST_GAP : top_y;
    float edge = down ? top_y + OCG_UIS(12.0f) : dialog ? floor_y : floor_y - TOAST_GAP;
    uint32_t hover = 0;
    for (int k = ocg_feedback_fb()->n - 1; k >= 0; k--) {                    /* newest at the edge */
        const ocp_fb_toast *t = &ocg_feedback_fb()->t[k];
        uint32_t tint = t->kind == OCP_FB_FAILED ? OCG_COL_DANGER
                      : t->kind == OCP_FB_CONFIRM || t->kind == OCP_FB_NOTICE ? OCG_COL_ONLINE : OCG_COL_NOTICE;
        int icon = t->kind == OCP_FB_FAILED ? OCP_ICON_ALERT
                 : t->kind == OCP_FB_CONFIRM || t->kind == OCP_FB_NOTICE ? OCP_ICON_CHECK
                 : t->kind == OCP_FB_UNDO ? OCP_ICON_UNDO : OCP_ICON_INFO;
        float aw = t->action[0] ? ocg_draw_text_width(t->action, ocg_draw_meta()) + OCG_UIS(24.0f) : 0;
        float tl = left + OCG_UIS(40.0f), tr = left + cw - OCG_UIS(36.0f) - (aw ? aw + OCG_UIS(8.0f) : 0);
        float th = ocg_draw_text_height(t->text, ocg_draw_meta_w(), tr - tl);
        float h = th + OCG_UIS(22.0f);
        if (h < OCG_UIS(44.0f)) h = OCG_UIS(44.0f);
        ocg_rectf r = down ? ocg_draw_rf(left, edge, left + cw, edge + h) : ocg_draw_rf(left, edge - h, left + cw, edge);
        /* Never over the header, the tabs or the composer, nor a dialog's card --
         * except the newest, when a dialog leaves no room for even one. */
        if (down ? r.bottom > floor_y : r.top < (dialog && k == ocg_feedback_fb()->n - 1 ? OCG_EMOJI_HEADER_H : ceil_y)) break;
        ocg_draw_fill_round_a(rt, ocg_draw_rf(r.left, r.top + 2, r.right, r.bottom + 3), OCG_R_CONTROL, 0x000000, 0.10f);  /* soft shadow */
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, t->kind == OCP_FB_FAILED ? OCG_COL_DANGER : OCG_COL_BORDER, 1.0f);
        ocg_draw_lucide(rt, icon, ocg_draw_rf(left + OCG_UIS(14.0f), r.top + (h - OCG_UIS(18.0f)) / 2, left + OCG_UIS(32.0f),
                                 r.top + (h + OCG_UIS(18.0f)) / 2), tint);
        ocg_draw_text(rt, t->text, ocg_draw_meta_w(), ocg_draw_rf(tl, r.top + (h - th) / 2, tr, r.top + (h + th) / 2), OCG_COL_TEXT);
        ocg_rectf cl = ocg_draw_rf(r.right - OCG_UIS(30.0f), r.top + (h - OCG_UIS(22.0f)) / 2, r.right - OCG_UIS(8.0f),
                      r.top + (h + OCG_UIS(22.0f)) / 2);
        int on_close = ocg_draw_in_rect(cl, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (on_close) ocg_draw_fill_round(rt, cl, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_lucide(rt, OCP_ICON_CLOSE, ocg_draw_rf(cl.left + 4, cl.top + 4, cl.right - 4, cl.bottom - 4), OCG_COL_MUTED);
        ocg_rectf ab = ocg_draw_rf(0, 0, 0, 0);
        if (aw) {
            ab = ocg_draw_rf(cl.left - OCG_UIS(8.0f) - aw, r.top + (h - OCG_UIS(26.0f)) / 2, cl.left - OCG_UIS(8.0f),
                    r.top + (h + OCG_UIS(26.0f)) / 2);
            int hot = ocg_draw_in_rect(ab, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, ab, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, ab, OCG_R_CONTROL, OCG_COL_ACCENT, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, t->action, ocg_draw_meta(), ab, OCG_COL_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        }
        if (g_n_toast_hit < OCP_FB_TOASTS) {
            g_toast_hit[g_n_toast_hit].id = t->id;
            g_toast_hit[g_n_toast_hit].card = r;
            g_toast_hit[g_n_toast_hit].close = cl;
            g_toast_hit[g_n_toast_hit].action = ab;
            g_n_toast_hit++;
        }
        if (ocg_draw_in_rect(r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) hover = t->id;
        edge = down ? r.bottom + TOAST_GAP : r.top - TOAST_GAP;
    }
    ocp_fb_hold(ocg_feedback_fb(), hover, ocg_feedback_now());
}

int ocg_toasts_toast_click(int x, int y) {
    for (int i = 0; i < g_n_toast_hit; i++) {
        uint32_t id = g_toast_hit[i].id;
        const ocp_fb_toast *t = ocp_fb_find(ocg_feedback_fb(), id);
        if (!t) continue;
        if (ocg_draw_in_rect(g_toast_hit[i].action, x, y)) {
            int act = t->action_id;
            ocp_fb_dismiss(ocg_feedback_fb(), id);
            ocg_ui_toast_action_run(act);
            return 1;
        }
        if (ocg_draw_in_rect(g_toast_hit[i].close, x, y)) { ocp_fb_dismiss(ocg_feedback_fb(), id); return 1; }
        if (ocg_draw_in_rect(g_toast_hit[i].card, x, y)) return 1;
    }
    return 0;
}

/* This component's state, as the other components reach it. */
const ocg_toast_hit *ocg_toasts_toast_hit(void) { return g_toast_hit; }
int  ocg_toasts_n_toast_hit(void) { return g_n_toast_hit; }
ocg_window *ocg_toasts_nt_win(void) { return &g_nt_win; }
ocg_nt *ocg_toasts_nt(void) { return g_nt; }
int  ocg_toasts_n_nt(void) { return g_n_nt; }
void ocg_toasts_n_nt_set(int n) { g_n_nt = n; }
void ocg_toasts_nt_hover_set(int i) { g_nt_hover = i; }
void ocg_toasts_nt_close_hover_set(int i) { g_nt_close_hover = i; }
void ocg_toasts_toast_area_l_set(float x) { g_toast_area_l = x; }
void ocg_toasts_toast_area_r_set(float x) { g_toast_area_r = x; }
void ocg_toasts_toast_area_t_set(float y) { g_toast_area_t = y; }
float ocg_toasts_toast_floor(void) { return g_toast_floor; }
void  ocg_toasts_toast_floor_set(float y) { g_toast_floor = y; }
