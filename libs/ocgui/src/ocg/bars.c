/* The floating bars: the recording bar and the screen-share bar. */

#include "ocg/bars.h"
#include "ocg/crash.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/menu.h"
#include "ocg/msgtext.h"
#include "ocg/ui.h"

/* The two bars share one shape: a line of text and one or two buttons, drawn
 * with the app's own primitives in a small always-on-top window. */
#define BAR_H 60.0f

typedef struct { const char *label; int enabled; const char *aid; uint64_t tok; } bar_btn;

static int bar_open(ocg_window *w, const char *title, float wdip, SDL_DisplayID disp);
static void bar_close(ocg_window *w);

/* The sdltext sink, in capture mode: st_draw hands premultiplied-BGRA pixels
 * here, we make a texture and either draw it now or hand it to the text cache.
 * One slot — the UI thread draws one layout at a time. */
/* Declared here: the notification window
 * (below) needs the shell's oc_win *to restore it, and is defined earlier. */
static ocg_window  g_main_win;

static ocg_window *g_main = &g_main_win;

static char     g_share_id[OCG_BARS_SHARE_ID_CAP];

static char     g_share_name[OCG_BARS_SHARE_NAME_CAP];

static ocg_window   g_sharebar;

static ocg_window   g_shareborder;

/* What the viewers draw, over what is shared (CALLS.md §6.10). */
static ocg_window   g_shareover;

static int      g_shareover_no;         /* it cannot be kept out of the capture: not shown for this share */

static int      g_shareover_drawn;      /* how many strokes are on it */

#if defined(OC_HARNESS)
static SDL_Surface *g_shareover_shot;
#endif

static int      g_sharebar_excluded;

static ocv_recorder *g_rec;

static int          g_rec_phase;

static uint64_t    g_rec_count_at;           /* when the countdown started */

static ocg_window       g_recbar;           /* the recording bar, while a screen records */

static int          g_recbar_excluded;  /* ... and kept out of the capture */

/* ---- the recording bar ------------------------------------------------------
 *
 * While a screen records, the card steps aside so the screen can be used, and
 * this small always-on-top window stands in for it: what is happening, the time,
 * and Stop and Discard, drawn with the app's own primitives (bar_paint) in a
 * window of its own (bar_open). Windows that can keep a window out of a capture
 * keep this one out (oc_plat_window_capture_exclude: WDA_EXCLUDEFROMCAPTURE,
 * Windows 10 2004 and later); elsewhere it appears in the recording, which the
 * docs say (REQ-166). */
static char g_recbar_line[96];

static int  g_recbar_stop_on = 1;

static ocg_rectf g_bar_btn_r[2][2];      /* [bar][button]: 0 the recording bar, 1 the share bar */

static int   g_bar_hover[2] = { -1, -1 };

/* The screen rectangle of what is shared: the platform knows its monitors by
 * the place the capture backend lists them, and its windows by handle. */
static int share_target_rect(SDL_Rect *out) {
    return ocg_plat_share_rect(g_share_id, &out->x, &out->y, &out->w, &out->h);
}

/* The green frame: a click-through window the size of what is shared, drawn
 * as a border with the inside clear. */
static void shareborder_paint(void) {
    if (!g_shareborder.g) return;
    int pw, ph; SDL_GetWindowSizeInPixels(g_shareborder.sdl, &pw, &ph);
    SDL_SetRenderDrawBlendMode(g_shareborder.ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(g_shareborder.ren, 0, 0, 0, 0);
    SDL_RenderClear(g_shareborder.ren);
    SDL_SetRenderDrawColor(g_shareborder.ren, 0x2B, 0xAC, 0x76, 0xFF);
    int t = OCG_PX(4);
    SDL_FRect r[4] = { { 0, 0, (float)pw, (float)t }, { 0, (float)(ph - t), (float)pw, (float)t },
                       { 0, 0, (float)t, (float)ph }, { (float)(pw - t), 0, (float)t, (float)ph } };
    SDL_RenderFillRects(g_shareborder.ren, r, 4);
    SDL_RenderPresent(g_shareborder.ren);
}

void ocg_bars_shareborder_place(void) {
    if (!g_shareborder.sdl) return;
    SDL_Rect r;
    if (!share_target_rect(&r)) { SDL_HideWindow(g_shareborder.sdl); return; }
    SDL_SetWindowPosition(g_shareborder.sdl, r.x, r.y);
    SDL_SetWindowSize(g_shareborder.sdl, r.w, r.h);
    SDL_ShowWindow(g_shareborder.sdl);
    shareborder_paint();
}

/* ---- what the viewers draw, over the share (CALLS.md §6.10) ----------------- */

/* The palette, by the drawer's place in the call. */
static const uint32_t DRAW_COLOURS[OCC_STROKE_COLOURS] = {
    0xFF4D4D, 0xFFB020, 0x3DDC84, 0x33B5FF, 0xB46CFF, 0xFF6EC7, 0x00D1C1, 0xFFFFFF,
};

void ocg_bars_strokes_draw(ocg_gfx *rt, const occ_stroke *st, int n, uint64_t now, ocg_gfx_rect pic, float width) {
    static occ_stroke_seg seg[OCC_STROKE_PTS_MAX];
    for (int i = 0; i < n; i++) {
        float a;
        int k = occ_stroke_segs(&st[i], now, pic.x, pic.y, pic.w, pic.h, seg, OCC_STROKE_PTS_MAX, &a);
        for (int j = 0; j < k; j++)
            ocg_gfx_line(rt, seg[j].x0, seg[j].y0, seg[j].x1, seg[j].y1, width, DRAW_COLOURS[st[i].colour % OCC_STROKE_COLOURS], a);
    }
}

static void shareover_close(void) {
    if (g_shareover.g) ocg_gfx_destroy(g_shareover.g);
    if (g_shareover.ren) SDL_DestroyRenderer(g_shareover.ren);
    if (g_shareover.sdl) SDL_DestroyWindow(g_shareover.sdl);
    memset(&g_shareover, 0, sizeof g_shareover);
    g_shareover_drawn = 0;
}

/* Made as the green frame is. Only where it is kept out of the capture: shown
 * otherwise, the marks would be in the picture the viewers draw on. */
static int shareover_open(void) {
    if (g_shareover.sdl) return 1;
    if (g_shareover_no || !ocg_plat_own_windows()) return 0;
    g_shareover.sdl = SDL_CreateWindow("", 1, 1, SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALWAYS_ON_TOP |
                                       SDL_WINDOW_TRANSPARENT | SDL_WINDOW_NOT_FOCUSABLE |
                                       SDL_WINDOW_UTILITY | SDL_WINDOW_HIDDEN);
    if (g_shareover.sdl) {
        ocg_plat_window_click_through(g_shareover.sdl, 1);
        if (ocg_plat_window_capture_exclude(g_shareover.sdl, 1)) g_shareover.ren = SDL_CreateRenderer(g_shareover.sdl, NULL);
    }
    g_shareover.g = g_shareover.ren ? ocg_gfx_create(g_shareover.ren) : NULL;
    if (!g_shareover.g) { shareover_close(); g_shareover_no = 1; }
    ocg_crash_crumb("shareover open shown=%d", !g_shareover_no);
    return !g_shareover_no;
}

void ocg_bars_shareover_tick(int on, const occ_stroke *st, int n, uint64_t now) {
    if (!on) { shareover_close(); return; }
    if (!shareover_open()) return;
    SDL_Rect r;
    if (!share_target_rect(&r)) { SDL_HideWindow(g_shareover.sdl); return; }
    int w = 0, h = 0, shown = !(SDL_GetWindowFlags(g_shareover.sdl) & SDL_WINDOW_HIDDEN);
    SDL_GetWindowSize(g_shareover.sdl, &w, &h);
    SDL_SetWindowPosition(g_shareover.sdl, r.x, r.y);
    if (w != r.w || h != r.h) SDL_SetWindowSize(g_shareover.sdl, r.w, r.h);
    if (!shown) SDL_ShowWindow(g_shareover.sdl);
    /* Drawn while there is something on it, once more to clear it, and when it
     * is new or has changed size. */
    if (!n && !g_shareover_drawn && shown && w == r.w && h == r.h) return;
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(g_shareover.sdl, &pw, &ph);
    SDL_SetRenderDrawColor(g_shareover.ren, 0, 0, 0, 0);
    SDL_RenderClear(g_shareover.ren);
    ocg_bars_strokes_draw(g_shareover.g, st, n, now, (ocg_gfx_rect){ 0, 0, (float)pw, (float)ph }, (float)OCG_PX(3));
#if defined(OC_HARNESS)
    if (ocg_plat_harness_active()) {            /* the frame as drawn, before it is shown */
        SDL_DestroySurface(g_shareover_shot);
        SDL_Surface *sf = SDL_RenderReadPixels(g_shareover.ren, NULL);
        g_shareover_shot = sf ? SDL_ConvertSurface(sf, SDL_PIXELFORMAT_RGBA32) : NULL;
        SDL_DestroySurface(sf);
    }
#endif
    SDL_RenderPresent(g_shareover.ren);
    g_shareover_drawn = n;
}

int ocg_bars_shareover_strokes(void) {
    return !g_shareover.sdl || (SDL_GetWindowFlags(g_shareover.sdl) & SDL_WINDOW_HIDDEN) ? -1 : g_shareover_drawn;
}

#if defined(OC_HARNESS)
const SDL_Surface *ocg_bars_shareover_shot(void) { return g_shareover.sdl ? g_shareover_shot : NULL; }
#endif

void ocg_bars_sharebar_open(ocg_window *owner) {
    (void)owner;
    SDL_Rect tr; SDL_DisplayID disp = 0;
    if (share_target_rect(&tr)) disp = SDL_GetDisplayForRect(&tr);
    if (!bar_open(&g_sharebar, "OpenChime \xE2\x80\x94 sharing", 360.0f, disp)) return;
    g_sharebar_excluded = ocg_plat_window_capture_exclude(g_sharebar.sdl, 1);
    ocg_bars_sharebar_paint();
    g_shareborder.sdl = SDL_CreateWindow("", 1, 1, SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALWAYS_ON_TOP |
                                         SDL_WINDOW_TRANSPARENT | SDL_WINDOW_NOT_FOCUSABLE |
                                         SDL_WINDOW_UTILITY | SDL_WINDOW_HIDDEN);
    if (g_shareborder.sdl) {
        g_shareborder.ren = SDL_CreateRenderer(g_shareborder.sdl, NULL);
        g_shareborder.g = NULL;
        ocg_plat_window_click_through(g_shareborder.sdl, 1);
        ocg_plat_window_capture_exclude(g_shareborder.sdl, 1);
        if (g_shareborder.ren) g_shareborder.g = (ocg_gfx *)1;   /* a marker: it draws with the renderer directly */
        ocg_bars_shareborder_place();
    }
    ocg_crash_crumb("sharebar open excluded=%d", g_sharebar_excluded);
}

void ocg_bars_sharebar_close(void) {
    bar_close(&g_sharebar);
    shareover_close();
    g_shareover_no = 0;
    if (g_shareborder.sdl) {
        if (g_shareborder.ren) SDL_DestroyRenderer(g_shareborder.ren);
        SDL_DestroyWindow(g_shareborder.sdl);
        memset(&g_shareborder, 0, sizeof g_shareborder);
    }
}

int ocg_bars_bar_ix(const ocg_window *w) { return w == &g_sharebar ? 1 : 0; }

static ocg_acc_item g_bar_pub[2][2];
static int          g_bar_pub_n[2];
static char         g_bar_pub_line[2][96];

int ocg_bars_published(int ix, const ocg_acc_item **items, const char **line) {
    ocg_window *w = ix ? ocg_bars_sharebar() : ocg_bars_recbar();
    if (ix < 0 || ix > 1 || !w || !w->sdl) return 0;
    if (items) *items = g_bar_pub[ix];
    if (line) *line = g_bar_pub_line[ix];
    return g_bar_pub_n[ix];
}

static void bar_paint(ocg_window *w, const char *line, const bar_btn *btns, int n) {
    if (!w->g) return;
    int ix = ocg_bars_bar_ix(w);
    int prev = ocg_draw_txt_target();
    ocg_draw_txt_target_set(ix ? OCG_TXT_TARGET_SHAREBAR : OCG_TXT_TARGET_RECBAR);
    ocg_draw_gfx_for()[ocg_draw_txt_target()] = w->g;
    int pw, ph; SDL_GetWindowSizeInPixels(w->sdl, &pw, &ph);
    float W = OCG_DIPF(pw), H = OCG_DIPF(ph);
    ocg_gfx_set_scale(w->g, (float)ocg_ui_dpi() / 96.0f);
    ocg_gfx_begin(w->g, OCG_COL_SIDEBAR);
    float bw = ix ? 110.0f : 80.0f, bh = 28.0f, pad = 10.0f;
    float x = W - pad;
    for (int i = n - 1; i >= 0; i--) {
        ocg_rectf r = ocg_draw_rf(x - bw, (H - bh) / 2, x, (H + bh) / 2);
        g_bar_btn_r[ix][i] = r;
        int hot = g_bar_hover[ix] == i && btns[i].enabled;
        ocg_draw_fill_round(w->g, r, OCG_R_CONTROL, i == 0 ? (hot ? OCG_COL_ACCENT_DIM : OCG_COL_ACCENT) : (hot ? OCG_COL_HOVER : OCG_COL_INPUT));
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(w->g, btns[i].label, ocg_draw_ui(), ocg_draw_rf(r.left, r.top + 5, r.right, r.bottom),
                  !btns[i].enabled ? OCG_COL_FAINT : i == 0 ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        x -= bw + pad;
    }
    for (int i = n; i < 2; i++) g_bar_btn_r[ix][i] = ocg_draw_rf(0, 0, 0, 0);
    ocg_draw_text(w->g, line, ocg_draw_ui(), ocg_draw_rf(pad, (H - 20) / 2, x, (H + 20) / 2), OCG_COL_TEXT);
    ocg_gfx_end(w->g);
    ocg_draw_txt_target_set(prev);
    /* The same line and buttons, as the bar window's own accessibility tree
     * (REQ-269, REQ-290): what a screen reader reads and presses. A
     * switched-off button goes without its token. */
    ocg_acc_item items[2];
    memset(items, 0, sizeof items);
    for (int i = 0; i < n && i < 2; i++) {
        ocg_rectf r = g_bar_btn_r[ix][i];
        items[i].kind = OCG_ACC_BUTTON;
        items[i].l = OCG_PX(r.left); items[i].t = OCG_PX(r.top); items[i].r = OCG_PX(r.right); items[i].b = OCG_PX(r.bottom);
        snprintf(items[i].aid, sizeof items[i].aid, "%s", btns[i].aid);
        snprintf(items[i].name, sizeof items[i].name, "%s", btns[i].label);
        items[i].invoke = btns[i].enabled ? btns[i].tok : 0;
    }
    /* Kept for the harness, which reads the app's own tree, not the system's. */
    g_bar_pub_n[ix] = n < 2 ? n : 2;
    for (int i = 0; i < g_bar_pub_n[ix]; i++) g_bar_pub[ix][i] = items[i];
    snprintf(g_bar_pub_line[ix], sizeof g_bar_pub_line[ix], "%s", line ? line : "");
    ocg_a11y_bar_publish(w->sdl, ix ? "sharebar" : "recbar",
                        ix ? "OpenChime \xE2\x80\x94 sharing" : "OpenChime \xE2\x80\x94 recording", line, items, n);
}

void ocg_bars_recbar_paint(void) {
    if (!g_recbar.sdl) return;
    bar_btn b[2] = { { g_rec_phase == OCG_REC_COUNTDOWN ? "Cancel" : "Stop", g_recbar_stop_on, "recbar.stop", OCG_ATOK(OCG_AT_VIDEO, OCG_VMC_STOP) },
                     { "Discard", 1, "recbar.discard", OCG_ATOK(OCG_AT_VIDEO, OCG_VMC_DISCARD) } };
    bar_paint(&g_recbar, g_recbar_line, b, 2);
}

void ocg_bars_sharebar_paint(void) {
    if (!g_sharebar.sdl) return;
    char line[200];
    snprintf(line, sizeof line, "You're sharing %s", g_share_name[0] ? g_share_name : "your screen");
    bar_btn b[1] = { { "Stop sharing", 1, "sharebar.stop", OCG_ATOK(OCG_AT_MENU, OCG_CC_SHARE_STOP) } };
    bar_paint(&g_sharebar, line, b, 1);
}

/* Open a bar at the top centre of the work area of `disp` (0: the main
 * window's display). */
static int bar_open(ocg_window *w, const char *title, float wdip, SDL_DisplayID disp) {
    if (w->sdl) return 1;
    /* No second window on the web (WEB.md): a page has one canvas, and the
     * bars' controls are the call view's and the recorder card's as well. */
    if (!ocg_plat_own_windows()) return 0;
    if (!disp) disp = g_main && g_main->sdl ? SDL_GetDisplayForWindow(g_main->sdl) : 0;
    if (!disp) disp = SDL_GetPrimaryDisplay();
    SDL_Rect wa = { 0, 0, 1280, 720 };
    SDL_GetDisplayUsableBounds(disp, &wa);
    int pw = OCG_PX(wdip), ph = OCG_PX(BAR_H);
    w->sdl = SDL_CreateWindow(title, pw, ph, SDL_WINDOW_ALWAYS_ON_TOP | SDL_WINDOW_UTILITY | SDL_WINDOW_HIDDEN);
    if (!w->sdl) return 0;
    SDL_SetWindowPosition(w->sdl, wa.x + (wa.w - pw) / 2, wa.y + OCG_PX(12));
    w->ren = SDL_CreateRenderer(w->sdl, NULL);
    w->g = w->ren ? ocg_gfx_create(w->ren) : NULL;
    if (!w->g) { if (w->ren) SDL_DestroyRenderer(w->ren); SDL_DestroyWindow(w->sdl); memset(w, 0, sizeof *w); return 0; }
    SDL_ShowWindow(w->sdl);
    return 1;
}

static void bar_close(ocg_window *w) {
    if (!w->sdl) return;
    int ix = ocg_bars_bar_ix(w);
    ocg_a11y_bar_close(w->sdl);
    ocg_draw_gfx_for()[ix ? OCG_TXT_TARGET_SHAREBAR : OCG_TXT_TARGET_RECBAR] = NULL;
    ocg_draw_txt_drop_target(ix ? OCG_TXT_TARGET_SHAREBAR : OCG_TXT_TARGET_RECBAR);
    if (w->g) ocg_gfx_destroy(w->g);
    if (w->ren) SDL_DestroyRenderer(w->ren);
    SDL_DestroyWindow(w->sdl);
    memset(w, 0, sizeof *w);
    g_bar_hover[ix] = -1;
}

void ocg_bars_recbar_open(ocg_window *owner) {
    (void)owner;
    if (!bar_open(&g_recbar, "OpenChime \xE2\x80\x94 recording", 380.0f, 0)) return;
    /* Windows that can keep a window out of a capture keep this one out;
     * elsewhere it appears in the recording, which the docs say (REQ-166). */
    g_recbar_excluded = ocg_plat_window_capture_exclude(g_recbar.sdl, 1);
    g_recbar_line[0] = '\0';
    ocg_bars_recbar_paint();
    ocg_crash_crumb("recbar open excluded=%d", g_recbar_excluded);
}

void ocg_bars_recbar_close(void) {
    bar_close(&g_recbar);
    g_recbar_line[0] = '\0';
}

void ocg_bars_recbar_update(void) {
    if (!g_recbar.sdl) return;
    char line[96] = "";
    if (g_rec_phase == OCG_REC_COUNTDOWN) {
        int left = 3 - (int)((ocg_ui_now_ms() - g_rec_count_at) / 1000);
        snprintf(line, sizeof line, "Recording in %d\xE2\x80\xA6", left < 1 ? 1 : left);
    } else if (g_rec_phase == OCG_REC_RECORDING && g_rec) {
        ocv_rec_status st; ocv_recorder_status(g_rec, &st);
        char e[16], c[16];
        oca_model_format_duration(st.elapsed_ms, e, sizeof e);
        oca_model_format_duration(st.cap_ms, c, sizeof c);
        snprintf(line, sizeof line, "\xE2\x97\x8F Recording  %s / %s", e, c);
    } else if (g_rec_phase == OCG_REC_FINISHING) {
        snprintf(line, sizeof line, "Finishing\xE2\x80\xA6");
    }
    int on = g_rec_phase != OCG_REC_FINISHING;
    if (strcmp(line, g_recbar_line) == 0 && on == g_recbar_stop_on) return;
    snprintf(g_recbar_line, sizeof g_recbar_line, "%s", line);
    g_recbar_stop_on = on;
    ocg_bars_recbar_paint();
}

/* This component's state, as the other components reach it. */
ocg_window *ocg_bars_main(void) { return g_main; }
char *ocg_bars_share_id(void) { return g_share_id; }
char *ocg_bars_share_name(void) { return g_share_name; }
ocg_window *ocg_bars_sharebar(void) { return &g_sharebar; }
ocg_window *ocg_bars_shareborder(void) { return &g_shareborder; }
ocv_recorder *ocg_bars_rec(void) { return g_rec; }
void          ocg_bars_rec_set(ocv_recorder *rec) { g_rec = rec; }
int  ocg_bars_rec_phase(void) { return g_rec_phase; }
void ocg_bars_rec_phase_set(int phase) { g_rec_phase = phase; }
uint64_t ocg_bars_rec_count_at(void) { return g_rec_count_at; }
void     ocg_bars_rec_count_at_set(uint64_t at_ms) { g_rec_count_at = at_ms; }
ocg_window *ocg_bars_recbar(void) { return &g_recbar; }
int  ocg_bars_recbar_stop_on(void) { return g_recbar_stop_on; }
ocg_rectf (*ocg_bars_bar_btn_r(void))[2] { return g_bar_btn_r; }
int *ocg_bars_bar_hover(void) { return g_bar_hover; }
