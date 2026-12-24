/* Calls: the call view and page, the strip and the sidebar's section, New Call
 * and pre-join, cameras and screen sharing, encrypted DMs, and the call
 * engine's devices (CALLS.md). */

#include "ocg/calls.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/platform.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/notify.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"
#include "ocg/ui.h"
#include "ocvo/calltr.h"

#define CC_MAX_DEV   16

#define CC_MAX_CONV  40

_Static_assert((int)OCG_CC_LAST < OCG_PD_FIRST, "a call command has a private conversation's number");

#define PD_TRUST   2552

#define PD_FORGET  2555

/* Screen sharing (REQ-161, CALLS.md §6): what this device shares, and the picture of
 * what someone else does. */
#define CC_MAX_SRC 24

/* Cameras in the call (REQ-160, CALLS.md §7): this device's, and the picture of
 * each person's. A picture is drawn where the person's card is -- or, in the
 * speaker layout and under a share, their large card or their tile in the strip
 * -- and the view takes only the cameras it draws (call_cam_subscribe). */
typedef struct { uint64_t uid; ocg_gfx_tex *tex; int tw, th; uint32_t seq; ocm_frame f; int fno, mirror; } cam_pic_t;

/* What this frame drew, for the subscription: each person's
 * card or tile, whether it showed their camera, and whether it was the large one. */
typedef struct { uint64_t uid; ocg_rectf r; int cam, big, fno; } cam_drawn;

/* The ring round someone speaking: not the green of the presence dot, which on
 * a face that is also online read as nothing changing. */
#define CALL_SPEAKING OCG_COL_ACCENT

/* The search's results, as drawn: a person, a group or a conversation. */
enum { NCR_USER = 0, NCR_GROUP, NCR_CONV };

typedef struct { int kind; uint64_t id; } nc_res;

static void call_page_region(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
static const char *cam_error_text(int err);
static void share_open_picker(ocg_window *hwnd);
static int share_begin(ocg_window *hwnd, const char *id, const char *name);
static void share_tick(ocg_window *hwnd);
static void tr_tick(ocg_window *hwnd, const oca_model *m);

static occ_call_engine *g_call_engine;       /* one: there is one microphone */

static uint64_t        g_call_view_id;      /* OCG_VIEW_CALL shows this call; 0 while one starts */

static uint64_t        g_cpage_id;          /* OCG_VIEW_CALLPAGE shows this call's page */

static uint64_t        g_rec_ack_id;        /* joined after the notice: acknowledged once gated */

static float           g_home_scroll;

static float           g_cpage_scroll;

static int             g_home_split;        /* the Calls panel had its page beside the list */

static uint64_t        g_callback_id;       /* Call back: its page asked for, the picker opened from it */

static uint64_t        g_card_play_id;      /* a summary card's Play: its page asked for, then played */

static ocg_field          *g_cpick_subject;     /* the picker's subject */

static ocg_field          *g_cpick_q;           /* ...and its search */

static uint64_t g_pj_id;             /* ...for this call */

static int      g_pj_mic = 1;   /* join with the microphone on, the camera on */

static int      g_pj_cam;

static uint64_t g_pj_apply_id;       /* joined from it: its choices applied once in */

static int      g_pj_apply_mute;

static int      g_pj_apply_cam;

static int             g_n_sb_live;

static ocg_rectf g_self_tile;                  /* the small self-view, as drawn */

static ocv_audio_device g_call_mics[CC_MAX_DEV];

static ocv_audio_device g_call_spks[CC_MAX_DEV];

static int             g_call_nmics;

static int             g_call_nspks;

static int             g_call_ptt;          /* the talk key is held, in a call */

static uint64_t        g_call_start_pending;/* a start waiting on the member list */

static uint64_t        g_cpick_from;        /* ...for a call from this conversation, 0 from Calls home */

static int             g_cpick_invite;      /* ...to invite more, rather than to start */

static uint64_t        g_cpick_uid[OCG_CC_MAX_PICK];

static uint8_t         g_cpick_on[OCG_CC_MAX_PICK];

static int             g_cpick_n;

static uint64_t        g_call_convs[CC_MAX_CONV];    /* the "+" menu's conversations */

static ocg_rectf           g_call_hdr_btn;

static ocg_rectf           g_calls_plus;

static ocg_rectf           g_cstrip;

static ocg_rectf           g_cstrip_mute;

static ocg_rectf           g_cstrip_leave;

static ocg_call_rows g_call_rows[8];

static int             g_n_call_rows;

static int             g_call_settings;     /* the call's settings panel is open */

static int             g_call_start_ok;     /* a start's confirmation said yes (ocg_calls_call_start_confirmed) */

static ocg_rectf           g_call_mute_btn;     /* the call view's Mute, for its tip */

static uint32_t        g_call_err_seq;      /* the refusal last seen arrive, and when */

static uint64_t       g_call_err_at;

static uint64_t g_pdm_ask_peer;

static char    *g_pdm_ask_text;

static ocv_capture_device g_share_srcs[CC_MAX_SRC];   /* the picker's screens and windows */

static int      g_share_nsrcs;

static int      g_share_on;              /* this device asked to share and has not stopped */

static int      g_share_full;        /* the viewer's full screen and 1:1 */

static int      g_share_actual;

static float    g_share_sx;  /* the 1:1 picture's scroll */

static float    g_share_sy;

static ocg_gfx_tex *g_share_tex;

static int      g_share_tw;

static int      g_share_th;

static uint32_t g_share_seq;

static uint32_t g_share_fno;

static ocm_frame g_share_frame;

static uint8_t *g_share_px;

static size_t   g_share_pxcap;

static cam_pic_t g_cam_pics[OCW_MAX_CALL_PARTICIPANTS];

static uint8_t *g_cam_px;

static size_t   g_cam_pxcap;

static int      g_cam_on;                /* this device's camera: turned on and not stopped */

static uint64_t g_call_speaker;          /* who the speaker layout shows large */

static cam_drawn g_cam_drawn[OCW_MAX_CALL_PARTICIPANTS];

static int      g_n_cam_drawn;

static ocv_capture_device g_cams[CC_MAX_DEV];   /* the cameras the picker lists */

static int      g_ncams;

static int      g_cam_err;               /* why the camera last stopped, an OC_CAP_*, 0 none */

static uint64_t g_cam_err_until;         /* say so until then */

/* Whose cameras the view last asked for, in which call: sent again only when
 * what it draws changes. */
static uint64_t g_cam_sub_call;

static int      g_cam_sub_all = 1;

static int      g_cam_sub_n;

static uint64_t g_cam_sub[OCW_MAX_CALL_PARTICIPANTS];

static uint64_t g_share_seen;            /* the sharer last told about */

static ocg_rectf    g_share_stage;
static ocg_rectf    g_share_pic;          /* where the picture itself is drawn: what strokes map onto */

/* Drawing on the share (CALLS.md §6.10): the stroke being drawn, its points not
 * yet sent, and when "Drawing is off" was last said to someone who tried. */
static int      g_draw_on;
static uint32_t g_draw_id;
static uint16_t g_draw_x[OCC_STROKE_MAX_PTS], g_draw_y[OCC_STROKE_MAX_PTS];
static int      g_draw_n;
static uint64_t g_draw_off_ms;

static uint64_t g_share_err_until;      /* say that sharing failed until then */

static int      g_share_pick_pending;    /* Ctrl+Shift+S away from the call: pick once it is drawn */

static int g_cam_pics_held;               /* a picture of someone has been kept */

static float g_home_scroll_max;

static ocg_rectf g_home_list;                 /* the list column, for the wheel */

static uint64_t g_home_more_asked;        /* the oldest call older ones were asked before */

static int g_home_filter;                 /* 0 all, 1 joined, 2 missed */

static float g_cpage_scroll_max;

static char g_page_heads[160];             /* the page's sections, in the order drawn */

static ocv_recorder *g_ncprev;              /* the preview: camera and microphone */

static int g_nc_btn_from;     /* New Call's controls among the call's buttons */

static int g_nc_btn_to;

static ocg_gfx_tex     *g_nc_tex;

static uint8_t     *g_nc_px;

static size_t       g_nc_pxcap;

static int          g_nc_tw;

static int          g_nc_th;

static int          g_nc_err;

static int          g_nc_level;

/* A microphone's level as its bar shows it, 0..1. A driven client's is half when
 * anything is heard: the peak of whichever moment the frame falls on is not the
 * same twice. */
static float level_shown(int level) {
#ifdef OC_HARNESS
    return level > 0 ? 0.5f : 0.0f;
#else
    return (float)level / 32767.0f;
#endif
}

static uint64_t     g_nc_seq;

static char         g_cpick_msg[120];       /* why a pick was refused, said under the list */

static uint64_t     g_cpick_conv_pending;   /* a channel whose members are being fetched to add */

static nc_res g_nc_res[32];

static int g_n_nc_res;

void ocg_calls_call_rects_reset(void) {
    ocg_msgtext_n_call_btns_set(0);
    g_n_call_rows = 0;
    g_call_hdr_btn = g_calls_plus = g_cstrip = g_cstrip_mute = g_cstrip_leave = ocg_draw_rf(0, 0, 0, 0);
    g_call_mute_btn = ocg_draw_rf(0, 0, 0, 0);
    g_share_stage = ocg_draw_rf(0, 0, 0, 0);
    g_n_cam_drawn = 0;
    ocg_msgtext_n_home_set(0);
    g_n_sb_live = 0;
    g_self_tile = ocg_draw_rf(0, 0, 0, 0);
    if (g_cpick_subject && !ocg_ui_cpick_open()) ocg_field_show(g_cpick_subject, 0);
    if (g_cpick_q && !ocg_ui_cpick_open()) ocg_field_show(g_cpick_q, 0);
}

/* The call the call view shows: the one this client is in, or as Calls home
 * lists it; NULL while a start is on its way. */
static const oca_call_view *view_call(const oca_model *m) {
    if (!m || !g_call_view_id) return NULL;
    if ((m->in_call || m->call_rejoining) && m->call.call_id == g_call_view_id) return &m->call;
    return oca_model_call(m, g_call_view_id);
}

/* ...or was, and is getting back in: the connection or the media path went
 * (PROTOCOL.md §5.17). `m->call` still says which call. */
static int call_back_here(const oca_model *m) {
    return m && m->call_rejoining && ocg_ui_call_client() == ocg_ui_client();
}

/* "Reconnecting to the call…", and when the next try waits on its backoff,
 * how long: "… next try in 8 s" (PROTOCOL.md §5.17). */
static void rejoin_line(const oca_model *m, char *out, size_t cap) {
    uint64_t now = ocg_ui_now_ms();
    if (m && m->call_rejoin_next_ms > now) {
        unsigned secs = (unsigned)((m->call_rejoin_next_ms - now + 999) / 1000);
        snprintf(out, cap, "Reconnecting\u2026 next try in %u s", secs);
    } else {
        snprintf(out, cap, "Reconnecting to the call\u2026");
    }
}

static void share_tex_drop(void) {
    if (g_share_tex) ocg_gfx_tex_destroy(g_share_tex);
    g_share_tex = NULL;
    g_share_tw = g_share_th = 0;
    ocv_frame_free(&g_share_frame);
}

/* The newest frame of someone else's share, uploaded when it changed. */
static void share_frame_update(void) {
    if (!ocg_draw_gfx() || !g_call_engine) return;
    int r = occ_call_engine_share_frame(g_call_engine, &g_share_frame, &g_share_seq, &g_share_fno);
    if (r < 0) { share_tex_drop(); return; }
    if (r == 0) return;
    int w = g_share_frame.width, h = g_share_frame.height;
    size_t want = (size_t)w * (size_t)h * 4u;
    if (g_share_pxcap < want) {
        uint8_t *p = realloc(g_share_px, want);
        if (!p) return;
        g_share_px = p; g_share_pxcap = want;
    }
    ocv_i420_to_bgra(&g_share_frame, g_share_px, w * 4);
    if (g_share_tex) ocg_gfx_tex_destroy(g_share_tex);
    g_share_tex = ocg_gfx_tex_create_text(ocg_draw_gfx(), g_share_px, w * 4, w, h);
    g_share_tw = g_share_tex ? w : 0; g_share_th = g_share_tex ? h : 0;
}

/* Whose share this client chose to see (REQ-161), 0 for whoever began last. */
static uint64_t g_share_pick;

/* Whether this client's own screen is among those shared. */
static int share_self(const oca_model *m) {
    for (int i = 0; ocg_ui_call_here(m) && i < m->call.n_sharers; i++) if (m->call.sharers[i] == m->user_id) return 1;
    return 0;
}

/* The others sharing, in the order they began; how many. */
static int share_others(const oca_model *m, uint64_t *out) {
    int n = 0;
    for (int i = 0; ocg_ui_call_here(m) && i < m->call.n_sharers; i++)
        if (m->call.sharers[i] != m->user_id) out[n++] = m->call.sharers[i];
    return n;
}

/* The share shown: the one chosen while that person shares, else whoever
 * began last who is not this client -- the rule the core tells the engine and
 * the relay by (oca_client_call_watch_share). 0 for none. */
static uint64_t share_other(const oca_model *m) {
    uint64_t o[OCW_MAX_CALL_SHARERS];
    int n = share_others(m, o);
    for (int i = 0; i < n; i++) if (o[i] == g_share_pick) return g_share_pick;
    return n ? o[n - 1] : 0;
}

/* The picture in `box`: fitted, or one screen pixel to one pixel and scrolled. */
static void draw_share_stage(ocg_gfx *rt, ocg_rectf box) {
    g_share_stage = box;
    ocg_draw_fill(rt, box, 0x000000);
    if (!g_share_tex) {
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        float cy = (box.top + box.bottom) / 2;
        ocg_draw_text(rt, "Waiting for the picture\u2026", ocg_draw_ui(), ocg_draw_rf(box.left + 16, cy - 10, box.right - 16, cy + 12), 0xC8C8C8);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        return;
    }
    float bw = box.right - box.left, bh = box.bottom - box.top, dw, dh, x, y;
    if (g_share_actual) {
        dw = OCG_DIPF(g_share_tw); dh = OCG_DIPF(g_share_th);
        float mx = dw > bw ? dw - bw : 0, my = dh > bh ? dh - bh : 0;
        if (g_share_sx > mx) g_share_sx = mx;
        if (g_share_sy > my) g_share_sy = my;
        if (g_share_sx < 0) g_share_sx = 0;
        if (g_share_sy < 0) g_share_sy = 0;
        x = dw > bw ? box.left - g_share_sx : box.left + (bw - dw) / 2;
        y = dh > bh ? box.top - g_share_sy : box.top + (bh - dh) / 2;
    } else {
        float sc = bw / (float)g_share_tw;
        if (bh / (float)g_share_th < sc) sc = bh / (float)g_share_th;
        dw = (float)g_share_tw * sc; dh = (float)g_share_th * sc;
        x = box.left + (bw - dw) / 2; y = box.top + (bh - dh) / 2;
    }
    ocg_gfx_clip_push(rt, ocg_draw_gr(box));
    ocg_gfx_tex_draw(rt, g_share_tex, ocg_draw_gr(ocg_draw_rf(x, y, x + dw, y + dh)), 0.0f, 1.0f);
    g_share_pic = ocg_draw_rf(x, y, x + dw, y + dh);
    /* What is drawn on it, each stroke in its drawer's colour, fading. */
    if (g_call_engine) {
        static occ_stroke st[OCC_STROKES_MAX];
        uint64_t now = 0;
        int n = occ_call_engine_strokes(g_call_engine, st, OCC_STROKES_MAX, &now);
        ocg_bars_strokes_draw(rt, st, n, now, ocg_draw_gr(g_share_pic), OCG_UIS(3));
        if (n) ocg_ui_invalidate();                 /* fading: drawn again until gone */
        /* How to draw on it, or that the sharer has turned drawing off -- said
         * plainly, for a while, to someone who just tried. A label on the
         * picture's corner, where the pointer is when it matters. */
        int dr = occ_call_engine_drawing(g_call_engine);
        int tried = !dr && g_draw_off_ms && ocg_ui_now_ms() - g_draw_off_ms < 3000;
        const char *hint = dr ? "Draw on it with the pointer" : tried ? "Drawing is off: the sharer turned it off" : "Drawing is off";
        if (tried) ocg_ui_invalidate();
        float hw = ocg_draw_text_width(hint, ocg_draw_meta()) + OCG_UIS(16);
        ocg_rectf hp = ocg_draw_rf(box.left + OCG_UIS(8), box.top + OCG_UIS(8), box.left + OCG_UIS(8) + hw, box.top + OCG_UIS(30));
        ocg_draw_fill_round_a(rt, hp, OCG_R_CONTROL, OCG_COL_BASE, 0.75f);
        ocg_draw_text(rt, hint, ocg_draw_meta(), ocg_draw_rf(hp.left + OCG_UIS(8), hp.top + OCG_UIS(3), hp.right, hp.bottom),
                      tried ? OCG_COL_AWAY : OCG_COL_TEXT);
    }
    ocg_gfx_clip_pop(rt);
}

/* This device's colour: its place among the call's people, round the palette. */
static uint8_t draw_colour(const oca_model *m) {
    for (uint16_t i = 0; m && i < m->call.n_parts; i++)
        if (m->call.parts[i] == m->user_id) return (uint8_t)(i % OCC_STROKE_COLOURS);
    return 0;
}

static void draw_flush(void) {
    if (g_draw_n && g_call_engine)
        occ_call_engine_stroke_send(g_call_engine, g_draw_id, draw_colour(ocg_ui_model()), g_draw_x, g_draw_y, g_draw_n);
    /* The next batch carries on from the last point, so the line has no gap. */
    if (g_draw_n) { g_draw_x[0] = g_draw_x[g_draw_n - 1]; g_draw_y[0] = g_draw_y[g_draw_n - 1]; g_draw_n = 1; }
}

static int draw_point(float px, float py) {
    float w = g_share_pic.right - g_share_pic.left, h = g_share_pic.bottom - g_share_pic.top;
    if (w <= 0 || h <= 0) return 0;
    float fx = (px - g_share_pic.left) / w, fy = (py - g_share_pic.top) / h;
    if (fx < 0) fx = 0;
    if (fx > 1) fx = 1;
    if (fy < 0) fy = 0;
    if (fy > 1) fy = 1;
    uint16_t nx = (uint16_t)(fx * 65535.0f + 0.5f), ny = (uint16_t)(fy * 65535.0f + 0.5f);
    if (g_draw_n && g_draw_x[g_draw_n - 1] == nx && g_draw_y[g_draw_n - 1] == ny) return 1;
    g_draw_x[g_draw_n] = nx; g_draw_y[g_draw_n] = ny; g_draw_n++;
    if (g_draw_n == OCC_STROKE_MAX_PTS) draw_flush();
    return 1;
}

int ocg_calls_draw_down(float x, float y) {
    const oca_model *m = ocg_ui_model();
    if (!g_call_engine || !share_other(m) || !g_share_tex || !ocg_draw_in_rect(g_share_pic, x, y)) return 0;
    if (!occ_call_engine_drawing(g_call_engine)) {
        g_draw_off_ms = ocg_ui_now_ms();
        ocg_a11y_announce("Drawing is off");
        ocg_ui_invalidate();
        return 1;
    }
    g_draw_on = 1;
    g_draw_id++;
    g_draw_n = 0;
    draw_point(x, y);
    return 1;
}

int ocg_calls_draw_move(float x, float y) {
    if (!g_draw_on) return 0;
    draw_point(x, y);
    ocg_ui_invalidate();
    return 1;
}

int ocg_calls_draw_up(void) {
    if (!g_draw_on) return 0;
    if (g_draw_n == 1) { g_draw_x[1] = g_draw_x[0]; g_draw_y[1] = g_draw_y[0]; g_draw_n = 2; }   /* a dot */
    if (g_draw_n > 1) draw_flush();
    g_draw_on = 0;
    g_draw_n = 0;
    ocg_ui_invalidate();
    return 1;
}

static void cam_pic_drop(cam_pic_t *p) {
    if (p->tex) ocg_gfx_tex_destroy(p->tex);
    ocv_frame_free(&p->f);
    memset(p, 0, sizeof *p);
}

static void cam_pics_clear(void) {
    for (int i = 0; i < (int)OCW_MAX_CALL_PARTICIPANTS; i++) cam_pic_drop(&g_cam_pics[i]);
    g_cam_pics_held = 0;
}

/* The newest picture of `uid`'s camera, uploaded when it changed; NULL when
 * there is none. This device's own is its preview, mirrored, as a mirror shows
 * a face: the engine hands it over as captured, which is what the others see. */
static cam_pic_t *cam_pic(uint64_t uid, int mirror) {
    if (!ocg_draw_gfx() || !g_call_engine || !uid) return NULL;
    cam_pic_t *p = NULL, *free_slot = NULL;
    for (int i = 0; i < (int)OCW_MAX_CALL_PARTICIPANTS && !p; i++) {
        if (g_cam_pics[i].uid == uid) p = &g_cam_pics[i];
        else if (!g_cam_pics[i].uid && !free_slot) free_slot = &g_cam_pics[i];
    }
    if (!p) { if (!free_slot) return NULL; p = free_slot; p->uid = uid; g_cam_pics_held = 1; }
    int r = occ_call_engine_camera_frame(g_call_engine, uid, &p->f, &p->seq);
    if (r < 0) { uint32_t seq = p->seq; cam_pic_drop(p); p->uid = uid; p->seq = seq; return NULL; }
    if (r > 0) {
        int w = p->f.width, h = p->f.height;
        size_t want = (size_t)w * (size_t)h * 4u;
        if (g_cam_pxcap < want) {
            uint8_t *nb = realloc(g_cam_px, want);
            if (!nb) return p->tex ? p : NULL;
            g_cam_px = nb; g_cam_pxcap = want;
        }
        ocv_i420_to_bgra(&p->f, g_cam_px, w * 4);
        if (mirror)
            for (int y = 0; y < h; y++) {
                uint32_t *row = (uint32_t *)(g_cam_px + (size_t)y * (size_t)w * 4u);
                for (int a = 0, b = w - 1; a < b; a++, b--) { uint32_t t = row[a]; row[a] = row[b]; row[b] = t; }
            }
        if (p->tex) ocg_gfx_tex_destroy(p->tex);
        p->tex = ocg_gfx_tex_create_text(ocg_draw_gfx(), g_cam_px, w * 4, w, h);
        p->tw = p->tex ? w : 0; p->th = p->tex ? h : 0;
        p->fno = ocv_capture_synthetic_frame_number(&p->f);
        p->mirror = mirror;
    }
    return p->tex ? p : NULL;
}

/* Whether `uid`'s camera is on in the call this client is in: the roster says
 * so of the others, and this device knows its own. */
static int cam_is_on(const oca_model *m, uint64_t uid) {
    if (uid == m->user_id) return g_cam_on;
    for (int i = 0; i < m->call.n_parts; i++) if (m->call.parts[i] == uid) return m->call.camera[i];
    return 0;
}

/* The picture of `uid`, cover-fitted and cropped to `box` with its corners
 * rounded; 1 if there was one to draw. Noted as drawn either way, so the view
 * takes the cameras of the people it shows. */
static int draw_cam(ocg_gfx *rt, const oca_model *m, uint64_t uid, ocg_rectf box, int big) {
    int me = uid == m->user_id;
    cam_pic_t *p = ocg_ui_call_here(m) && cam_is_on(m, uid) ? cam_pic(uid, me) : NULL;
    if (g_n_cam_drawn < (int)OCW_MAX_CALL_PARTICIPANTS) {
        g_cam_drawn[g_n_cam_drawn].uid = uid;
        g_cam_drawn[g_n_cam_drawn].r = box;
        g_cam_drawn[g_n_cam_drawn].cam = p != NULL;
        g_cam_drawn[g_n_cam_drawn].big = big;
        g_cam_drawn[g_n_cam_drawn].fno = p ? p->fno : -1;
        g_n_cam_drawn++;
    }
    if (!p) return 0;
    float bw = box.right - box.left, bh = box.bottom - box.top;
    float sc = bw / (float)p->tw;
    if (bh / (float)p->th > sc) sc = bh / (float)p->th;      /* cover: the overflow is cropped */
    float dw = (float)p->tw * sc, dh = (float)p->th * sc;
    ocg_rectf map = ocg_draw_rf(box.left + (bw - dw) / 2, box.top + (bh - dh) / 2, box.left + (bw + dw) / 2, box.top + (bh + dh) / 2);
    ocg_gfx_tex_draw_shaped(rt, p->tex, ocg_draw_gr(box), OCG_R_CONTROL, ocg_draw_gr(map), 1.0f);
    return 1;
}

/* A person in the strip -- under a share, or beside the speaker -- in a tile of
 * their own: their camera when it is on, their face when it is not, their name,
 * and the ring while they speak. */
static void draw_call_tile_body(ocg_gfx *rt, const oca_model *m, const occ_call_stats *st, uint64_t uid, ocg_rectf t);

/* A person's signals over their tile (CALLS.md §5.8): a hand while it is up,
 * the reaction they sent while it shows, and "Be right back". */
#define HAND_EMOJI "\xE2\x9C\x8B\xEF\xB8\x8F"   /* ✋, as an emoji */

static void draw_signals(ocg_gfx *rt, const oca_model *m, const occ_call_stats *st, uint64_t uid, ocg_rectf t) {
    int hand = 0, brb = 0, react = 0;
    if (uid == m->user_id) {
        if (g_call_engine) {
            hand = occ_call_engine_hand(g_call_engine);
            brb = occ_call_engine_brb(g_call_engine);
            react = occ_call_engine_react_self(g_call_engine);
        }
    } else {
        for (int k = 0; k < st->n_peers; k++)
            if (st->peers[k].user_id == uid) { hand = st->peers[k].hand; brb = st->peers[k].brb; react = st->peers[k].react; }
    }
    if (hand) {
        ocg_rectf hb = ocg_draw_rf(t.left + OCG_UIS(6), t.top + OCG_UIS(6), t.left + OCG_UIS(44), t.top + OCG_UIS(44));
        ocg_draw_fill_round(rt, hb, OCG_R_CONTROL, OCG_COL_AWAY);
        ocg_draw_title()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, HAND_EMOJI, ocg_draw_title(), ocg_draw_rf(hb.left, hb.top + 4, hb.right, hb.bottom), OCG_COL_TEXT);
        ocg_draw_title()->align = ST_ALIGN_LEFT;
    }
    if (react > 0 && react <= OCC_N_REACTIONS) {
        ocg_draw_title()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, OCC_REACTIONS[react - 1], ocg_draw_title(),
                      ocg_draw_rf(t.right - OCG_UIS(48), t.top + OCG_UIS(4), t.right - OCG_UIS(4), t.top + OCG_UIS(44)), OCG_COL_TEXT);
        ocg_draw_title()->align = ST_ALIGN_LEFT;
        ocg_ui_invalidate();                     /* until it goes */
    }
    if (brb) {
        ocg_rectf bb = ocg_draw_rf(t.left + OCG_UIS(6), t.bottom - OCG_UIS(30), t.right - OCG_UIS(6), t.bottom - OCG_UIS(6));
        ocg_draw_fill_round_a(rt, bb, OCG_R_CONTROL, OCG_COL_BASE, 0.85f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Be right back", ocg_draw_meta(), ocg_draw_rf(bb.left, bb.top + 4, bb.right, bb.bottom), OCG_COL_AWAY);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    }
    if (hand || react || brb) {
        char aid[48], nm[160];
        snprintf(aid, sizeof aid, "call.signals.%llu", (unsigned long long)uid);
        snprintf(nm, sizeof nm, "%s%s%s%s%s", hand ? "Hand raised" : "", hand && (react || brb) ? ", " : "",
                 react > 0 && react <= OCC_N_REACTIONS ? OCC_REACTIONS[react - 1] : "", react && brb ? ", " : "",
                 brb ? "Be right back" : "");
        ocg_draw_control(aid, nm, t);
    }
}

static void draw_call_tile(ocg_gfx *rt, const oca_model *m, const occ_call_stats *st, uint64_t uid, ocg_rectf t) {
    draw_call_tile_body(rt, m, st, uid, t);
    draw_signals(rt, m, st, uid, t);
}

static void draw_call_tile_body(ocg_gfx *rt, const oca_model *m, const occ_call_stats *st, uint64_t uid, ocg_rectf t) {
    const occ_call_peer_stats *ps = NULL;
    for (int k = 0; k < st->n_peers; k++) if (st->peers[k].user_id == uid) ps = &st->peers[k];
    int me = uid == m->user_id;
    const char *nm = oca_model_user_name(m, uid);
    ocg_draw_fill_round(rt, t, OCG_R_CONTROL, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, t, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    int cam = draw_cam(rt, m, uid, t, 0);
    if (!cam) {
        float av = (t.bottom - t.top) * 0.5f;
        ocg_rectf avr = ocg_draw_rf((t.left + t.right - av) / 2, t.top + OCG_UIS(8), (t.left + t.right + av) / 2, t.top + OCG_UIS(8) + av);
        ocg_draw_user_avatar(rt, m, uid, (nm && nm[0]) ? nm : "?", avr, ocg_draw_ui_b());
    }
    char name[80];
    snprintf(name, sizeof name, "%s%s", (nm && nm[0]) ? nm : "someone", me ? " (you)" : "");
    ocg_rectf band = ocg_draw_rf(t.left, t.bottom - OCG_UIS(22), t.right, t.bottom);
    if (cam) ocg_draw_fill_round_a(rt, band, OCG_R_CONTROL, 0x000000, 0.45f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, name, ocg_draw_meta(), ocg_draw_rf(band.left + 4, band.top, band.right - 4, band.bottom), cam ? 0xFFFFFF : OCG_COL_TEXT);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    if (me ? st->speaking : ps && ps->speaking)
        ocg_draw_stroke_round(rt, ocg_draw_rf(t.left - 2, t.top - 2, t.right + 2, t.bottom + 2), OCG_R_CONTROL + 2, CALL_SPEAKING, 2.5f);
    if (me ? st->muted && !st->ptt : ps && ps->muted) {
        ocg_rectf mb = ocg_draw_rf(t.right - OCG_UIS(20), t.top + OCG_UIS(4), t.right - OCG_UIS(4), t.top + OCG_UIS(20));
        ocg_draw_fill_round(rt, mb, OCG_UIS(8), OCG_COL_DANGER);
        ocg_draw_lucide(rt, OCP_ICON_MIC_OFF, ocg_draw_rf(mb.left + 2, mb.top + 2, mb.right - 2, mb.bottom - 2), OCG_COL_ON_ACCENT);
    }
}

void ocg_calls_call_conv_label(const oca_model *m, uint64_t ch, char *out, size_t cap) {
    const oca_channel *c = oca_model_channel((oca_model *)m, ch);
    if (c) ocg_ui_channel_label(m, c, out, cap);
    else   snprintf(out, cap, "a conversation");
}

uint64_t ocg_calls_call_id_from(const oca_model *m, uint64_t ch) {
    if (!m || !ch) return 0;
    if ((m->in_call || m->call_rejoining) && m->call.from_channel == ch) return m->call.call_id;
    const oca_call_view *v = oca_model_call_from(m, ch);
    return v ? v->call_id : 0;
}

/* The subject a call started from `ch` is given (CALLS.md §1): a channel's
 * name, or "Call with" and who the conversation is with. */
static void call_subject_suggest(const oca_model *m, uint64_t ch, char *out, size_t cap) {
    const oca_channel *c = oca_model_channel((oca_model *)m, ch);
    char lbl[OCW_CALL_SUBJECT_MAX];
    ocg_calls_call_conv_label(m, ch, lbl, sizeof lbl);
    const char *name = lbl;
    if (*name == '#' || *name == '@') name++;
    while (*name == ' ') name++;              /* the label's "# " or "@ " is the sidebar's, not the name's */
    if (c && c->kind != OCW_CHANNEL_KIND_DM) snprintf(out, cap, "%s", name);
    else                                     snprintf(out, cap, "Call with %s", name);
}

float ocg_calls_section_h(const oca_model *m) {
    return m && oca_model_calls_available(m) ? OCG_ROW_H + 6 : 0;
}

float ocg_calls_draw_calls_section(ocg_gfx *rt, const oca_model *m, float sy, float sx0, float sx1) {
    g_n_call_rows = 0;
    g_calls_plus = ocg_draw_rf(0, 0, 0, 0);
    if (!m || !oca_model_calls_available(m)) return sy;
    int on = ocg_ui_view() == OCG_VIEW_CALLS || ocg_ui_view() == OCG_VIEW_CALLPAGE;
    int invited = 0;
    for (size_t i = 0; i < m->n_calls; i++) invited += oca_model_call_invited(&m->calls[i], m->user_id);
    ocg_rectf row = ocg_draw_rf(sx0, sy + 2, sx1, sy + OCG_ROW_H - 2);
    if (on) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_SELECT);
    else if (ocg_draw_in_rect(row, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
    float ic = OCG_UIS(18.0f), iy = sy + (OCG_ROW_H - ic) / 2;
    ocg_draw_lucide(rt, OCP_ICON_PHONE, ocg_draw_rf(sx0 + OCG_UIS(10), iy, sx0 + OCG_UIS(10) + ic, iy + ic),
                invited ? OCG_COL_ACCENT : OCG_COL_MUTED);
    g_calls_plus = ocg_draw_rf(sx1 - OCG_UIS(28), sy + (OCG_ROW_H - OCG_UIS(22)) / 2, sx1 - OCG_UIS(6), sy + (OCG_ROW_H + OCG_UIS(22)) / 2);
    char count[16] = "";
    if (m->n_calls) snprintf(count, sizeof count, "%zu", m->n_calls);
    float cw = count[0] ? ocg_draw_text_width(count, ocg_draw_meta()) + OCG_UIS(12) : 0;
    ocg_draw_text(rt, "Calls", on || invited ? ocg_draw_ui_b() : ocg_draw_ui(), ocg_draw_rf(sx0 + OCG_UIS(34), sy, g_calls_plus.left - cw - 4, sy + OCG_ROW_H),
              on || invited ? OCG_COL_TEXT : OCG_COL_MUTED);
    if (count[0]) {
        ocg_rectf pill = ocg_draw_rf(g_calls_plus.left - cw - 4, sy + (OCG_ROW_H - OCG_UIS(18)) / 2, g_calls_plus.left - 4,
                        sy + (OCG_ROW_H + OCG_UIS(18)) / 2);
        ocg_draw_fill_round(rt, pill, OCG_UIS(9), invited ? OCG_COL_ACCENT : OCG_COL_INPUT);
        int oa = ocg_draw_meta()->align;
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, count, ocg_draw_meta(), pill, invited ? OCG_COL_ON_ACCENT : OCG_COL_MUTED);
        ocg_draw_meta()->align = oa;
    }
    if (ocg_draw_in_rect(g_calls_plus, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, g_calls_plus, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_lucide(rt, OCP_ICON_PLUS, ocg_draw_rf(g_calls_plus.left + 3, g_calls_plus.top + 3,
                                     g_calls_plus.right - 3, g_calls_plus.bottom - 3), OCG_COL_MUTED);
    if (m->n_call_missed) {
        /* Missed calls not yet seen: a red mark, gone once Calls is opened. */
        char mc[8];
        snprintf(mc, sizeof mc, "%zu", m->n_call_missed);
        float mw = ocg_draw_text_width(mc, ocg_draw_meta()) + OCG_UIS(12);
        float mx = sx0 + OCG_UIS(34) + ocg_draw_text_width("Calls", on || invited ? ocg_draw_ui_b() : ocg_draw_ui()) + OCG_UIS(8);
        ocg_rectf mp = ocg_draw_rf(mx, sy + (OCG_ROW_H - OCG_UIS(18)) / 2, mx + mw, sy + (OCG_ROW_H + OCG_UIS(18)) / 2);
        ocg_draw_fill_round(rt, mp, OCG_UIS(9), OCG_COL_DANGER);
        int oa = ocg_draw_meta()->align;
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, mc, ocg_draw_meta(), mp, OCG_COL_ON_ACCENT);
        ocg_draw_meta()->align = oa;
    }
    char an[120];
    snprintf(an, sizeof an, "Calls: %zu going on%s%s", m->n_calls, invited ? ", you are asked to join" : "",
             m->n_call_missed ? ", missed calls you have not seen" : "");
    ocg_msgtext_call_btn_add(ocg_draw_rf(sx0, sy, g_calls_plus.left - 2, sy + OCG_ROW_H), OCG_CC_HOME_OPEN, "sidebar.calls", an);
    ocg_msgtext_call_btn_add(g_calls_plus, OCG_CC_HOME_NEW, "sidebar.calls.new", "New call");
    return sy + OCG_ROW_H + 6;
}

/* Said to a screen reader once. */
static void call_say(const char *text) {
    ocg_a11y_announce(text);
}

float ocg_calls_call_strip_h(const oca_model *m) {
    return (ocg_ui_call_here(m) || call_back_here(m)) && !(ocg_ui_view() == OCG_VIEW_CALL && g_call_view_id == m->call.call_id)
           ? (m->call.recording && ocg_ui_call_here(m) ? OCG_UIS(94.0f) : OCG_UIS(64.0f)) : 0;
}

void ocg_calls_draw_call_strip(ocg_gfx *rt, const oca_model *m, float h) {
    g_cstrip = g_cstrip_mute = g_cstrip_leave = ocg_draw_rf(0, 0, 0, 0);
    float sh = ocg_calls_call_strip_h(m);
    if (sh <= 0) return;
    float x0 = OCG_RAIL_W + 8, x1 = OCG_RAIL_W + OCG_SIDEBAR_W - 8;
    g_cstrip = ocg_draw_rf(x0, h - sh, x1, h - 6);
    ocg_draw_fill_round(rt, g_cstrip, OCG_R_CONTROL, OCG_COL_SELECT);
    char lbl[OCW_CALL_SUBJECT_MAX + 1], dur[16], line[OCW_CALL_SUBJECT_MAX + 64];
    snprintf(lbl, sizeof lbl, "%s", m->call.subject[0] ? m->call.subject : "Call");
    ocg_msgtext_call_duration(m->call.started_at, dur, sizeof dur);
    if (call_back_here(m)) {
        /* Nothing to mute while out: Leave alone, which stops getting back in. */
        char rl[80];
        rejoin_line(m, rl, sizeof rl);
        snprintf(line, sizeof line, "%s  \u00B7  %s", lbl, rl);
        ocg_draw_lucide(rt, OCP_ICON_PHONE, ocg_draw_rf(x0 + OCG_UIS(8), g_cstrip.top + OCG_UIS(8), x0 + OCG_UIS(24), g_cstrip.top + OCG_UIS(24)),
                    OCG_COL_MUTED);
        ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(x0 + OCG_UIS(30), g_cstrip.top + 2, x1 - 8, g_cstrip.top + OCG_UIS(30)), OCG_COL_MUTED);
        g_cstrip_leave = ocg_draw_rf(x0 + OCG_UIS(8), g_cstrip.bottom - OCG_UIS(30), x1 - OCG_UIS(8), g_cstrip.bottom - OCG_UIS(6));
        ocg_msgtext_call_button(rt, g_cstrip_leave, OCP_ICON_PHONE_OFF, "Leave", 0, 1);
        return;
    }
    uint64_t others[OCW_MAX_CALL_SHARERS];
    int n_others = share_others(m, others);
    if (share_self(m) && !n_others) {
        snprintf(line, sizeof line, "%s  \u00B7  You're sharing", lbl);
    } else if (n_others) {
        const char *sn = oca_model_user_name(m, share_other(m));
        int more = n_others - 1 + share_self(m);
        if (more) snprintf(line, sizeof line, "%s  \u00B7  %s and %d more are sharing", lbl, (sn && sn[0]) ? sn : "Someone", more);
        else      snprintf(line, sizeof line, "%s  \u00B7  %s is sharing", lbl, (sn && sn[0]) ? sn : "Someone");
    } else {
        snprintf(line, sizeof line, "%s  \u00B7  %s", lbl, dur);
    }
    ocg_draw_lucide(rt, m->call.n_sharers ? OCP_ICON_SCREEN_SHARE : OCP_ICON_PHONE,
                ocg_draw_rf(x0 + OCG_UIS(8), g_cstrip.top + OCG_UIS(8), x0 + OCG_UIS(24), g_cstrip.top + OCG_UIS(24)), OCG_COL_ONLINE);
    ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(x0 + OCG_UIS(30), g_cstrip.top + 2, x1 - 8, g_cstrip.top + OCG_UIS(30)), OCG_COL_TEXT);
    int muted = g_call_engine && occ_call_engine_muted(g_call_engine);
    float bw = (x1 - x0 - OCG_UIS(24)) / 2;
    g_cstrip_mute = ocg_draw_rf(x0 + OCG_UIS(8), g_cstrip.bottom - OCG_UIS(30), x0 + OCG_UIS(8) + bw, g_cstrip.bottom - OCG_UIS(6));
    g_cstrip_leave = ocg_draw_rf(g_cstrip_mute.right + OCG_UIS(8), g_cstrip_mute.top, x1 - OCG_UIS(8), g_cstrip_mute.bottom);
    ocg_msgtext_call_button(rt, g_cstrip_mute, muted ? OCP_ICON_MIC_OFF : OCP_ICON_MIC, muted ? "Unmute" : "Mute", muted, 0);
    ocg_msgtext_call_button(rt, g_cstrip_leave, OCP_ICON_PHONE_OFF, "Leave", 0, 1);
    if (m->call.recording)
        ocg_msgtext_draw_rec_mark(rt, m, x0 + OCG_UIS(8), g_cstrip.top + OCG_UIS(44), m->call.rec_by, 1, 1, "strip");
}

static const char *pdm_end_words(uint8_t reason) {
    switch (reason) {
    case OCW_PDM_END_CLOSED:   return "This encrypted conversation was ended.";
    case OCW_PDM_END_TAKEN:    return "You accepted it on another device.";
    case OCW_PDM_END_GONE:     return "The other device went away, so this encrypted conversation ended.";
    case OCW_PDM_END_LOST:     return "One of the devices no longer holds this conversation, so it ended.";
    case OCW_PDM_END_REFUSED:  return "This encrypted conversation could not be started.";
    case OCW_PDM_END_DECLINED: return "The invitation was declined.";
    default:                  return "This encrypted conversation ended.";
    }
}

/* One notice across the conversation, under the header: an accent edge, a line
 * in bold and one under it, and up to two buttons on the right (call buttons, so
 * clicked, spoken and scripted as a call's are). Returns its height. */
static float e2e_notice(ocg_gfx *rt, float x0, float w, float y, uint32_t edge, const char *head, const char *sub,
                        const char *b1, int c1, const char *aid1, const char *b2, int c2, const char *aid2) {
    float bh = OCG_UIS(30), bw = 0;
    if (b1) bw += ocg_msgtext_call_button_w(b1, -1) + OCG_UIS(8);
    if (b2) bw += ocg_msgtext_call_button_w(b2, -1) + OCG_UIS(8);
    float tw = w - OCG_UIS(28) - bw - OCG_UIS(8);
    if (tw < OCG_UIS(120)) tw = OCG_UIS(120);
    float h = OCG_UIS(28) + (sub ? ocg_draw_text_height(sub, ocg_draw_meta_w(), tw) : 0) + OCG_UIS(8);
    if (h < bh + OCG_UIS(14)) h = bh + OCG_UIS(14);
    ocg_rectf r = ocg_draw_rf(x0, y, x0 + w, y + h);
    ocg_draw_fill(rt, r, OCG_COL_SIDEBAR);
    ocg_draw_fill(rt, ocg_draw_rf(x0, r.top, x0 + 3, r.bottom), edge);
    ocg_draw_fill(rt, ocg_draw_rf(x0, r.bottom - 1, x0 + w, r.bottom), OCG_COL_BORDER);
    ocg_draw_text(rt, head, ocg_draw_ui_b(), ocg_draw_rf(x0 + OCG_UIS(14), y + OCG_UIS(6), x0 + OCG_UIS(14) + tw, y + OCG_UIS(28)), OCG_COL_TEXT);
    if (sub) ocg_draw_text(rt, sub, ocg_draw_meta_w(), ocg_draw_rf(x0 + OCG_UIS(14), y + OCG_UIS(28), x0 + OCG_UIS(14) + tw, r.bottom - 4), OCG_COL_MUTED);
    float bx = x0 + w - OCG_UIS(14), by = y + (h - bh) / 2;
    if (b2) {
        ocg_rectf b = ocg_draw_rf(bx - ocg_msgtext_call_button_w(b2, -1), by, bx, by + bh);
        ocg_msgtext_call_button(rt, b, -1, b2, 0, 0);
        ocg_msgtext_call_btn_add(b, c2, aid2, b2);
        bx = b.left - OCG_UIS(8);
    }
    if (b1) {
        ocg_rectf b = ocg_draw_rf(bx - ocg_msgtext_call_button_w(b1, -1), by, bx, by + bh);
        ocg_msgtext_call_button(rt, b, -1, b1, 1, 0);
        ocg_msgtext_call_btn_add(b, c1, aid1, b1);
    }
    return h;
}

float ocg_calls_draw_e2e_strip(ocg_gfx *rt, const oca_model *m, float x0, float w, float top) {
    if (!m) return 0;
    float y = top;
    int shown = 0;
    for (size_t i = 0; i < m->n_pdms && shown < 2; i++) {
        const oca_pdm_view *v = &m->pdms[i];
        if (v->state != OCA_PDM_EV_INVITED) continue;
        const char *who = oca_model_user_name(m, v->peer);
        char head[200], a1[32], a2[32];
        snprintf(head, sizeof head, "%s asks for an end-to-end encrypted conversation", who && who[0] ? who : "Someone");
        snprintf(a1, sizeof a1, "pdm.accept.%zu", i);
        snprintf(a2, sizeof a2, "pdm.decline.%zu", i);
        y += e2e_notice(rt, x0, w, y, OCG_COL_ACCENT, head,
                        "Only the device that accepts it, and theirs, can read it. It is gone when it ends "
                        "or either of you closes OpenChime.",
                        "Accept on this device", OCG_PD_ACCEPT0 + (int)i, a1, "Decline", OCG_PD_DECLINE0 + (int)i, a2);
        shown++;
    }
    const oca_channel *c = ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    if (!c || !c->e2e || ocg_ui_dm_index_view()) return y - top;
    const oca_pdm_view *v = oca_model_pdm((oca_model *)m, c->channel_id);
    const char *who = oca_model_user_name(m, c->peer_id);
    if (!who || !who[0]) who = "them";
    char head[200];
    if (!v) {
        y += e2e_notice(rt, x0, w, y, OCG_COL_FAINT, "Encrypted end to end on another device",
                        "Its messages can be read only on the device that took part in it.",
                        NULL, 0, NULL, NULL, 0, NULL);
    } else if (v->state == OCA_PDM_EV_OPENING) {
        snprintf(head, sizeof head, "Waiting for %s to accept on their device…", who);
        y += e2e_notice(rt, x0, w, y, OCG_COL_ACCENT, head, NULL, NULL, 0, NULL, NULL, 0, NULL);
    } else if (v->state == OCA_PDM_EV_KEY_CHANGED) {
        snprintf(head, sizeof head, "%s's device key has changed", who);
        y += e2e_notice(rt, x0, w, y, OCG_COL_DANGER, head,
                        "This can mean they signed in again, or that someone is in the middle. Compare the "
                        "safety words with them in person or on a call before you trust it. Nothing you "
                        "type is sent until then.",
                        "Compare and trust", PD_TRUST, "pdm.trust", NULL, 0, NULL);
    } else if (v->state == OCA_PDM_EV_ENDED) {
        y += e2e_notice(rt, x0, w, y, OCG_COL_FAINT, pdm_end_words(v->reason),
                        "What was said is still here until you put it away or close OpenChime; then it is gone.",
                        "Put away", PD_FORGET, "pdm.forget", NULL, 0, NULL);
    } else {
        if (ocg_plat_served_code())
            y += e2e_notice(rt, x0, w, y, OCG_COL_AWAY, "Encrypted end to end, only on this device, while OpenChime is open",
                            "In a browser, this page's code comes from your workspace's server: a server that was "
                            "broken into could serve code that reads it. Its content is still kept from the "
                            "database, the backups and the storage.",
                            NULL, 0, NULL, NULL, 0, NULL);
        else
            y += e2e_notice(rt, x0, w, y, OCG_COL_ACCENT, "Encrypted end to end, only on this device, while OpenChime is open",
                            NULL, NULL, 0, NULL, NULL, 0, NULL);
    }
    return y - top;
}

float ocg_calls_draw_call_banner(ocg_gfx *rt, const oca_model *m, float x0, float w, float top) {
    if (!m || !ocg_ui_sel() || ocg_ui_dm_index_view()) return 0;
    const oca_call_view *v = oca_model_call_from(m, ocg_ui_sel());
    int in = ocg_ui_call_here(m) && m->call.from_channel == ocg_ui_sel();
    if (!v && !in) return 0;
    if (in) v = &m->call;
    char names[200] = "", head[260], sub[120], dur[16];
    for (int i = 0; i < v->n_parts && i < 4; i++) {
        const char *n = oca_model_user_name(m, v->parts[i]);
        size_t at = strlen(names);
        snprintf(names + at, sizeof names - at, "%s%s", i ? ", " : "",
                 v->parts[i] == m->user_id ? "you" : (n && n[0]) ? n : "someone");
    }
    if (v->n_parts > 4) {
        size_t at = strlen(names);
        snprintf(names + at, sizeof names - at, " and %d more", v->n_parts - 4);
    }
    ocg_msgtext_call_duration(v->started_at, dur, sizeof dur);
    snprintf(head, sizeof head, "%s %s in a call", names[0] ? names : "Someone", v->n_parts == 1 && !in ? "is" : "are");
    int invited = !in && oca_model_call_invited(v, m->user_id);
    snprintf(sub, sizeof sub, "%s%s", dur, invited ? " · You were asked to join" : "");
    return e2e_notice(rt, x0, w, top, OCG_COL_ONLINE, head, sub,
                      in ? "Open" : "Join", OCG_CC_BANNER_JOIN, "call.banner.join",
                      invited ? "Decline" : NULL, OCG_CC_BANNER_DECLINE, "call.banner.decline");
}

/* One person's card in the call view: their camera when it is on (REQ-160),
 * otherwise their face; their name, the ring while they speak, the mark when
 * they are muted, and -- for someone else, in the call -- their volume. `i` is
 * their place in the roster; `big` says it is the speaker layout's large one. */
static void draw_call_card_body(ocg_gfx *rt, const oca_model *m, const occ_call_stats *st, uint64_t uid, int i,
                           ocg_rectf card, int in, int back, int big);

/* A card, and the person's signals over it (CALLS.md §5.8). */
static void draw_call_card(ocg_gfx *rt, const oca_model *m, const occ_call_stats *st, uint64_t uid, int i,
                           ocg_rectf card, int in, int back, int big) {
    draw_call_card_body(rt, m, st, uid, i, card, in, back, big);
    draw_signals(rt, m, st, uid, card);
}

static void draw_call_card_body(ocg_gfx *rt, const oca_model *m, const occ_call_stats *st, uint64_t uid, int i,
                           ocg_rectf card, int in, int back, int big) {
    float cardh = card.bottom - card.top;
    ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    const occ_call_peer_stats *ps = NULL;
    for (int k = 0; k < st->n_peers; k++) if (st->peers[k].user_id == uid) ps = &st->peers[k];
    int me = uid == m->user_id;
    int speaking = me ? st->speaking : ps && ps->speaking;
    int muted = me ? st->muted && !st->ptt : ps && ps->muted;
    const char *nm = oca_model_user_name(m, uid);
    char name[80];
    snprintf(name, sizeof name, "%s%s", (nm && nm[0]) ? nm : "someone", me ? " (you)" : "");
    {   /* The card, as a control (REQ-290): whose it is, and where. */
        char aid[48];
        snprintf(aid, sizeof aid, "call.card.%llu", (unsigned long long)uid);
        ocg_draw_control(aid, name, card);
    }
    if (draw_cam(rt, m, uid, card, big)) {
        /* The picture fills the card; the name and the volume sit on a band
         * across its foot, the ring goes round the card, the mute mark in its
         * corner. */
        float band_h = in && !me && g_call_engine ? OCG_UIS(56) : OCG_UIS(32);
        ocg_draw_fill_round_a(rt, ocg_draw_rf(card.left, card.bottom - band_h, card.right, card.bottom), OCG_R_CONTROL, 0x000000, 0.45f);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, name, ocg_draw_ui(), ocg_draw_rf(card.left + 8, card.bottom - band_h + 4, card.right - 8, card.bottom - band_h + OCG_UIS(26)),
                  0xFFFFFF);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        if (speaking) ocg_draw_stroke_round(rt, ocg_draw_rf(card.left - 3, card.top - 3, card.right + 3, card.bottom + 3),
                                   OCG_R_CONTROL + 3, CALL_SPEAKING, 3.0f);
        if (muted) {
            ocg_rectf mb = ocg_draw_rf(card.right - OCG_UIS(28), card.top + OCG_UIS(8), card.right - OCG_UIS(8), card.top + OCG_UIS(28));
            ocg_draw_fill_round(rt, mb, OCG_UIS(10), OCG_COL_DANGER);
            ocg_draw_lucide(rt, OCP_ICON_MIC_OFF, ocg_draw_rf(mb.left + 3, mb.top + 3, mb.right - 3, mb.bottom - 3), OCG_COL_ON_ACCENT);
        }
    } else {
        /* The face grows with the card, keeping room under it for the name and
         * the volume. */
        float av = (cardh - OCG_UIS(70)) * 0.8f;
        if (av < OCG_UIS(60.0f)) av = OCG_UIS(60.0f);
        if (av > OCG_UIS(160.0f)) av = OCG_UIS(160.0f);
        float ax = (card.left + card.right - av) / 2, ay = card.top + (cardh - av - OCG_UIS(58)) / 2;
        if (ay < card.top + OCG_UIS(12)) ay = card.top + OCG_UIS(12);
        ocg_rectf avr = ocg_draw_rf(ax, ay, ax + av, ay + av);
        ocg_draw_user_avatar(rt, m, uid, (nm && nm[0]) ? nm : "?", avr, ocg_draw_ui_b());
        if (speaking) ocg_draw_stroke_round(rt, ocg_draw_rf(avr.left - 4, avr.top - 4, avr.right + 4, avr.bottom + 4),
                                   ocg_draw_avatar_corner(avr) + 4, CALL_SPEAKING, 3.0f);
        if (muted) {
            ocg_rectf mb = ocg_draw_rf(avr.right - OCG_UIS(14), avr.bottom - OCG_UIS(14), avr.right + OCG_UIS(6), avr.bottom + OCG_UIS(6));
            ocg_draw_fill_round(rt, mb, OCG_UIS(10), OCG_COL_DANGER);
            ocg_draw_lucide(rt, OCP_ICON_MIC_OFF, ocg_draw_rf(mb.left + 3, mb.top + 3, mb.right - 3, mb.bottom - 3), OCG_COL_ON_ACCENT);
        }
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, name, ocg_draw_ui(), ocg_draw_rf(card.left + 8, ay + av + 6, card.right - 8, ay + av + OCG_UIS(28)), OCG_COL_TEXT);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
    }
    /* Their connection went; their seat is held for a few seconds while they
     * get back in (PROTOCOL.md §5.17). */
    int away = in && i < m->call.n_parts && m->call.away[i];
    if (back || away) ocg_draw_fill_round_a(rt, card, OCG_R_CONTROL, OCG_COL_BASE, 0.6f);   /* not heard while out */
    if (away) {
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Reconnecting…", ocg_draw_meta(),
                  ocg_draw_rf(card.left + 8, card.bottom - OCG_UIS(28), card.right - 8, card.bottom - OCG_UIS(8)), OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        return;   /* no volume for someone not here */
    }
    /* Their volume, for this listener: - bar + (REQ-150). */
    if (in && !me && g_call_engine && i < 40) {
        float gain = occ_call_engine_volume(g_call_engine, uid);
        float by = card.bottom - OCG_UIS(26);
        /* The value as well as the bar: 100% is as they sent it. */
        char pct[16];
        snprintf(pct, sizeof pct, "%d%%", (int)(gain * 100 + 0.5f));
        float pw = ocg_draw_text_width("200%", ocg_draw_meta()) + OCG_UIS(6);
        ocg_rectf dn = ocg_draw_rf(card.left + 10, by, card.left + 30, by + OCG_UIS(20));
        ocg_rectf up = ocg_draw_rf(card.right - 30 - pw, by, card.right - 10 - pw, by + OCG_UIS(20));
        ocg_rectf bar = ocg_draw_rf(dn.right + 6, by + OCG_UIS(8), up.left - 6, by + OCG_UIS(12));
        ocg_draw_fill_round(rt, bar, 2, OCG_COL_INPUT);
        ocg_draw_fill_round(rt, ocg_draw_rf(bar.left, bar.top, bar.left + (bar.right - bar.left) * gain / 2.0f, bar.bottom), 2,
                   gain == 0 ? OCG_COL_DANGER : OCG_COL_ACCENT);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "−", ocg_draw_meta(), dn, OCG_COL_MUTED);
        ocg_draw_text(rt, "+", ocg_draw_meta(), up, OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, pct, ocg_draw_meta(), ocg_draw_rf(up.right, by, card.right - 10, by + OCG_UIS(20)), OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        char aid[40], an[96];
        snprintf(aid, sizeof aid, "call.volume.%llu.down", (unsigned long long)uid);
        snprintf(an, sizeof an, "Quieter: %s, %d%%", (nm && nm[0]) ? nm : "someone", (int)(gain * 100 + 0.5f));
        ocg_msgtext_call_btn_add(dn, OCG_CC_VOLDN0 + i, aid, an);
        snprintf(aid, sizeof aid, "call.volume.%llu.up", (unsigned long long)uid);
        snprintf(an, sizeof an, "Louder: %s, %d%%", (nm && nm[0]) ? nm : "someone", (int)(gain * 100 + 0.5f));
        ocg_msgtext_call_btn_add(up, OCG_CC_VOLUP0 + i, aid, an);
    }
}

/* Where a call falls among the Past list's headings (CALLS.md §2): Today,
 * Yesterday, This week, then its month. */
static void call_day_heading(uint64_t ms, char *out, size_t cap) {
    time_t now = ocg_ui_app_time(), t = (time_t)(ms / 1000);
    struct tm a, b;
    if (!ocs_localtime_r(&now, &a) || !ocs_localtime_r(&t, &b)) { snprintf(out, cap, "Earlier"); return; }
    long dn = (long)a.tm_year * 400 + a.tm_yday, dt = (long)b.tm_year * 400 + b.tm_yday;
    if (a.tm_year == b.tm_year && dn == dt) { snprintf(out, cap, "Today"); return; }
    if (dn - dt == 1 || (a.tm_yday == 0 && b.tm_mon == 11 && b.tm_mday == 31 && a.tm_year == b.tm_year + 1)) {
        snprintf(out, cap, "Yesterday"); return;
    }
    if (now - t < 7 * 86400) { snprintf(out, cap, "This week"); return; }
    strftime(out, cap, "%B %Y", &b);
}

/* A call's row in the list: its faces, subject and line; Join, Decline or
 * Open while it runs; Call back on a missed one; selected while its page is
 * beside the list. */
static void call_list_row(ocg_gfx *rt, const oca_model *m, ocg_rectf row, uint64_t id, const char *subject, const char *line,
                          const uint64_t *faces, int nfaces, int live, int invited, int recorded, int missed) {
    int k = ocg_msgtext_n_home();
    int sel = g_cpage_id == id && ocg_ui_view() == OCG_VIEW_CALLS;
    if (sel) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_SELECT);
    else if (ocg_draw_in_rect(row, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
    float cy = (row.top + row.bottom) / 2, x = row.left + 10;
    if (nfaces) x += ocg_msgtext_call_faces(rt, m, faces, nfaces, x, cy) + OCG_UIS(10);
    else {
        ocg_draw_lucide(rt, OCP_ICON_PHONE, ocg_draw_rf(x, cy - OCG_UIS(10), x + OCG_UIS(20), cy + OCG_UIS(10)),
                    missed ? OCG_COL_DANGER : live ? OCG_COL_ONLINE : OCG_COL_MUTED);
        x += OCG_UIS(30);
    }
    float bx = row.right - 10;
    char aid[48], an[OCW_CALL_SUBJECT_MAX + 40];
    int mine = live && ocg_ui_call_here(m) && m->call.call_id == id;
    if (live) {
        const char *jl = mine ? "Open" : "Join";
        ocg_rectf jb = ocg_draw_rf(bx - ocg_msgtext_call_button_w(jl, -1), row.top + 10, bx, row.bottom - 10);
        ocg_msgtext_call_button(rt, jb, -1, jl, invited && !mine, 0);
        snprintf(aid, sizeof aid, "calls.join.%llu", (unsigned long long)id);
        snprintf(an, sizeof an, "%s %s", jl, subject);
        ocg_msgtext_call_btn_add(jb, OCG_CH_JOIN0 + k, aid, an);
        bx = jb.left - 8;
        if (invited && !mine) {
            ocg_rectf db = ocg_draw_rf(bx - ocg_msgtext_call_button_w("Decline", -1), row.top + 10, bx, row.bottom - 10);
            ocg_msgtext_call_button(rt, db, -1, "Decline", 0, 0);
            snprintf(aid, sizeof aid, "calls.decline.%llu", (unsigned long long)id);
            snprintf(an, sizeof an, "Decline %s", subject);
            ocg_msgtext_call_btn_add(db, OCG_CH_DECLINE0 + k, aid, an);
            bx = db.left - 8;
        }
    } else if (missed) {
        ocg_rectf cb = ocg_draw_rf(bx - ocg_msgtext_call_button_w("Call back", OCP_ICON_PHONE), row.top + 10, bx, row.bottom - 10);
        ocg_msgtext_call_button(rt, cb, OCP_ICON_PHONE, "Call back", 0, 0);
        snprintf(aid, sizeof aid, "calls.callback.%llu", (unsigned long long)id);
        snprintf(an, sizeof an, "Call back: %s", subject);
        ocg_msgtext_call_btn_add(cb, OCG_CH_CALLBACK0 + k, aid, an);
        bx = cb.left - 8;
    }
    if (recorded) {
        const oca_call_view *rv = live && m ? oca_model_call(m, id) : NULL;
        int rlive = rv && rv->recording;
        int rstop = rlive && ocg_ui_call_here(m) && m->call.call_id == id;
        uint64_t rby = rstop ? m->call.rec_by : rv ? rv->rec_by : 0;
        float w = ocg_msgtext_rec_mark_w(m, rby, rlive, rstop);
        ocg_msgtext_draw_rec_mark(rt, m, bx - w, cy, rby, rlive, rstop, "home");
        bx -= w + 8;
    }
    ocg_draw_text(rt, subject[0] ? subject : "Call", ocg_draw_ui_b(), ocg_draw_rf(x, row.top + 6, bx, row.top + 28),
              missed ? OCG_COL_DANGER : OCG_COL_TEXT);
    ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, row.top + 28, bx, row.bottom - 4), missed ? OCG_COL_DANGER : OCG_COL_MUTED);
    if (ocg_msgtext_n_home() < OCG_CH_ROWS_MAX) {
        ocg_msgtext_home_ids()[ocg_msgtext_n_home()] = id; ocg_msgtext_n_home_set(ocg_msgtext_n_home() + 1);
        snprintf(aid, sizeof aid, "calls.row.%llu", (unsigned long long)id);
        snprintf(an, sizeof an, "%s: %s", subject[0] ? subject : "Call", line);
        ocg_msgtext_call_btn_add(ocg_draw_rf(row.left, row.top, bx, row.bottom), OCG_CH_ROW0 + k, aid, an);
    }
}

void ocg_calls_draw_calls_home(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    float W = reg.right - reg.left;
    int split = W >= OCG_UIS(720);
    g_home_split = split;
    float lw = split ? (W * 0.42f < OCG_UIS(320) ? OCG_UIS(320) : W * 0.42f > OCG_UIS(500) ? OCG_UIS(500) : W * 0.42f) : W;
    ocg_rectf lreg = ocg_draw_rf(reg.left, reg.top, reg.left + lw, reg.bottom);
    ocg_rectf body = ocg_msgtext_view_header(rt, lreg, "Calls", "Going on now, and before.");
    float hh = body.top - reg.top;
    ocg_rectf nb = ocg_draw_rf(lreg.right - 20 - ocg_msgtext_call_button_w("New call", OCP_ICON_PLUS), reg.top + (hh - OCG_UIS(32)) / 2,
                  lreg.right - 20, reg.top + (hh + OCG_UIS(32)) / 2);
    ocg_msgtext_call_button(rt, nb, OCP_ICON_PLUS, "New call", 1, 0);
    ocg_msgtext_call_btn_add(nb, OCG_CC_HOME_NEW, "calls.new", "New call");
    float x0 = body.left + 16, x1 = body.right - 16, rh = OCG_UIS(58);
    /* Active: pinned, never scrolled away. */
    float y = body.top + 10;
    ocg_draw_text(rt, "Active", ocg_draw_meta(), ocg_draw_rf(x0, y, x1, y + 20), OCG_COL_FAINT);
    y += 24;
    if (!m->n_calls) {
        ocg_draw_text(rt, "No calls going on.", ocg_draw_ui(), ocg_draw_rf(x0 + 10, y, x1, y + 24), OCG_COL_MUTED);
        y += 30;
    }
    for (size_t i = 0; i < m->n_calls && i < 4; i++, y += rh) {
        const oca_call_view *v = &m->calls[i];
        char line[200], dur[16];
        ocg_msgtext_call_duration(v->started_at, dur, sizeof dur);
        const char *st = oca_model_user_name(m, v->starter);
        int invited = oca_model_call_invited(v, m->user_id);
        snprintf(line, sizeof line, "%s · %s · %u in it%s",
                 v->starter == m->user_id ? "You started it" : (st && st[0]) ? st : "someone", dur,
                 (unsigned)v->n_parts, invited ? " · You are asked" : "");
        uint64_t f3[OCW_CALL_HIST_FACES]; int nf = 0;
        for (uint16_t k = 0; k < v->n_parts && nf < (int)OCW_CALL_HIST_FACES; k++) f3[nf++] = v->parts[k];
        call_list_row(rt, m, ocg_draw_rf(x0, y, x1, y + rh - 4), v->call_id, v->subject, line, f3, nf, 1, invited,
                      v->recording, 0);
    }
    /* Past: the filters, then the calls under their headings, scrolling. */
    y += 6;
    ocg_draw_fill(rt, ocg_draw_rf(x0, y, x1, y + 1), OCG_COL_BORDER);
    y += 8;
    {
        static const char *const FL[3] = { "All", "Joined", "Missed" };
        float fx = x0;
        ocg_draw_text(rt, "Past", ocg_draw_meta(), ocg_draw_rf(fx, y + 4, fx + OCG_UIS(40), y + 24), OCG_COL_FAINT);
        fx += OCG_UIS(44);
        for (int i = 0; i < 3; i++) {
            float fw = ocg_draw_text_width(FL[i], ocg_draw_meta()) + OCG_UIS(20);
            ocg_rectf fb = ocg_draw_rf(fx, y, fx + fw, y + OCG_UIS(26));
            ocg_draw_fill_round(rt, fb, OCG_UIS(13), g_home_filter == i ? OCG_COL_ACCENT : OCG_COL_INPUT);
            int oa = ocg_draw_meta()->align;
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, FL[i], ocg_draw_meta(), fb, g_home_filter == i ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
            ocg_draw_meta()->align = oa;
            char aid[32], an[48];
            snprintf(aid, sizeof aid, "calls.filter.%s", i == 0 ? "all" : i == 1 ? "joined" : "missed");
            snprintf(an, sizeof an, "Show %s calls%s", FL[i], g_home_filter == i ? ": on" : "");
            ocg_msgtext_call_btn_add(fb, OCG_CH_FILTER0 + i, aid, an);
            fx = fb.right + 6;
        }
        y += OCG_UIS(34);
    }
    ocg_rectf past = ocg_draw_rf(body.left, y, body.right, body.bottom);
    g_home_list = ocg_draw_rf(body.left, body.top, body.right, body.bottom);
    ocg_gfx_clip_push(rt, ocg_draw_gr(past));
    float top = y, py = y - g_home_scroll;
    char last_head[24] = "";
    int shown = 0;
    for (size_t i = 0; i < m->n_call_hist; i++) {
        const oca_call_hist_view *h = &m->call_hist[i];
        if (!h->ended_at) continue;                         /* going on: under Active */
        int missed = (h->flags & OCW_CALL_HIST_MISSED) != 0;
        if (g_home_filter == 1 && !(h->flags & OCW_CALL_HIST_JOINED)) continue;
        if (g_home_filter == 2 && !missed) continue;
        char head[24];
        call_day_heading(h->started_at, head, sizeof head);
        if (strcmp(head, last_head)) {
            ocg_draw_text(rt, head, ocg_draw_ui_b(), ocg_draw_rf(x0, py + 6, x1, py + 28), OCG_COL_TEXT);
            py += 32;
            snprintf(last_head, sizeof last_head, "%s", head);
        }
        char line[200], when[24];
        time_t t = (time_t)(h->started_at / 1000);
        struct tm tv;
        if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, strcmp(head, "Today") && strcmp(head, "Yesterday") ? "%a %d %b, %H:%M" : "%H:%M", &tv);
        else snprintf(when, sizeof when, "-");
        unsigned mins = (unsigned)((h->ended_at - h->started_at + 59999) / 60000);
        snprintf(line, sizeof line, "%s · %s%s", when,
                 missed ? "Missed" : (h->flags & OCW_CALL_HIST_DECLINED) ? "Declined" : "",
                 "");
        if (!missed && !(h->flags & OCW_CALL_HIST_DECLINED)) {
            size_t at = strlen(line);
            snprintf(line + at, sizeof line - at, "%u min · %u %s", mins, (unsigned)h->n_people,
                     h->n_people == 1 ? "person" : "people");
        }
        ocg_rectf row = ocg_draw_rf(x0, py, x1, py + rh - 4);
        if (row.bottom > past.top && row.top < past.bottom) {
            call_list_row(rt, m, row, h->call_id, h->subject, line, h->faces, h->n_faces, 0, 0,
                          (h->flags & OCW_CALL_HIST_RECORDING) != 0, missed);
        }
        py += rh;
        shown++;
    }
    if (!shown)
        ocg_draw_text(rt, !m->call_hist_loaded ? "Loading…" : g_home_filter == 2 ? "No missed calls."
                      : g_home_filter == 1 ? "No calls you were in yet." : "No calls before now.",
                  ocg_draw_ui(), ocg_draw_rf(x0 + 10, py + 6, x1, py + 30), OCG_COL_MUTED), py += 36;
    ocg_gfx_clip_pop(rt);
    /* More as it scrolls: older calls asked for once the end is near. */
    float content = py + g_home_scroll - top;
    g_home_scroll_max = content - (past.bottom - past.top);
    if (g_home_scroll_max < 0) g_home_scroll_max = 0;
    if (g_home_scroll > g_home_scroll_max) g_home_scroll = g_home_scroll_max;
    if (m->call_hist_more && m->n_call_hist && py < past.bottom && ocg_ui_client()) {   /* its end on screen */
        uint64_t oldest = m->call_hist[m->n_call_hist - 1].started_at;
        if (oldest != g_home_more_asked) { g_home_more_asked = oldest; oca_client_call_history(ocg_ui_client(), oldest); }
    }
    /* The page beside the list. */
    if (split) {
        ocg_draw_fill(rt, ocg_draw_rf(lreg.right, reg.top, lreg.right + 1, reg.bottom), OCG_COL_BORDER);
        ocg_rectf preg = ocg_draw_rf(lreg.right + 1, reg.top, reg.right, reg.bottom);
        if (g_cpage_id) call_page_region(rt, m, preg);
        else ocg_msgtext_draw_empty(rt, preg, OCP_ICON_PHONE, "Select a call", "Its people, timeline, recording and "
                              "chat are here.", NULL, NULL);
    }
}

static const char *call_event_words(uint8_t kind) {
    switch (kind) {
    case OCW_CALL_EV_CAMERA_ON:  return "turned their camera on";
    case OCW_CALL_EV_CAMERA_OFF: return "turned their camera off";
    case OCW_CALL_EV_SHARE_ON:   return "shared their screen";
    case OCW_CALL_EV_SHARE_OFF:  return "stopped sharing";
    case OCW_CALL_EV_RECORD_ON:  return "started recording";
    case OCW_CALL_EV_RECORD_OFF: return "stopped recording";
    case OCW_CALL_EV_SUBJECT:    return "renamed the call";
    default:                    return "did something";
    }
}

static void clock_text(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000);
    struct tm tmv;
    ocs_localtime_r(&t, &tmv);
    strftime(out, cap, "%H:%M", &tmv);
}

/* The call's page: who was in it and when, who was asked, the timeline, its
 * recordings -- each played as a video message is -- and its transcript. Its
 * chat is beside it, as beside the call. */
static void call_page_region(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    const oca_call_page_view *p = m->call_page && m->call_page->call_id == g_cpage_id ? m->call_page : NULL;
    const oca_call_view *live = oca_model_call(m, g_cpage_id);
    if (!live && (m->in_call || m->call_rejoining) && m->call.call_id == g_cpage_id) live = &m->call;
    /* The page as it stood while the call went on, the call now over: asked
     * for again, once, so it says when it ended rather than "going on now". */
    {
        static uint64_t asked_again;
        if (p && !p->ended_at && (!live || live->ended) && asked_again != g_cpage_id && ocg_ui_client()) {
            asked_again = g_cpage_id;
            oca_client_call_detail(ocg_ui_client(), g_cpage_id, 0);
        }
        if (p && p->ended_at && asked_again == g_cpage_id) asked_again = 0;
    }
    char title[OCW_CALL_SUBJECT_MAX + 1], sub[200];
    snprintf(title, sizeof title, "%s", p && p->subject[0] ? p->subject : live ? live->subject : "Call");
    if (p) {
        char when[48], a[16], b[16];
        ocg_ui_rel_time(p->started_at, when, sizeof when);
        clock_text(p->started_at, a, sizeof a);
        if (p->ended_at) {
            clock_text(p->ended_at, b, sizeof b);
            unsigned mins = (unsigned)((p->ended_at - p->started_at + 59999) / 60000);
            snprintf(sub, sizeof sub, "%s · %s to %s · %u min", when, a, b, mins);
        } else {
            snprintf(sub, sizeof sub, "%s · from %s · going on now", when, a);
        }
    } else {
        snprintf(sub, sizeof sub, "Loading…");
    }
    ocg_rectf body = ocg_msgtext_view_header(rt, reg, title, sub);
    float hh = body.top - reg.top;
    float bx = reg.right - 24;
    int embedded = ocg_ui_view() == OCG_VIEW_CALLS;
    if (embedded) {
        /* Beside the list: its chat is a press away, the page and the chat together. */
        ocg_rectf cb = ocg_draw_rf(bx - ocg_msgtext_call_button_w("Chat", OCP_ICON_MESSAGE), reg.top + (hh - OCG_UIS(32)) / 2, bx,
                      reg.top + (hh + OCG_UIS(32)) / 2);
        ocg_msgtext_call_button(rt, cb, OCP_ICON_MESSAGE, "Chat", 0, 0);
        ocg_msgtext_call_btn_add(cb, OCG_CH_OPENFULL, "callpage.chat", "Open the call's chat");
        bx = cb.left - 10;
    } else if (oca_model_channel((oca_model *)m, ocg_ui_call_view_ch())) {
        const char *cl = ocg_ui_call_chat_hidden() ? "Show chat" : "Hide chat";
        ocg_rectf cb = ocg_draw_rf(bx - ocg_msgtext_call_button_w(cl, OCP_ICON_MESSAGE), reg.top + (hh - OCG_UIS(32)) / 2, bx, reg.top + (hh + OCG_UIS(32)) / 2);
        ocg_msgtext_call_button(rt, cb, OCP_ICON_MESSAGE, cl, !ocg_ui_call_chat_hidden(), 0);
        ocg_msgtext_call_btn_add(cb, OCG_CC_CHAT, "callpage.chat", cl);
        bx = cb.left - 10;
    }
    if (!embedded) {
        /* Back to the Calls list it was opened from. */
        ocg_rectf kb = ocg_draw_rf(reg.left + 24, body.top + 8, reg.left + 24 + ocg_msgtext_call_button_w("Back", -1), body.top + 8 + OCG_UIS(30));
        ocg_msgtext_call_button(rt, kb, -1, "Back", 0, 0);
        ocg_msgtext_call_btn_add(kb, OCG_CH_BACK, "callpage.back", "Back to Calls");
        body.top = kb.bottom + 4;
    }
    if (live && !live->ended) {
        int mine = ocg_ui_call_here(m) && m->call.call_id == g_cpage_id;
        const char *jl = mine ? "Open the call" : "Join";
        ocg_rectf jb = ocg_draw_rf(bx - ocg_msgtext_call_button_w(jl, OCP_ICON_PHONE), reg.top + (hh - OCG_UIS(32)) / 2, bx, reg.top + (hh + OCG_UIS(32)) / 2);
        ocg_msgtext_call_button(rt, jb, OCP_ICON_PHONE, jl, 1, 0);
        ocg_msgtext_call_btn_add(jb, OCG_CH_PAGE_JOIN, "callpage.join", jl);
    }
    if (!p) return;
    ocg_gfx_clip_push(rt, ocg_draw_gr(body));
    float x0 = body.left + 24, x1 = body.right - 24, y = body.top + 12 - g_cpage_scroll, lh = OCG_UIS(24);
    float ytop = body.top + 12;
    g_page_heads[0] = '\0';
    #define PAGE_HEAD(t) do { y += 8; ocg_draw_text(rt, (t), ocg_draw_meta(), ocg_draw_rf(x0, y, x1, y + 20), OCG_COL_FAINT); y += 24; \
                              size_t at_ = strlen(g_page_heads); \
                              snprintf(g_page_heads + at_, sizeof g_page_heads - at_, "%s%s", at_ ? "|" : "", (t)); } while (0)
    if (p->n_recordings) {
        PAGE_HEAD("Recording");
        for (uint16_t i = 0; i < p->n_recordings && i < 16; i++) {
            const ocw_call_recording *r = &p->recordings[i];
            const char *nm = oca_model_user_name(m, r->started_by);
            char line[200];
            const char *st = r->state == OCW_CALL_REC_READY ? "" : r->state == OCW_CALL_REC_RECORDING ? " · recording now"
                           : r->state == OCW_CALL_REC_PROCESSING ? " · being made…" : " · could not be made";
            unsigned secs = r->duration_ms / 1000;
            if (r->state == OCW_CALL_REC_READY)
                snprintf(line, sizeof line, "Recorded by %s · %u:%02u", (nm && nm[0]) ? nm : "someone", secs / 60, secs % 60);
            else
                snprintf(line, sizeof line, "Recorded by %s%s", (nm && nm[0]) ? nm : "someone", st);
            float rh = OCG_UIS(44);
            int rlive = r->state == OCW_CALL_REC_RECORDING;
            int rstop = rlive && ocg_ui_call_here(m) && m->call.call_id == p->call_id;
            ocg_rectf rmk = ocg_msgtext_draw_rec_mark(rt, m, x0 + 4, y + rh / 2 - 2, r->started_by, rlive, rstop, "page");
            ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(rmk.right + 10, y, x1 - OCG_UIS(110), y + rh - 4), OCG_COL_TEXT);
            if (r->state == OCW_CALL_REC_READY && r->attachment_id) {
                ocg_rectf pb = ocg_draw_rf(x1 - ocg_msgtext_call_button_w("Play", OCP_ICON_PLAY), y + 4, x1, y + rh - 4);
                ocg_msgtext_call_button(rt, pb, OCP_ICON_PLAY, "Play", 1, 0);
                char aid[48];
                snprintf(aid, sizeof aid, "callpage.play.%llu", (unsigned long long)r->id);
                ocg_msgtext_call_btn_add(pb, OCG_CH_PLAY0 + i, aid, "Play the recording");
            }
            y += rh;
        }
    }
    /* Who was in it when (CALLS.md §2): a bar for each person across the
     * call's length, and the recording's span marked over them. */
    if (p->n_stays) {
        PAGE_HEAD("Who was there when");
        uint64_t t0 = p->started_at, t1 = p->ended_at ? p->ended_at : (uint64_t)ocg_ui_app_time() * 1000;
        for (uint16_t i = 0; i < p->n_stays; i++) if (p->stays[i].left_at > t1) t1 = p->stays[i].left_at;
        if (t1 <= t0) t1 = t0 + 1;
        float lx = x0 + OCG_UIS(120), rx = x1, bh = OCG_UIS(12), rowh = OCG_UIS(20);
        /* One row a person, their stays on it. */
        uint64_t who[OCW_CALL_PAGE_STAYS]; int nw = 0;
        for (uint16_t i = 0; i < p->n_stays; i++) {
            int k = 0;
            while (k < nw && who[k] != p->stays[i].user_id) k++;
            if (k == nw) who[nw++] = p->stays[i].user_id;
        }
        float stop = y;
        for (int k = 0; k < nw; k++) {
            const char *nm = oca_model_user_name(m, who[k]);
            float ry = y + (float)k * rowh;
            ocg_draw_text(rt, who[k] == m->user_id ? "You" : (nm && nm[0]) ? nm : "someone", ocg_draw_meta(),
                      ocg_draw_rf(x0 + 10, ry, lx - 8, ry + rowh), OCG_COL_TEXT);
            ocg_draw_fill_round(rt, ocg_draw_rf(lx, ry + (rowh - bh) / 2, rx, ry + (rowh + bh) / 2), bh / 2, OCG_COL_INPUT);
            for (uint16_t i = 0; i < p->n_stays; i++) {
                if (p->stays[i].user_id != who[k]) continue;
                uint64_t a = p->stays[i].joined_at, b2 = p->stays[i].left_at ? p->stays[i].left_at : t1;
                float bx0 = lx + (rx - lx) * (float)(a - t0) / (float)(t1 - t0);
                float bx1 = lx + (rx - lx) * (float)(b2 - t0) / (float)(t1 - t0);
                if (bx1 < bx0 + 3) bx1 = bx0 + 3;
                ocg_draw_fill_round(rt, ocg_draw_rf(bx0, ry + (rowh - bh) / 2, bx1, ry + (rowh + bh) / 2), bh / 2, OCG_COL_ACCENT);
            }
        }
        float sbot = y + (float)nw * rowh;
        for (uint16_t i = 0; i < p->n_recordings; i++) {
            uint64_t a = p->recordings[i].started_at, b2 = p->recordings[i].stopped_at ? p->recordings[i].stopped_at : t1;
            if (a < t0) a = t0;
            float rx0 = lx + (rx - lx) * (float)(a - t0) / (float)(t1 - t0);
            float rx1 = lx + (rx - lx) * (float)(b2 - t0) / (float)(t1 - t0);
            if (rx1 < rx0 + 2) rx1 = rx0 + 2;
            /* The span: a red line above the bars, and its edges down them. */
            ocg_draw_fill(rt, ocg_draw_rf(rx0, stop - 6, rx1, stop - 3), OCG_REC_RED);
            ocg_draw_fill(rt, ocg_draw_rf(rx0, stop - 6, rx0 + 1, sbot), OCG_REC_RED);
            ocg_draw_fill(rt, ocg_draw_rf(rx1 - 1, stop - 6, rx1, sbot), OCG_REC_RED);
        }
        y = sbot + 6;
    }
    PAGE_HEAD("People");
    for (uint16_t i = 0; i < p->n_stays; i++, y += lh) {
        const ocw_call_stay *s2 = &p->stays[i];
        const char *nm = oca_model_user_name(m, s2->user_id);
        char a[16], b[16] = "", line[200];
        clock_text(s2->joined_at, a, sizeof a);
        if (s2->left_at) clock_text(s2->left_at, b, sizeof b);
        snprintf(line, sizeof line, "%s · %s to %s", s2->user_id == m->user_id ? "You" : (nm && nm[0]) ? nm : "someone",
                 a, s2->left_at ? b : "now");
        ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(x0 + 10, y, x1, y + lh), OCG_COL_TEXT);
    }
    {
        int asked = 0;
        for (uint16_t i = 0; i < p->n_invitees; i++) {
            int stayed = 0;
            for (uint16_t k = 0; k < p->n_stays; k++) if (p->stays[k].user_id == p->invitees[i].user_id) stayed = 1;
            if (stayed) continue;
            if (!asked++) PAGE_HEAD("Asked, and not in it");
            const char *nm = oca_model_user_name(m, p->invitees[i].user_id);
            char line[160];
            snprintf(line, sizeof line, "%s%s", (nm && nm[0]) ? nm : "someone",
                     p->invitees[i].declined_at ? " · declined" : "");
            ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(x0 + 10, y, x1, y + lh), OCG_COL_MUTED);
            y += lh;
        }
    }
    if (p->n_events) {
        PAGE_HEAD("Timeline");
        for (uint16_t i = 0; i < p->n_events; i++, y += lh) {
            const oca_call_event_view *e = &p->events[i];
            const char *nm = oca_model_user_name(m, e->user_id);
            char a[16], line[OCW_CALL_SUBJECT_MAX + 120];
            clock_text(e->at, a, sizeof a);
            if (e->kind == OCW_CALL_EV_SUBJECT)
                snprintf(line, sizeof line, "%s  %s renamed the call “%s”", a, (nm && nm[0]) ? nm : "someone", e->detail);
            else
                snprintf(line, sizeof line, "%s  %s %s", a, (nm && nm[0]) ? nm : "someone", call_event_words(e->kind));
            ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(x0 + 10, y, x1, y + lh), OCG_COL_TEXT);
        }
    }
    if (p->has_transcript) {
        PAGE_HEAD("Transcript");
        for (uint32_t i = 0; i < p->n_lines; i++) {
            const oca_call_line_view *l = &p->lines[i];
            const char *nm = oca_model_user_name(m, l->speaker);
            char who[80];
            snprintf(who, sizeof who, "%u:%02u  %s", l->start_ms / 60000, (l->start_ms / 1000) % 60,
                     (nm && nm[0]) ? nm : "someone");
            ocg_draw_text(rt, who, ocg_draw_meta(), ocg_draw_rf(x0 + 10, y, x0 + OCG_UIS(170), y + lh), OCG_COL_MUTED);
            ocg_draw_text(rt, l->text ? l->text : "", ocg_draw_ui(), ocg_draw_rf(x0 + OCG_UIS(176), y, x1, y + lh), OCG_COL_TEXT);
            y += lh;
        }
        if (p->n_lines < p->n_lines_total) {
            ocg_rectf mb = ocg_draw_rf(x0 + 10, y + 6, x0 + 10 + ocg_msgtext_call_button_w("Show more", -1), y + 6 + OCG_UIS(34));
            ocg_msgtext_call_button(rt, mb, -1, "Show more", 0, 0);
            ocg_msgtext_call_btn_add(mb, OCG_CH_TMORE, "callpage.transcript.more", "Show more of the transcript");
        }
    }
    #undef PAGE_HEAD
    ocg_gfx_clip_pop(rt);
    /* How far it scrolls: what was laid out past the body. */
    g_cpage_scroll_max = (y + g_cpage_scroll - ytop) - (body.bottom - body.top) + OCG_UIS(24);
    if (g_cpage_scroll_max < 0) g_cpage_scroll_max = 0;
    if (g_cpage_scroll > g_cpage_scroll_max) g_cpage_scroll = g_cpage_scroll_max;
}

/* Captions (CALLS.md §8.5): what was said last in a transcribed call, over the
 * stage's foot, for a viewer who turned them on. Each shows for CAPTION_MS from
 * when it came, then goes over CAPTION_FADE_MS. */
#define CAPTION_MS      6000u
#define CAPTION_FADE_MS 500u

static int caption_live(const oca_model *m, int i, uint64_t now) {
    return now - m->captions[i].at_ms < CAPTION_MS + CAPTION_FADE_MS;
}

static int captions_showing(const oca_model *m) {
    if (!m || !m->in_call || !m->call.tr_on || !ocg_prefs_call_captions()) return 0;
    for (int i = 0; i < m->n_captions; i++) if (caption_live(m, i, ocg_ui_now_ms())) return 1;
    return 0;
}

static void draw_captions(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    if (!captions_showing(m)) return;
    uint64_t now = ocg_ui_now_ms();
    float w = body.right - body.left - 48, y = body.bottom - OCG_UIS(184);
    if (w > OCG_UIS(680)) w = OCG_UIS(680);
    float x = (body.left + body.right - w) / 2;
    for (int i = m->n_captions; i-- > 0; ) {          /* the newest lowest */
        if (!caption_live(m, i, now)) continue;
        const char *who = oca_model_user_name(m, m->captions[i].speaker);
        char line[OCA_CAPTION_MAX + 80];
        snprintf(line, sizeof line, "%s: %s", who && who[0] ? who : "someone", m->captions[i].text);
        int nl = ocg_draw_text_lines(line, ocg_draw_meta_w(), w - 24);
        if (nl > 3) nl = 3;
        float h = OCG_UIS(19) * (float)(nl < 1 ? 1 : nl) + 10;
        uint64_t age = now - m->captions[i].at_ms;
        float a = age <= CAPTION_MS ? 1.0f : 1.0f - (float)(age - CAPTION_MS) / (float)CAPTION_FADE_MS;
        ocg_rectf r = ocg_draw_rf(x, y - h, x + w, y);
        if (r.top < body.top + OCG_UIS(60)) break;
        ocg_draw_fill_round_a(rt, r, OCG_R_CONTROL, 0x000000, 0.78f * a);
        if (a > 0.5f) ocg_draw_text(rt, line, ocg_draw_meta_w(), ocg_draw_rf(r.left + 12, r.top + 5, r.right - 12, r.bottom - 3), 0xFFFFFF);
        char aid[32];
        snprintf(aid, sizeof aid, "call.caption.%d", i);
        ocg_draw_control(aid, line, r);
        y = r.top - 4;
    }
}

void ocg_calls_draw_call_page(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) { call_page_region(rt, m, reg); }

/* One of the call view header's buttons, as it is laid out. */
typedef struct { int on; const char *label; int icon; float w; } hdr_btn;

/* The buttons of the call's bar that can be an icon alone and are always there, between
 * Mute and Leave: the camera, Share, React, Invite and Settings. */
enum { CALL_BAR_ICONS = 5 };

void ocg_calls_draw_call_view(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    /* The buttons are the frame's (ocg_calls_call_rects_reset): the sidebar's Calls rows
     * drawn before this keep theirs. */
    g_share_stage = ocg_draw_rf(0, 0, 0, 0);
    char lbl[OCW_CALL_SUBJECT_MAX + 1], sub[200];
    const oca_call_view *v = view_call(m);
    int in = ocg_ui_call_here(m) && g_call_view_id && m->call.call_id == g_call_view_id;
    int back = !in && call_back_here(m) && g_call_view_id && m->call.call_id == g_call_view_id;
    snprintf(lbl, sizeof lbl, "%s", v && v->subject[0] ? v->subject : m->call_pending ? "Starting the call" : "Call");
    if (back) {
        rejoin_line(m, sub, sizeof sub);
    } else if (in) {
        char dur[16];
        ocg_msgtext_call_duration(m->call.started_at, dur, sizeof dur);
        snprintf(sub, sizeof sub, "In the call \u00B7 %s \u00B7 %u %s \u00B7 end-to-end encrypted", dur,
                 (unsigned)m->call.n_parts, m->call.n_parts == 1 ? "person" : "people");
        /* Transcribed (REQ-306): said to everyone in it, with whose speech is taken. */
        if (m->call.tr_on) {
            size_t n = strlen(sub);
            snprintf(sub + n, sizeof sub - n, " \u00B7 Transcribing: ");
            for (int i = 0; i < m->call.n_tr_consent; i++) {
                const char *tn = oca_model_user_name(m, m->call.tr_consent[i]);
                n = strlen(sub);
                snprintf(sub + n, sizeof sub - n, "%s%s", i ? ", " : "", (tn && tn[0]) ? tn : "someone");
            }
            if (!m->call.n_tr_consent) { n = strlen(sub); snprintf(sub + n, sizeof sub - n, "nobody yet"); }
        }
    } else if (v) {
        const char *st = oca_model_user_name(m, v->starter);
        snprintf(sub, sizeof sub, "Call started by %s \u00B7 %u in it", (st && st[0]) ? st : "someone",
                 (unsigned)v->n_parts);
    } else {
        snprintf(sub, sizeof sub, "No call here right now");
    }
    /* The header's buttons, right to left: the chat, the page, and in a call
     * Record, the layout and the self-view. Measured first: beside the title when
     * they leave it a readable width, so it ends where they begin; otherwise on a
     * row of their own under it, the title keeping the whole width. */
    int has_buttons = oca_model_channel((oca_model *)m, ocg_ui_call_view_ch()) != NULL;
    enum { HB_CHAT, HB_PAGE, HB_REC, HB_LAYOUT, HB_SELF, HB_N };
    hdr_btn hb[HB_N];
    memset(hb, 0, sizeof hb);
    float total = 0;
    if (has_buttons) {
        hb[HB_CHAT] = (hdr_btn){ 1, ocg_ui_call_chat_hidden() ? "Show chat" : "Hide chat", OCP_ICON_MESSAGE, 0 };
        hb[HB_PAGE] = (hdr_btn){ 1, "Details", OCP_ICON_INFO, 0 };
        if (in && oca_model_has_capability(m, OCW_CAP_CALL_RECORDING))
            hb[HB_REC] = (hdr_btn){ 1, m->call.recording ? "Stop recording" : "Record", -1, 0 };
        if (in) {
            hb[HB_LAYOUT] = (hdr_btn){ 1, ocg_prefs_call_layout() ? "Grid view" : "Speaker view", -1, 0 };
            hb[HB_SELF] = (hdr_btn){ 1, ocg_prefs_selfview() == 0 ? "Shrink self-view" : ocg_prefs_selfview() == 1
                                       ? "Hide self-view" : "Show self-view", -1, 0 };
        }
        for (int k = 0; k < HB_N; k++)
            if (hb[k].on) { hb[k].w = ocg_msgtext_call_button_w(hb[k].label, hb[k].icon) + (k == HB_REC ? OCG_UIS(14) : 0);
                            total += hb[k].w + (total > 0 ? 10 : 0); }
    }
    int below = has_buttons && reg.right - 24 - total - OCG_UIS(6) < reg.left + 20 + OCG_UIS(160);
    float text_right = has_buttons && !below ? reg.right - 24 - total - OCG_UIS(6) : reg.right - 20;
    ocg_rectf body = ocg_msgtext_view_header_to(rt, reg, lbl, sub, text_right);
    ocg_draw_control("call.title", lbl, ocg_draw_rf(reg.left + 20, reg.top, text_right, reg.top + 34.0f));
    if (has_buttons) {
        float hh = body.top - reg.top;
        float row_top = below ? body.top + OCG_UIS(8) : reg.top + (hh - OCG_UIS(32)) / 2;
        if (below) {   /* rows of their own, as many as they need, the body below them */
            int rows = 1;
            float rx = reg.right - 24;
            for (int k = 0; k < HB_N; k++) {
                if (!hb[k].on) continue;
                if (rx - hb[k].w < reg.left + 20 && rx < reg.right - 24) { rows++; rx = reg.right - 24; }
                rx -= hb[k].w + 10;
            }
            float band = OCG_UIS(8) + (float)rows * OCG_UIS(40);
            ocg_draw_fill(rt, ocg_draw_rf(reg.left, body.top, reg.right, body.top + band), OCG_COL_HEADER);
            ocg_draw_fill(rt, ocg_draw_rf(reg.left, body.top + band - 1, reg.right, body.top + band), OCG_COL_BORDER);
            body.top += band;
        }
        float x = reg.right - 24;
        for (int k = 0; k < HB_N; k++) {
            if (!hb[k].on) continue;
            if (below && x - hb[k].w < reg.left + 20 && x < reg.right - 24) { x = reg.right - 24; row_top += OCG_UIS(40); }   /* the next row */
            ocg_rectf b = ocg_draw_rf(x - hb[k].w, row_top, x, row_top + OCG_UIS(32));
            x = b.left - 10;
            switch (k) {
            case HB_CHAT:
                ocg_msgtext_call_button(rt, b, OCP_ICON_MESSAGE, hb[k].label, !ocg_ui_call_chat_hidden(), 0);
                ocg_msgtext_call_btn_add(b, OCG_CC_CHAT, "call.chat", hb[k].label);
                break;
            case HB_PAGE:
                ocg_msgtext_call_button(rt, b, OCP_ICON_INFO, "Details", 0, 0);
                ocg_msgtext_call_btn_add(b, OCG_CC_PAGE_OPEN, "call.page", "The call's page");
                break;
            case HB_REC:   /* Record (CALLS.md §8), in a call where the daemon records them */
                ocg_msgtext_call_button(rt, b, -1, "", m->call.recording, 0);
                ocg_draw_fill_round(rt, ocg_draw_rf(b.left + OCG_UIS(12), (b.top + b.bottom) / 2 - OCG_UIS(5), b.left + OCG_UIS(22),
                                  (b.top + b.bottom) / 2 + OCG_UIS(5)), OCG_UIS(5), OCG_REC_RED);
                ocg_draw_text(rt, hb[k].label, ocg_draw_ui(), ocg_draw_rf(b.left + OCG_UIS(28), b.top, b.right - 6, b.bottom),
                          m->call.recording ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
                ocg_msgtext_call_btn_add(b, OCG_CC_RECORD, "call.record", m->call.recording ? "Recording: on. Stop recording"
                                                                              : "Recording: off. Record the call");
                break;
            case HB_LAYOUT:   /* the grid, or the speaker large (REQ-160): one click between them */
                ocg_msgtext_call_button(rt, b, -1, hb[k].label, 0, 0);
                ocg_msgtext_call_btn_add(b, OCG_CC_LAYOUT, "call.layout", ocg_prefs_call_layout() ? "Layout: speaker. Switch to the grid"
                                                                          : "Layout: grid. Switch to the speaker");
                break;
            default:          /* self-view: among the others, small, or hidden */
                ocg_msgtext_call_button(rt, b, -1, hb[k].label, ocg_prefs_selfview() != 0, 0);
                ocg_msgtext_call_btn_add(b, OCG_CC_SELFVIEW, "call.selfview", ocg_prefs_selfview() == 0 ? "Self-view: shown. Shrink it"
                                                              : ocg_prefs_selfview() == 1 ? "Self-view: small. Hide it"
                                                                                : "Self-view: hidden. Show it");
                break;
            }
        }
    }

    /* A refusal, said in words rather than as a code, for a few seconds from
     * when it ARRIVED -- not from when this view was next drawn, or an old one
     * greets you later as if it were news. */
    if (m->call_error && m->call_error_seq && ocg_ui_now_ms() - g_call_err_at < 8000) {
        const char *why = m->call_error == OCW_ERR_CALL_FULL ? "The call is full."
                        : m->call_error == OCW_ERR_NOT_CALL_STARTER ? "Only the person who started the call can end it for everyone."
                        : m->call_error == OCW_ERR_CALL_UNAVAILABLE ? "Calls are unavailable on this server right now."
                        : m->call_error == OCW_ERR_NOT_A_MEMBER ? "You cannot join a call in a conversation you cannot read."
                        : m->call_error == OCW_ERR_CALLS_RESTRICTED ? "Only some people can start a call from this channel."
                        : m->call_error == OCW_ERR_SHARE_LIMIT ? "Four people are sharing already. You can share once one of them stops."
                        : m->call_error == OCW_ERR_STT_UNAVAILABLE ? "Transcription is unavailable on this server right now."
                        : "The call could not be joined.";
        ocg_draw_text(rt, why, ocg_draw_meta(), ocg_draw_rf(body.left + 24, body.top + 6, body.right - 24, body.top + 26), OCG_COL_DANGER);
    }

    occ_call_stats st;
    memset(&st, 0, sizeof st);
    if (in && g_call_engine) occ_call_engine_stats(g_call_engine, &st);

    /* Recorded (CALLS.md §8): the mark, to everyone in it and everyone asked. */
    if ((in || back) ? m->call.recording : v && v->recording) {
        uint64_t by = (in || back) ? m->call.rec_by : v->rec_by;
        float w = ocg_msgtext_rec_mark_w(m, by, 1, in);
        ocg_msgtext_draw_rec_mark(rt, m, body.right - 24 - w, body.top + 6 + OCG_UIS(12), by, 1, in, "call");
    }
    /* A recorded call, before joining it -- or joined, and nothing sent yet:
     * the notice, and Join, which says it was seen. */
    int gated = in && g_call_engine && occ_call_engine_recording_gated(g_call_engine);
    if (gated) {
        ocg_rectf card = ocg_draw_rf(body.left + 24, body.top + OCG_UIS(60), body.right - 24, body.top + OCG_UIS(220));
        if (card.right - card.left > OCG_UIS(560)) {
            float cx = (card.left + card.right) / 2;
            card.left = cx - OCG_UIS(280); card.right = cx + OCG_UIS(280);
        }
        ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_SELECT);
        ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_REC_RED, 1.5f);
        ocg_draw_fill_round(rt, ocg_draw_rf(card.left + OCG_UIS(20), card.top + OCG_UIS(26), card.left + OCG_UIS(34), card.top + OCG_UIS(40)), OCG_UIS(7), OCG_REC_RED);
        ocg_draw_text(rt, "This call is being recorded.", ocg_draw_ui_b(),
                  ocg_draw_rf(card.left + OCG_UIS(44), card.top + OCG_UIS(18), card.right - 20, card.top + OCG_UIS(48)), OCG_COL_TEXT);
        /* Two short lines rather than one cut off in a narrow view. */
        ocg_draw_text(rt, gated ? "Your microphone and camera wait." : "Everyone in it is told it is.",
                  ocg_draw_meta(), ocg_draw_rf(card.left + OCG_UIS(44), card.top + OCG_UIS(48), card.right - 20, card.top + OCG_UIS(70)), OCG_COL_MUTED);
        ocg_draw_text(rt, "Nothing of yours is sent until you join.",
                  ocg_draw_meta(), ocg_draw_rf(card.left + OCG_UIS(44), card.top + OCG_UIS(70), card.right - 20, card.top + OCG_UIS(92)), OCG_COL_MUTED);
        float jy = card.bottom - OCG_UIS(58), jx = card.left + OCG_UIS(44);
        ocg_rectf jb = ocg_draw_rf(jx, jy, jx + ocg_msgtext_call_button_w("Join", OCP_ICON_PHONE), jy + OCG_UIS(40));
        ocg_msgtext_call_button(rt, jb, OCP_ICON_PHONE, "Join", 1, 0);
        ocg_msgtext_call_btn_add(jb, OCG_CC_REC_JOIN, "call.rec.join", "Join the recorded call");
        ocg_rectf cb2 = ocg_draw_rf(jb.right + 10, jy, jb.right + 10 + ocg_msgtext_call_button_w(gated ? "Leave" : "Cancel", -1), jy + OCG_UIS(40));
        ocg_msgtext_call_button(rt, cb2, -1, gated ? "Leave" : "Cancel", 0, 0);
        ocg_msgtext_call_btn_add(cb2, gated ? OCG_CC_LEAVE : OCG_CC_REC_CANCEL, gated ? "call.rec.leave" : "call.rec.cancel",
                     gated ? "Leave" : "Cancel");
        return;
    }

    uint64_t people[OCW_MAX_CALL_PARTICIPANTS];
    int np = 0;
    if (in || back) for (int i = 0; i < m->call.n_parts && np < 32; i++) {
        if (m->call.recorder[i]) continue;           /* the Recorder is the mark, not a card */
        if (in && ocg_prefs_selfview() && m->call.parts[i] == m->user_id && m->call.n_parts > 1) continue;   /* small, or hidden */
        people[np++] = m->call.parts[i];
    }
    else if (v) for (int i = 0; i < v->n_parts && np < 32; i++) people[np++] = v->parts[i];
    if (in && g_call_engine && np > 1) {
        /* Raised hands first, in the order they went up (CALLS.md §5.8). */
        int64_t at[OCW_MAX_CALL_PARTICIPANTS];
        for (int i = 0; i < np; i++) {
            at[i] = 0;
            if (people[i] == m->user_id) at[i] = occ_call_engine_hand(g_call_engine) ? occ_call_engine_hand_at(g_call_engine) : 0;
            else for (int k = 0; k < st.n_peers; k++) if (st.peers[k].user_id == people[i] && st.peers[k].hand) at[i] = st.peers[k].hand_at;
        }
        int order[OCW_MAX_CALL_PARTICIPANTS], nh = occ_hands_order(at, np, order);
        if (nh) {
            uint64_t re[OCW_MAX_CALL_PARTICIPANTS];
            int k = 0;
            for (int i = 0; i < nh; i++) re[k++] = people[order[i]];
            for (int i = 0; i < np; i++) if (!at[i]) re[k++] = people[i];
            memcpy(people, re, (size_t)np * sizeof people[0]);
        }
    }
    float cardw = OCG_UIS(176.0f), cardh = OCG_UIS(150.0f), gap = OCG_UIS(14.0f);
    float gx = body.left + 24, gy = body.top + 36;

    /* Sharing a screen (REQ-161). Your own share is said, not shown: a picture
     * of it would contain itself, smaller, for ever. */
    uint64_t other = share_other(m);
    if (in && share_self(m)) {
        ocg_rectf ban = ocg_draw_rf(body.left + 24, body.top + 30, body.right - 24, body.top + 30 + OCG_UIS(56));
        ocg_draw_fill_round(rt, ban, OCG_R_CONTROL, OCG_COL_SELECT);
        ocg_draw_lucide(rt, OCP_ICON_SCREEN_SHARE, ocg_draw_rf(ban.left + OCG_UIS(14), ban.top + OCG_UIS(16), ban.left + OCG_UIS(38),
                                                ban.top + OCG_UIS(40)), OCG_COL_ONLINE);
        char yl[200];
        snprintf(yl, sizeof yl, "You're sharing %s", ocg_bars_share_name()[0] ? ocg_bars_share_name() : "your screen");
        /* Stop sharing, on the banner that says you are. */
        float sw = ocg_msgtext_call_button_w("Stop sharing", OCP_ICON_SCREEN_SHARE_OFF);
        ocg_rectf sb = ocg_draw_rf(ban.right - OCG_UIS(12) - sw, ban.top + OCG_UIS(10), ban.right - OCG_UIS(12), ban.bottom - OCG_UIS(10));
        ocg_msgtext_call_button(rt, sb, OCP_ICON_SCREEN_SHARE_OFF, "Stop sharing", 0, 1);
        ocg_msgtext_call_btn_add(sb, OCG_CC_SHARE_STOP, "call.share.banner.stop", "Stop sharing");
        /* Whether the others may draw on it (CALLS.md §6.10): on until turned off. */
        int dr = g_call_engine ? occ_call_engine_my_drawing(g_call_engine) : 1;
        float dw2 = ocg_msgtext_call_button_w("Allow drawing", OCP_ICON_SQUARE_PEN);
        ocg_rectf db = ocg_draw_rf(sb.left - 8 - dw2, sb.top, sb.left - 8, sb.bottom);
        ocg_msgtext_call_button(rt, db, OCP_ICON_SQUARE_PEN, "Allow drawing", dr, 0);
        ocg_msgtext_call_btn_add(db, OCG_CC_SHARE_DRAW, "call.share.drawing", dr ? "Allow drawing: on" : "Allow drawing: off");
        sb.left = db.left;
        ocg_draw_text(rt, yl, ocg_draw_ui_b(), ocg_draw_rf(ban.left + OCG_UIS(50), ban.top + OCG_UIS(6), sb.left - 12, ban.top + OCG_UIS(30)),
                  OCG_COL_TEXT);
        {   /* Who is drawing on it, while their stroke shows: the sharer sees no
             * picture of their own screen here, so this is how they know. */
            uint64_t who = g_call_engine ? occ_call_engine_drawer(g_call_engine) : 0;
            char dl[160];
            if (who) {
                const char *wn = oca_model_user_name(m, who);
                snprintf(dl, sizeof dl, "%s is drawing on it.", wn && wn[0] ? wn : "Someone");
                ocg_ui_invalidate();
            } else {
                snprintf(dl, sizeof dl, "Everyone in the call can see it.");
            }
            ocg_draw_text(rt, dl, ocg_draw_meta(),
                      ocg_draw_rf(ban.left + OCG_UIS(50), ban.top + OCG_UIS(28), sb.left - 12, ban.bottom - 4), OCG_COL_MUTED);
        }
        gy += OCG_UIS(66);
    }
    if (other) {
        /* Someone else's screen takes the stage, fitted; the people become a row
         * of faces under it, as they do in a Slack huddle. */
        share_frame_update();
        const char *sn = oca_model_user_name(m, other);
        char sl[160];
        snprintf(sl, sizeof sl, "%s is sharing their screen", (sn && sn[0]) ? sn : "Someone");
        float ty = body.top + 30, th = OCG_UIS(30);
        const char *al = g_share_actual ? "Fit to window" : "Actual size";
        ocg_rectf ab = ocg_draw_rf(body.right - 24 - ocg_msgtext_call_button_w(al, -1), ty, body.right - 24, ty + th);
        ocg_rectf fb = ocg_draw_rf(ab.left - 8 - ocg_msgtext_call_button_w("Full screen", OCP_ICON_MAXIMIZE), ty, ab.left - 8, ty + th);
        uint64_t sh[OCW_MAX_CALL_SHARERS];
        int nsh = share_others(m, sh);
        if (nsh > 1) {
            /* Several sharing: a choice of whose screen to see, the one shown
             * marked (REQ-161). */
            float px = body.left + 24;
            for (int i = 0; i < nsh; i++) {
                const char *pn = oca_model_user_name(m, sh[i]);
                char pl[96], pname[120], aid[32];
                snprintf(pl, sizeof pl, "%s", (pn && pn[0]) ? pn : "Someone");
                float pw = ocg_msgtext_call_button_w(pl, OCP_ICON_SCREEN_SHARE);
                if (px + pw > fb.left - 8) break;
                ocg_rectf pb = ocg_draw_rf(px, ty, px + pw, ty + th);
                ocg_msgtext_call_button(rt, pb, OCP_ICON_SCREEN_SHARE, pl, sh[i] == other, 0);
                snprintf(pname, sizeof pname, "%s's screen%s", pl, sh[i] == other ? ", shown" : "");
                snprintf(aid, sizeof aid, "call.share.pick.%d", i);
                ocg_msgtext_call_btn_add(pb, OCG_CC_SHAREPICK0 + i, aid, pname);
                px = pb.right + 8;
            }
        } else {
            ocg_draw_text(rt, sl, ocg_draw_ui_b(), ocg_draw_rf(body.left + 24, ty, fb.left - 8, ty + th), OCG_COL_TEXT);
        }
        ocg_msgtext_call_button(rt, fb, OCP_ICON_MAXIMIZE, "Full screen", 0, 0);
        ocg_msgtext_call_btn_add(fb, OCG_CC_SHARE_FULL, "call.share.fullscreen", "Full screen");
        ocg_msgtext_call_button(rt, ab, -1, al, g_share_actual, 0);
        ocg_msgtext_call_btn_add(ab, OCG_CC_SHARE_ACTUAL, "call.share.actualsize", al);
        float tile_h = OCG_UIS(96), tile_w = tile_h * 4 / 3, strip = tile_h + OCG_UIS(10);
        ocg_rectf stage = ocg_draw_rf(body.left + 24, ty + th + 8, body.right - 24, body.bottom - OCG_UIS(176) - strip);
        if (stage.bottom > stage.top + OCG_UIS(60)) draw_share_stage(rt, stage);
        /* Who is in it, under the picture: a tile each -- their camera when it is
         * on, their face when it is not -- with their name and the speaking ring,
         * so a viewer still sees who is talking (REQ-160, REQ-161). */
        float ax = body.left + 24, ay = stage.bottom + 10;
        for (int i = 0; i < np; i++) {
            if (ax + tile_w > body.right - 24) break;
            draw_call_tile(rt, m, &st, people[i], ocg_draw_rf(ax, ay, ax + tile_w, ay + tile_h));
            ax += tile_w + OCG_UIS(10);
        }
        np = 0;                                  /* no cards */
    }

    /* The speaker layout (REQ-160): whoever is speaking large, the rest in a
     * strip under them -- as the stage is under a share. The one shown large
     * stays until someone else speaks. */
    if (in && ocg_prefs_call_layout() == 1 && np >= 2) {
        int have = 0;
        for (int i = 0; i < np; i++) if (people[i] == g_call_speaker && people[i] != m->user_id) have = 1;
        for (int k = 0; k < st.n_peers; k++)
            if (st.peers[k].speaking) { g_call_speaker = st.peers[k].user_id; have = 1; break; }
        if (!have) for (int i = 0; i < np && !have; i++) if (people[i] != m->user_id) { g_call_speaker = people[i]; have = 1; }
        float th = OCG_UIS(96), tw = th * 4 / 3, bottom = body.bottom - OCG_UIS(176);
        ocg_rectf big = ocg_draw_rf(body.left + 24, gy, body.right - 24, bottom - th - OCG_UIS(12));
        int bi = 0;
        for (int i = 0; i < np; i++) if (people[i] == g_call_speaker) bi = i;
        if (big.bottom > big.top + OCG_UIS(80)) draw_call_card(rt, m, &st, people[bi], bi, big, in, back, 1);
        float tx = body.left + 24, ty = bottom - th;
        for (int i = 0; i < np; i++) {
            if (i == bi) continue;
            if (tx + tw > body.right - 24) break;
            draw_call_tile(rt, m, &st, people[i], ocg_draw_rf(tx, ty, tx + tw, ty + th));
            tx += tw + OCG_UIS(10);
        }
        np = 0;                                  /* no grid */
    }

    /* The people: a card each, with a ring while they speak and a mark when
     * they say they are muted -- sized to fill the stage between the header and
     * the controls, rather than small cards in a corner of it. The arrangement
     * of columns that gives the largest card wins. */
    float stage_w = body.right - 24 - gx, stage_h = body.bottom - OCG_UIS(176) - gy;
    int cols = 1;
    if (np > 0 && stage_w > 0 && stage_h > 0) {
        float best = 0;
        /* Two people always side by side, as Slack and Zoom show them: on a
         * narrow stage (the chat open) one column would win, stacking them. */
        for (int c = np == 2 ? 2 : 1; c <= np; c++) {
            int rows = (np + c - 1) / c;
            float cw = (stage_w - gap * (float)(c - 1)) / (float)c;
            float chh = (stage_h - gap * (float)(rows - 1)) / (float)rows;
            float w = cw < chh * 1.25f ? cw : chh * 1.25f;        /* five wide to four high */
            /* Measured as drawn, capped; a tie goes to more columns, so two
             * people sit side by side, not one above the other. */
            if (w > OCG_UIS(420)) w = OCG_UIS(420);
            if (w >= best) { best = w; cols = c; }
        }
        /* Two people face each other, left and right, as in a conversation,
         * while each card can still be a fair size; stacked only on a stage
         * too narrow for that. */
        if (np == 2 && cols == 1) {
            float cw = (stage_w - gap) / 2, w = cw < stage_h * 1.25f ? cw : stage_h * 1.25f;
            if (w > OCG_UIS(420)) w = OCG_UIS(420);
            if (w >= OCG_UIS(180)) { best = w; cols = 2; }
        }
        /* Two, below the usual floor, still fit side by side. */
        if (best > OCG_UIS(140) || (np == 2 && best > 0)) {
            cardw = best > OCG_UIS(420) ? OCG_UIS(420) : best;
            cardh = cardw / 1.25f;
        }
        /* Centred in the stage. */
        int rows = (np + cols - 1) / cols;
        float used_w = cardw * (float)cols + gap * (float)(cols - 1);
        float used_h = cardh * (float)rows + gap * (float)(rows - 1);
        if (used_w < stage_w) gx += (stage_w - used_w) / 2;
        if (used_h < stage_h) gy += (stage_h - used_h) / 2;
    }
    for (int i = 0; i < np; i++) {
        float cx = gx + (float)(i % cols) * (cardw + gap), cy = gy + (float)(i / cols) * (cardh + gap);
        if (cy + cardh > body.bottom - OCG_UIS(176) + 1) break;
        draw_call_card(rt, m, &st, people[i], i, ocg_draw_rf(cx, cy, cx + cardw, cy + cardh), in, back, 0);
    }
    /* Self-view, small: in the stage's corner, over whatever is under it. */
    if (in && ocg_prefs_selfview() == 1 && m->call.n_parts > 1) {
        float tw = OCG_UIS(160), th = OCG_UIS(120), sb = body.bottom - OCG_UIS(176) - 8;
        g_self_tile = ocg_draw_rf(body.right - 24 - tw, sb - th, body.right - 24, sb);
        draw_call_tile(rt, m, &st, m->user_id, g_self_tile);
    }
    /* Who has been asked and has not come. */
    const oca_call_view *iv = in ? &m->call : v;
    if (iv && iv->n_invited) {
        char names[240] = "Invited: ";
        for (int i = 0; i < iv->n_invited && i < 8; i++) {
            const char *n = oca_model_user_name(m, iv->invited[i]);
            size_t at = strlen(names);
            snprintf(names + at, sizeof names - at, "%s%s", i ? ", " : "", (n && n[0]) ? n : "someone");
        }
        ocg_draw_text(rt, names, ocg_draw_meta(), ocg_draw_rf(body.left + 24, body.bottom - OCG_UIS(170), body.right - 24, body.bottom - OCG_UIS(148)),
                  OCG_COL_MUTED);
    }

    /* The controls, along the bottom. */
    float by = body.bottom - OCG_UIS(64), bh = OCG_UIS(40), x = body.left + 24;
    /* Toasts stand above the controls, and the line of who is invited, never
     * on them. */
    ocg_toasts_toast_floor_set(iv && iv->n_invited ? body.bottom - OCG_UIS(176) : by - OCG_UIS(8));
    ocg_rectf b;
    if (back) {
        b = ocg_draw_rf(x, by, x + ocg_msgtext_call_button_w("Leave", OCP_ICON_PHONE_OFF), by + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_PHONE_OFF, "Leave", 0, 1);
        ocg_msgtext_call_btn_add(b, OCG_CC_LEAVE, "call.leave", "Leave");
        return;
    }
    if (!in) {
        if (!np && !v) {
            ocg_msgtext_draw_empty(rt, ocg_draw_rf(body.left, body.top, body.right, body.bottom - OCG_UIS(80)), OCP_ICON_PHONE,
                             "No call here", "Start one, and everyone in the conversation is asked to join.",
                             NULL, NULL);
            b = ocg_draw_rf(x, by, x + ocg_msgtext_call_button_w("Start a call", OCP_ICON_PHONE), by + bh);
            ocg_msgtext_call_button(rt, b, OCP_ICON_PHONE, "Start a call", 1, 0);
            ocg_msgtext_call_btn_add(b, OCG_CC_JOIN, "call.start", "Start a call");
            return;
        }
        int pending = m->call_pending && !ocg_ui_call_here(m);
        b = ocg_draw_rf(x, by, x + ocg_msgtext_call_button_w(pending ? "Joining\u2026" : "Join", OCP_ICON_PHONE), by + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_PHONE, pending ? "Joining\u2026" : "Join", 1, 0);
        ocg_msgtext_call_btn_add(b, OCG_CC_JOIN, "call.join", "Join");
        x = b.right + 10;
        if (v && oca_model_call_invited(v, m->user_id)) {
            b = ocg_draw_rf(x, by, x + ocg_msgtext_call_button_w("Decline", -1), by + bh);
            ocg_msgtext_call_button(rt, b, -1, "Decline", 0, 0);
            ocg_msgtext_call_btn_add(b, OCG_CC_DECLINE, "call.decline", "Decline");
        }
        return;
    }
    /* One bar: Mute, Share screen, Invite, Settings and Leave, in that order;
     * End for everyone -- the starter's alone -- apart at the far end, so a hand
     * reaching for Leave does not find it, and asked before it acts. */
    int muted = st.muted;
    float row1 = by - bh - OCG_UIS(10);
    if (ocg_toasts_toast_floor() > row1 - OCG_UIS(30)) ocg_toasts_toast_floor_set(row1 - OCG_UIS(30));   /* ...the bar's hint */
    float rx = body.right - 24;
    ocg_rectf endb = ocg_draw_rf(0, 0, 0, 0);
    const char *end_label = "End for everyone";
    if (m->call.starter == m->user_id) {
        /* The shortest the row before it can be -- Mute, the five as icons,
         * Leave -- decides End's label before anything is laid out: when that
         * row does not fit beside "End for everyone" and its gap, End says only
         * "End", so the row never runs under it. */
        float iw = OCG_UIS(46), mw = ocg_msgtext_call_button_w(muted ? "Unmute" : "Mute", OCP_ICON_MIC);
        float shortest = mw + 10 + CALL_BAR_ICONS * (iw + 10) + ocg_msgtext_call_button_w("Leave", OCP_ICON_PHONE_OFF);
        float gap = OCG_UIS(40);
        if (x + shortest > rx - ocg_msgtext_call_button_w(end_label, -1) - gap) { end_label = "End"; gap = OCG_UIS(16); }
        endb = ocg_draw_rf(rx - ocg_msgtext_call_button_w(end_label, -1), by, rx, by + bh);
        rx = endb.left - gap;                         /* a gap, not a neighbour */
    }

    b = ocg_draw_rf(x, by, x + ocg_msgtext_call_button_w(muted ? "Unmute" : "Mute", OCP_ICON_MIC), by + bh);
    ocg_msgtext_call_button(rt, b, muted ? OCP_ICON_MIC_OFF : OCP_ICON_MIC, muted ? "Unmute" : "Mute", muted, 0);
    {   /* The microphone's level, on Mute: what you are sending, where you would stop it. */
        float lv = muted ? 0 : level_shown(st.mic_level);
        ocg_draw_fill(rt, ocg_draw_rf(b.left + 10, b.bottom - 5, b.left + 10 + (b.right - b.left - 20) * lv, b.bottom - 3),
             st.speaking ? CALL_SPEAKING : OCG_COL_MUTED);
    }
    ocg_msgtext_call_btn_add(b, OCG_CC_MUTE, "call.mute", muted ? "Microphone: muted" : "Microphone: on");
    g_call_mute_btn = b;
    x = b.right + 10;
    /* What follows Mute, shortened from the left to fit before End for
     * everyone rather than running under it: the camera's label first, then
     * Share's, then Invite's and Settings' -- each keeps its icon and its name
     * for a screen reader. Leave always says what it does. */
    float icon_w = OCG_UIS(46);
    float leave_w = ocg_msgtext_call_button_w("Leave", OCP_ICON_PHONE_OFF);
    /* Last, Leave itself: when even the shortest row -- Mute, the icons and
     * Leave -- does not fit before End, Leave is its icon too, named Leave
     * for a screen reader, rather than running under End. */
    int leave_icon = x + CALL_BAR_ICONS * (icon_w + 10) + leave_w > rx;
    /* And when that does not fit either, two rows: Share, React, Invite and
     * Settings above, where the hint is otherwise; Mute, the camera, Leave
     * and End below, as near the hand as ever. */
    const int two = x + CALL_BAR_ICONS * (icon_w + 10) + icon_w > rx;
    if (two) leave_icon = x + icon_w + 10 + leave_w > rx;
    if (leave_icon) leave_w = icon_w;
    const float ry = two ? row1 : by;                 /* where those four are */
    float inv_w = ocg_msgtext_call_button_w("Invite", OCP_ICON_USER_PLUS), set_w = ocg_msgtext_call_button_w("Settings", OCP_ICON_SETTINGS);
    /* React always (CALLS.md §5.8), and Raise hand beside it when everything
     * still fits with only icons; its menu holds Raise hand too, so it is never
     * out of reach. */
    int hand_room = !two && x + (icon_w + 10) * 6 + leave_w <= rx;
    float sig_w = (hand_room ? 2 : 1) * (icon_w + 10);
    int short_tail = two || x + icon_w + 10 + icon_w + 10 + sig_w + inv_w + 10 + set_w + 10 + leave_w > rx;
    if (short_tail) inv_w = set_w = icon_w;
    float tail = sig_w + inv_w + 10 + set_w + 10 + leave_w + 10;
    {   /* The camera (REQ-160): on and off, filled while it is on. */
        const char *cl = g_cam_on ? "Stop camera" : "Camera";
        float w = ocg_msgtext_call_button_w(cl, OCP_ICON_VIDEO);
        if (two || x + w + 10 + icon_w + 10 + tail > rx) { cl = ""; w = icon_w; }
        b = ocg_draw_rf(x, by, x + w, by + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_VIDEO, cl, g_cam_on, 0);
        ocg_msgtext_call_btn_add(b, OCG_CC_CAMERA, "call.camera", g_cam_on ? "Camera: on" : "Camera: off");
        x = b.right + 10;
    }
    const float x_low = x;
    if (two) x = body.left + 24;
    {
        float right = two ? body.right - 24 - 3 * (icon_w + 10) : rx - tail;
        const char *shl = g_share_on ? "Stop sharing" : "Share screen";
        const char *name = shl;
        if (x + ocg_msgtext_call_button_w(shl, OCP_ICON_SCREEN_SHARE) > right) shl = g_share_on ? "Stop" : "Share";
        float w = ocg_msgtext_call_button_w(shl, OCP_ICON_SCREEN_SHARE);
        if (x + w > right) { shl = ""; w = icon_w; }
        b = ocg_draw_rf(x, ry, x + w, ry + bh);
        ocg_msgtext_call_button(rt, b, g_share_on ? OCP_ICON_SCREEN_SHARE_OFF : OCP_ICON_SCREEN_SHARE, shl, g_share_on, 0);
        ocg_msgtext_call_btn_add(b, g_share_on ? OCG_CC_SHARE_STOP : OCG_CC_SHARE, g_share_on ? "call.share.stop" : "call.share", name);
        x = b.right + 10;
    }
    {   /* Raise hand, and React with its menu (CALLS.md §5.8). */
        int up = g_call_engine && occ_call_engine_hand(g_call_engine);
        if (hand_room) {
            b = ocg_draw_rf(x, ry, x + icon_w, ry + bh);
            ocg_msgtext_call_button(rt, b, -1, HAND_EMOJI, up, 0);
            ocg_msgtext_call_btn_add(b, OCG_CC_HAND, "call.hand", up ? "Lower hand" : "Raise hand");
            x = b.right + 10;
        }
        b = ocg_draw_rf(x, ry, x + icon_w, ry + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_SMILE, "", 0, 0);
        ocg_msgtext_call_btn_add(b, OCG_CC_REACT, "call.react", "React");
        x = b.right + 10;
    }
    b = ocg_draw_rf(x, ry, x + inv_w, ry + bh);
    ocg_msgtext_call_button(rt, b, OCP_ICON_USER_PLUS, short_tail ? "" : "Invite", 0, 0);
    ocg_msgtext_call_btn_add(b, OCG_CC_INVITE, "call.invite", "Invite");
    x = b.right + 10;
    b = ocg_draw_rf(x, ry, x + set_w, ry + bh);
    ocg_msgtext_call_button(rt, b, OCP_ICON_SETTINGS, short_tail ? "" : "Settings", g_call_settings, 0);
    ocg_msgtext_call_btn_add(b, OCG_CC_SETTINGS, "call.settings", g_call_settings ? "Settings: open" : "Settings");
    ocg_rectf setb = b;
    x = two ? x_low : b.right + 10;
    b = ocg_draw_rf(x, by, x + leave_w, by + bh);
    ocg_msgtext_call_button(rt, b, OCP_ICON_PHONE_OFF, leave_icon ? "" : "Leave", 0, 1);
    ocg_msgtext_call_btn_add(b, OCG_CC_LEAVE, "call.leave", "Leave");
    if (endb.right > endb.left) {
        ocg_msgtext_call_button(rt, endb, -1, end_label, 0, 2);
        ocg_msgtext_call_btn_add(endb, OCG_CC_END, "call.end", "End for everyone");
    }

    draw_captions(rt, m, body);

    /* Settings: the microphone and speaker, the microphone's level and noise
     * suppression, in a panel over the stage above the bar. */
    if (g_call_settings) {
        char mic[160], spk[160];
        snprintf(mic, sizeof mic, "%s", "Default microphone");
        for (int i = 0; i < g_call_nmics; i++) if (ocg_ui_hash32(g_call_mics[i].id) == ocg_prefs_call_mic_h()) snprintf(mic, sizeof mic, "%s", g_call_mics[i].name);
        snprintf(spk, sizeof spk, "%s", "Default speaker");
        for (int i = 0; i < g_call_nspks; i++) if (ocg_ui_hash32(g_call_spks[i].id) == ocg_prefs_call_spk_h()) snprintf(spk, sizeof spk, "%s", g_call_spks[i].name);
        const char *nsl = ocg_prefs_call_ns() ? "Noise suppression: on" : "Noise suppression: off";
        char cam[160];
        snprintf(cam, sizeof cam, "%s", g_ncams ? g_cams[0].name : "No camera");
        for (int i = 0; i < g_ncams; i++) if (ocg_ui_hash32(g_cams[i].id) == ocg_prefs_cam_h()) snprintf(cam, sizeof cam, "%s", g_cams[i].name);
        /* A call's transcript (REQ-306), where the daemon can hear speech:
         * start or stop it, and allow or refuse your own while it runs. */
        int tr_rows = oca_model_stt_available(m) ? (m->call.tr_on ? 3 : 1) : 0;
        float pw = OCG_UIS(360), ph = bh * (5 + tr_rows) + OCG_UIS(10) * (4 + tr_rows) + OCG_UIS(52);
        float px = setb.left;
        if (px + pw > body.right - 24) px = body.right - 24 - pw;
        if (px < body.left + 24) px = body.left + 24;
        ocg_rectf panel = ocg_draw_rf(px, ry - OCG_UIS(10) - ph, px + pw, ry - OCG_UIS(10));
        ocg_draw_fill_round(rt, ocg_draw_rf(panel.left + 1, panel.top + 2, panel.right + 1, panel.bottom + 2), OCG_R_CONTROL, OCG_COL_RAIL);
        ocg_draw_fill_round(rt, panel, OCG_R_CONTROL, OCG_COL_BASE);
        ocg_draw_stroke_round(rt, panel, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_text(rt, "Call settings", ocg_draw_ui_b(), ocg_draw_rf(panel.left + OCG_UIS(14), panel.top + OCG_UIS(8), panel.right - 12,
                                                  panel.top + OCG_UIS(32)), OCG_COL_TEXT);
        float yy = panel.top + OCG_UIS(40), w = pw - OCG_UIS(28);
        b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + w, yy + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_MIC, mic, 0, 0);
        {
            float lv = level_shown(st.mic_level);
            ocg_draw_fill(rt, ocg_draw_rf(b.left + 10, b.bottom - 5, b.left + 10 + (b.right - b.left - 20) * lv, b.bottom - 3),
                 st.speaking ? CALL_SPEAKING : OCG_COL_MUTED);
        }
        char mn[200]; snprintf(mn, sizeof mn, "Microphone: %s", mic);
        ocg_msgtext_call_btn_add(b, OCG_CC_MICMENU, "call.mic", mn);
        yy += bh + OCG_UIS(10);
        b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + w, yy + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_VOLUME, spk, 0, 0);
        snprintf(mn, sizeof mn, "Speaker: %s", spk);
        ocg_msgtext_call_btn_add(b, OCG_CC_SPKMENU, "call.speaker", mn);
        yy += bh + OCG_UIS(10);
        b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + w, yy + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_VIDEO, cam, 0, 0);
        snprintf(mn, sizeof mn, "Camera: %s", cam);
        ocg_msgtext_call_btn_add(b, OCG_CC_CAMMENU, "call.camera.picker", mn);
        /* The camera's background (REQ-428, CALLS.md §7.9): blurred here, before it is sent. */
        char bll[48];
        snprintf(bll, sizeof bll, "Blur background: %s", ocg_prefs_blur_name[ocg_prefs_call_blur()]);
        yy += bh + OCG_UIS(10);
        b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + ocg_msgtext_call_button_w(bll, -1), yy + bh);
        ocg_msgtext_call_button(rt, b, -1, bll, ocg_prefs_call_blur() != OCC_BLUR_OFF, 0);
        ocg_msgtext_call_btn_add(b, OCG_CC_BLUR, "call.blur", bll);
        yy += bh + OCG_UIS(10);
        b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + ocg_msgtext_call_button_w(nsl, -1), yy + bh);
        ocg_msgtext_call_button(rt, b, -1, nsl, ocg_prefs_call_ns(), 0);
        ocg_msgtext_call_btn_add(b, OCG_CC_NS, "call.noise", nsl);
        if (tr_rows) {
            const char *tl = m->call.tr_on ? "Stop transcribing" : "Transcribe the call";
            yy += bh + OCG_UIS(10);
            b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + ocg_msgtext_call_button_w(tl, -1), yy + bh);
            ocg_msgtext_call_button(rt, b, -1, tl, m->call.tr_on, 0);
            ocg_msgtext_call_btn_add(b, OCG_CC_TRANSCRIBE, "call.transcribe", m->call.tr_on ? "Transcription: on. Stop it for everyone"
                                                                                   : "Transcription: off. Transcribe the call");
        }
        if (tr_rows == 3) {
            int me = 0;
            for (int i = 0; i < m->call.n_tr_consent; i++) if (m->call.tr_consent[i] == m->user_id) me = 1;
            const char *ml = me ? "Stop transcribing me" : "Transcribe me too";
            yy += bh + OCG_UIS(10);
            b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + ocg_msgtext_call_button_w(ml, -1), yy + bh);
            ocg_msgtext_call_button(rt, b, -1, ml, me, 0);
            ocg_msgtext_call_btn_add(b, OCG_CC_TRANSCRIBE_ME, "call.transcribe.me", me ? "Your speech: transcribed. Stop it"
                                                                                       : "Your speech: not transcribed. Allow it");
            const char *cl = ocg_prefs_call_captions() ? "Captions: on" : "Captions: off";
            yy += bh + OCG_UIS(10);
            b = ocg_draw_rf(panel.left + OCG_UIS(14), yy, panel.left + OCG_UIS(14) + ocg_msgtext_call_button_w(cl, -1), yy + bh);
            ocg_msgtext_call_button(rt, b, -1, cl, ocg_prefs_call_captions(), 0);
            ocg_msgtext_call_btn_add(b, OCG_CC_CAPTIONS, "call.captions", cl);
        }
        if (ocg_toasts_toast_floor() > panel.top - OCG_UIS(8)) ocg_toasts_toast_floor_set(panel.top - OCG_UIS(8));
    }
    /* The usual hint, whatever route the audio takes: the route is the call's
     * business, and how to talk is the person's. */
    const char *hint = st.mic_error ? "The microphone could not be opened: you can listen, but not be heard."
                     : st.speaker_error ? "The speaker could not be opened."
                     : ocg_ui_now_ms() < g_share_err_until ? "Sharing stopped: what was shared went away, or Windows refused it."
                     : ocg_ui_now_ms() < g_cam_err_until ? cam_error_text(g_cam_err)
                     : muted ? "Muted. Hold Ctrl+Shift+Space to talk; Ctrl+Shift+M to unmute."
                     : "Ctrl+Shift+M mutes. Hold Ctrl+Shift+Space to talk while muted.";
    if (!g_call_settings)
        ocg_draw_text(rt, hint, ocg_draw_meta(), ocg_draw_rf(body.left + 24, two ? row1 - OCG_UIS(26) : row1 + bh - OCG_UIS(26), body.right - 24, two ? row1 - 4 : row1 + bh - 4),
                  st.mic_error || st.speaker_error || st.share_error || ocg_ui_now_ms() < g_cam_err_until
                  ? OCG_COL_DANGER : OCG_COL_FAINT);
}

static void newcall_preview_close(void) {
    if (g_ncprev) { ocv_recorder_close(g_ncprev); g_ncprev = NULL; }
    if (g_nc_tex) { ocg_gfx_tex_destroy(g_nc_tex); g_nc_tex = NULL; }
    g_nc_tw = g_nc_th = 0;
    g_nc_level = 0;
}

/* The preview: the camera and microphone this device would join with. */
static void newcall_preview_open(void) {
    newcall_preview_close();
    ocv_recorder_opts o;
    memset(&o, 0, sizeof o);
    ocv_capture_device cams[8];
    int nc = ocv_capture_list(cams, 8);
    for (int i = 0; i < nc; i++) if (ocg_ui_hash32(cams[i].id) == ocg_prefs_cam_h()) o.camera_id = cams[i].id;
    if (nc > 0 && !o.camera_id) o.camera_id = cams[0].id;
    ocv_audio_device mics[8];
    int nm = ocg_plat_audio_list(1, mics, 8);
    for (int i = 0; i < nm; i++) if (ocg_ui_hash32(mics[i].id) == ocg_prefs_call_mic_h()) o.mic_id = mics[i].id;
    if (nm > 0 && !o.mic_id) o.mic_id = mics[0].id;
    o.height = 360;
    /* It records nothing, but a recorder is given a budget. */
    const oca_model *pm = ocg_ui_model();
    o.max_bytes = ocv_recorder_budget(pm && pm->max_video_size ? pm->max_video_size : (uint64_t)64 << 20);
    int err = 0;
    g_ncprev = ocv_recorder_open(&o, &err);
    g_nc_err = g_ncprev ? 0 : (err ? err : -1);
}

static void newcall_preview_tick(void) {
    if (!g_ncprev) return;
    ocv_rec_status st;
    ocv_recorder_status(g_ncprev, &st);
    g_nc_level = st.level;
    size_t need = (size_t)1920 * 1080 * 4;
    if (!g_nc_px) { g_nc_px = malloc(need); g_nc_pxcap = g_nc_px ? need : 0; }
    int w = 0, h = 0; uint64_t seq = 0;
    if (!g_nc_px || ocv_recorder_preview(g_ncprev, g_nc_px, g_nc_pxcap, &w, &h, &seq) != 1 || w <= 0 || h <= 0 ||
        seq == g_nc_seq) return;
    g_nc_seq = seq;
    if (g_nc_tex) ocg_gfx_tex_destroy(g_nc_tex);
    g_nc_tex = ocg_gfx_tex_create_text(ocg_draw_gfx(), g_nc_px, w * 4, w, h);
    g_nc_tw = w; g_nc_th = h;
}

int ocg_calls_newcall_click(ocg_window *hwnd, int x, int y) {
    for (int i = g_nc_btn_from; i < g_nc_btn_to && i < ocg_msgtext_n_call_btns(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_call_btns()[i].r, x, y)) { ocg_calls_call_cmd(hwnd, ocg_msgtext_call_btns()[i].cmd); return 1; }
    return 0;
}

void ocg_calls_newcall_close_open(void) {
    if (ocg_ui_cpick_open()) { ocg_ui_cpick_open_set(0); ocg_calls_newcall_closed(); }
    if (ocg_ui_pj_open()) { ocg_ui_pj_open_set(0); ocg_calls_prejoin_closed(); }
}

void ocg_calls_newcall_closed(void) {
    if (g_cpick_subject) ocg_field_show(g_cpick_subject, 0);
    if (g_cpick_q) { ocg_field_set(g_cpick_q, ""); ocg_field_show(g_cpick_q, 0); }
    g_cpick_msg[0] = '\0';
    g_cpick_conv_pending = 0;
    newcall_preview_close();
}

int ocg_calls_newcall_room(const oca_model *m) {
    return (m->call_max ? m->call_max : 10) -
           (g_cpick_invite && ocg_ui_call_here(m) ? m->call.n_parts + m->call.n_invited : 1);
}

int ocg_calls_newcall_ticked(void) {
    int t = 0;
    for (int i = 0; i < g_cpick_n; i++) t += g_cpick_on[i];
    return t;
}

/* Ask `uid` (on 1) or not (0): added to the list when new, refused past the cap. */
static int newcall_set(const oca_model *m, uint64_t uid, int on) {
    if (!uid || uid == m->user_id) return 0;
    int i = 0;
    while (i < g_cpick_n && g_cpick_uid[i] != uid) i++;
    if (i == g_cpick_n) {
        if (!on || g_cpick_n == OCG_CC_MAX_PICK) return 0;
        g_cpick_uid[g_cpick_n] = uid; g_cpick_on[g_cpick_n] = 0; g_cpick_n++;
    }
    if (on && !g_cpick_on[i] && ocg_calls_newcall_ticked() >= ocg_calls_newcall_room(m)) {
        snprintf(g_cpick_msg, sizeof g_cpick_msg, "The call holds %d people, you among them.",
                 m->call_max ? m->call_max : 10);
        return -1;
    }
    g_cpick_on[i] = (uint8_t)(on ? 1 : 0);
    g_cpick_msg[0] = '\0';
    return 0;
}

/* Whether `hay` holds `needle`, ignoring ASCII case. */
static int newcall_match(const char *hay, const char *needle) {
    if (!needle || !*needle) return 1;
    if (!hay) return 0;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t k = 0;
        while (k < n && p[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)needle[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}

/* A subject when none is given: "Call with" and the people asked. */
static void newcall_subject_auto(const oca_model *m, char *out, size_t cap) {
    char names[OCW_CALL_SUBJECT_MAX] = "";
    int named = 0, total = ocg_calls_newcall_ticked();
    for (int i = 0; i < g_cpick_n && named < 3; i++) {
        if (!g_cpick_on[i]) continue;
        const char *nm = oca_model_user_name(m, g_cpick_uid[i]);
        size_t at = strlen(names);
        snprintf(names + at, sizeof names - at, "%s%s", named ? ", " : "", nm && nm[0] ? nm : "someone");
        named++;
    }
    if (total > named) snprintf(out, cap, "Call with %s and %d more", names, total - named);
    else snprintf(out, cap, "Call with %s", names[0] ? names : "nobody");
}

/* Whether `uid` is in this app's call, or asked to it: Invite offers neither,
 * as its suggestions do not. */
static int in_or_asked(const oca_model *m, uint64_t uid) {
    if (!ocg_ui_call_here(m)) return 0;
    for (uint16_t j = 0; j < m->call.n_parts; j++) if (m->call.parts[j] == uid) return 1;
    for (uint16_t j = 0; j < m->call.n_invited; j++) if (m->call.invited[j] == uid) return 1;
    return 0;
}

void ocg_calls_draw_newcall(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_nc_btn_from = ocg_msgtext_n_call_btns();
    newcall_preview_tick();
    float split = g_cpick_invite ? body.right : body.right - OCG_UIS(250);
    float x0 = body.left + 4, x1 = split - 16, y = body.top + 4;
    g_n_nc_res = 0;
    if (!g_cpick_invite && g_cpick_subject) {
        ocg_draw_text(rt, "Subject", ocg_draw_meta(), ocg_draw_rf(x0, y, x1, y + 18), OCG_COL_MUTED);
        ocg_rectf fb = ocg_draw_rf(x0, y + 20, x1, y + 20 + OCG_UIS(34));
        ocg_draw_fill_round(rt, fb, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, fb, OCG_R_CONTROL, ocg_field_focus() == g_cpick_subject ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
        ocg_field_show(g_cpick_subject, 1);
        ocg_field_draw(rt, g_cpick_subject, ocg_draw_rf(fb.left + 10, fb.top, fb.right - 10, fb.bottom), OCG_COL_TEXT);
        y = fb.bottom + 10;
    }
    int ticked = ocg_calls_newcall_ticked(), room = ocg_calls_newcall_room(m);
    char head[80];
    snprintf(head, sizeof head, "People · asking %d of %d", ticked, room > 0 ? room : 0);
    ocg_draw_text(rt, head, ocg_draw_meta(), ocg_draw_rf(x0, y, x1, y + 18), ticked > room ? OCG_COL_DANGER : OCG_COL_MUTED);
    y += 20;
    /* Who is asked, as chips; a chip's x takes them off. */
    float cx = x0, ch = OCG_UIS(26);
    for (int i = 0; i < g_cpick_n; i++) {
        if (!g_cpick_on[i]) continue;
        const char *nm = oca_model_user_name(m, g_cpick_uid[i]);
        char lbl[80];
        snprintf(lbl, sizeof lbl, "%s  ×", nm && nm[0] ? nm : "someone");
        float cw = ocg_draw_text_width(lbl, ocg_draw_meta()) + OCG_UIS(18);
        if (cx + cw > x1) { cx = x0; y += ch + 4; }
        ocg_rectf c = ocg_draw_rf(cx, y, cx + cw, y + ch);
        ocg_draw_fill_round(rt, c, ch / 2, OCG_COL_SELECT);
        int oa = ocg_draw_meta()->align;
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, lbl, ocg_draw_meta(), c, OCG_COL_TEXT);
        ocg_draw_meta()->align = oa;
        char aid[48], an[100];
        snprintf(aid, sizeof aid, "call.pick.chip.%llu", (unsigned long long)g_cpick_uid[i]);
        snprintf(an, sizeof an, "%s: asked. Remove", nm && nm[0] ? nm : "someone");
        ocg_msgtext_call_btn_add(c, OCG_CC_PICK0 + i, aid, an);
        cx = c.right + 6;
    }
    if (ticked) y += ch + 8;
    /* The search, and under it what it finds -- or the suggestions. */
    ocg_rectf qb = ocg_draw_rf(x0, y, x1, y + OCG_UIS(32));
    ocg_draw_fill_round(rt, qb, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, qb, OCG_R_CONTROL, g_cpick_q && ocg_field_focus() == g_cpick_q ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
    ocg_draw_lucide(rt, OCP_ICON_SEARCH, ocg_draw_rf(qb.left + 8, qb.top + 7, qb.left + 26, qb.bottom - 7), OCG_COL_MUTED);
    if (g_cpick_q) {
        ocg_field_show(g_cpick_q, 1);
        ocg_field_draw(rt, g_cpick_q, ocg_draw_rf(qb.left + 32, qb.top, qb.right - 8, qb.bottom), OCG_COL_TEXT);
        ocg_draw_control("call.pick.search", "Add people, a group or a channel", qb);   /* as a control (REQ-290): pressed, it takes the keys */
    }
    y = qb.bottom + 8;
    const char *q = g_cpick_q ? g_cpick_q->buf : "";
    float rh = OCG_UIS(32);
    if (!q[0]) {
        ocg_draw_text(rt, "Suggested", ocg_draw_meta(), ocg_draw_rf(x0, y, x1, y + 18), OCG_COL_FAINT);
        y += 20;
        for (int i = 0; i < g_cpick_n && y + rh < body.bottom - OCG_UIS(28); i++, y += rh) {
            ocg_rectf row = ocg_draw_rf(x0, y, x1, y + rh - 2);
            if (ocg_draw_in_rect(row, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_rectf box = ocg_draw_rf(row.left + 6, row.top + 7, row.left + 24, row.top + 25);
            if (g_cpick_on[i]) ocg_draw_fill_round(rt, box, 3, OCG_COL_ACCENT);
            else ocg_draw_stroke_round(rt, box, 3, OCG_COL_BORDER, 1.5f);
            if (g_cpick_on[i]) ocg_draw_text(rt, "✓", ocg_draw_meta(), ocg_draw_rf(box.left + 3, box.top, box.right, box.bottom), OCG_COL_ON_ACCENT);
            const char *nm = oca_model_user_name(m, g_cpick_uid[i]);
            ocg_draw_user_avatar(rt, m, g_cpick_uid[i], nm ? nm : "", ocg_draw_rf(row.left + 32, row.top + 4, row.left + 54, row.top + 26), ocg_draw_meta());
            ocg_draw_text(rt, nm && nm[0] ? nm : "someone", ocg_draw_ui(), ocg_draw_rf(row.left + 62, row.top, row.right - 8, row.bottom), OCG_COL_TEXT);
            char aid[40], an[120];
            snprintf(aid, sizeof aid, "call.pick.%llu", (unsigned long long)g_cpick_uid[i]);
            snprintf(an, sizeof an, "%s: %s", nm && nm[0] ? nm : "someone", g_cpick_on[i] ? "asked" : "not asked");
            ocg_msgtext_call_btn_add(row, OCG_CC_PICK0 + i, aid, an);
        }
    } else {
        /* People, then groups, then conversations, whose names hold it. */
        for (size_t i = 0; i < m->n_users && g_n_nc_res < 32; i++)
            if (m->users[i].user_id != m->user_id && !(g_cpick_invite && in_or_asked(m, m->users[i].user_id)) &&
                (newcall_match(m->users[i].name, q) || newcall_match(m->users[i].label, q))) {
                g_nc_res[g_n_nc_res].kind = NCR_USER; g_nc_res[g_n_nc_res++].id = m->users[i].user_id;
            }
        for (size_t i = 0; i < m->n_groups && g_n_nc_res < 32; i++)
            if (m->groups[i] && (newcall_match(m->groups[i]->handle, q) || newcall_match(m->groups[i]->name, q))) {
                g_nc_res[g_n_nc_res].kind = NCR_GROUP; g_nc_res[g_n_nc_res++].id = m->groups[i]->id;
            }
        for (size_t i = 0; !g_cpick_invite && i < m->n_channels && g_n_nc_res < 32; i++) {
            const oca_channel *c = &m->channels[i];
            if (c->call_id || c->kind == OCW_CHANNEL_KIND_DM || !newcall_match(c->name, q)) continue;
            g_nc_res[g_n_nc_res].kind = NCR_CONV; g_nc_res[g_n_nc_res++].id = c->channel_id;
        }
        if (!g_n_nc_res) ocg_draw_text(rt, "Nobody, no group and no channel by that name.", ocg_draw_meta(),
                                   ocg_draw_rf(x0, y, x1, y + 20), OCG_COL_MUTED);
        for (int r = 0; r < g_n_nc_res && y + rh < body.bottom - OCG_UIS(28); r++, y += rh) {
            ocg_rectf row = ocg_draw_rf(x0, y, x1, y + rh - 2);
            if (ocg_draw_in_rect(row, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
            char lbl[160], aid[48], an[200];
            if (g_nc_res[r].kind == NCR_USER) {
                const char *nm = oca_model_user_name(m, g_nc_res[r].id);
                int on = 0;
                for (int k = 0; k < g_cpick_n; k++) if (g_cpick_uid[k] == g_nc_res[r].id) on = g_cpick_on[k];
                ocg_draw_user_avatar(rt, m, g_nc_res[r].id, nm ? nm : "", ocg_draw_rf(row.left + 6, row.top + 4, row.left + 28, row.top + 26), ocg_draw_meta());
                snprintf(lbl, sizeof lbl, "%s%s", nm && nm[0] ? nm : "someone", on ? "  ✓" : "");
                snprintf(aid, sizeof aid, "call.pick.%llu", (unsigned long long)g_nc_res[r].id);
                snprintf(an, sizeof an, "%s: %s", nm && nm[0] ? nm : "someone", on ? "asked" : "ask");
            } else if (g_nc_res[r].kind == NCR_GROUP) {
                const oca_group_view *gv = NULL;
                for (size_t k = 0; k < m->n_groups; k++) if (m->groups[k] && m->groups[k]->id == g_nc_res[r].id) gv = m->groups[k];
                ocg_draw_lucide(rt, OCP_ICON_GROUP_ADD, ocg_draw_rf(row.left + 8, row.top + 6, row.left + 26, row.top + 24), OCG_COL_MUTED);
                snprintf(lbl, sizeof lbl, "@%s · %u people", gv ? gv->handle : "", gv ? (unsigned)gv->n_members : 0u);
                snprintf(aid, sizeof aid, "call.pick.group.%llu", (unsigned long long)g_nc_res[r].id);
                snprintf(an, sizeof an, "Ask everyone in @%s", gv ? gv->handle : "");
            } else {
                const oca_channel *c = oca_model_channel((oca_model *)m, g_nc_res[r].id);
                ocg_draw_text(rt, "#", ocg_draw_ui_b(), ocg_draw_rf(row.left + 10, row.top, row.left + 26, row.bottom), OCG_COL_MUTED);
                snprintf(lbl, sizeof lbl, "%s · everyone in it", c ? c->name : "");
                snprintf(aid, sizeof aid, "call.pick.conv.%llu", (unsigned long long)g_nc_res[r].id);
                snprintf(an, sizeof an, "Ask everyone in #%s", c ? c->name : "");
            }
            ocg_draw_text(rt, lbl, ocg_draw_ui(), ocg_draw_rf(row.left + 36, row.top, row.right - 8, row.bottom), OCG_COL_TEXT);
            ocg_msgtext_call_btn_add(row, OCG_CH_NCRES0 + r, aid, an);
        }
    }
    if (g_cpick_msg[0])
        ocg_draw_text(rt, g_cpick_msg, ocg_draw_meta(), ocg_draw_rf(x0, body.bottom - OCG_UIS(24), x1, body.bottom), OCG_COL_DANGER);
    /* The preview: what this device would join with. */
    if (!g_cpick_invite) {
        float px0 = split, px1 = body.right - 4, pw = px1 - px0;
        ocg_rectf pv = ocg_draw_rf(px0, body.top + 4, px1, body.top + 4 + pw * 3 / 4);
        ocg_draw_fill_round(rt, pv, OCG_R_CONTROL, 0x101418);
        if (g_nc_tex && g_nc_tw > 0) {
            float s = pw / (float)g_nc_tw, h2 = (float)g_nc_th * s;
            if (h2 > pv.bottom - pv.top) { s = (pv.bottom - pv.top) / (float)g_nc_th; }
            float dw = (float)g_nc_tw * s, dh = (float)g_nc_th * s;
            float dx = (pv.left + pv.right - dw) / 2, dy = (pv.top + pv.bottom - dh) / 2;
            ocg_gfx_tex_draw(rt, g_nc_tex, ocg_draw_gr(ocg_draw_rf(dx, dy, dx + dw, dy + dh)), 0.0f, 1.0f);
        } else {
            ocg_draw_text(rt, g_nc_err ? "No camera to show" : "Starting the camera…", ocg_draw_meta(),
                      ocg_draw_rf(pv.left + 12, (pv.top + pv.bottom) / 2 - 10, pv.right - 12, (pv.top + pv.bottom) / 2 + 10),
                      OCG_COL_MUTED);
        }
        float yy = pv.bottom + 10;
        ocg_draw_text(rt, "Microphone", ocg_draw_meta(), ocg_draw_rf(px0, yy, px1, yy + 18), OCG_COL_MUTED);
        yy += 20;
        ocg_rectf lv = ocg_draw_rf(px0, yy, px1, yy + OCG_UIS(6));
        ocg_draw_fill_round(rt, lv, OCG_UIS(3), OCG_COL_INPUT);
        float lw = pw * level_shown(g_nc_level);
        if (lw > 0) ocg_draw_fill_round(rt, ocg_draw_rf(lv.left, lv.top, lv.left + lw, lv.bottom), OCG_UIS(3), CALL_SPEAKING);
        yy = lv.bottom + 10;
        const char *dl[3] = { "Microphone…", "Speaker…", "Camera…" };
        const int dc[3] = { OCG_CC_MICMENU, OCG_CC_SPKMENU, OCG_CC_CAMMENU };
        const char *da[3] = { "call.mic", "call.speaker", "call.camera.picker" };
        for (int k = 0; k < 3; k++) {
            ocg_rectf db = ocg_draw_rf(px0, yy, px1, yy + OCG_UIS(30));
            ocg_msgtext_call_button(rt, db, -1, dl[k], 0, 0);
            ocg_msgtext_call_btn_add(db, dc[k], da[k], dl[k]);
            yy = db.bottom + 6;
        }
    }
    g_nc_btn_to = ocg_msgtext_n_call_btns();
}

static void prejoin_open(ocg_window *hwnd, uint64_t id) {
    ocg_ui_modal_enter(hwnd, ocg_ui_pj_open_ref());
    g_pj_id = id;
    newcall_preview_open();
    ocg_ui_invalidate();
}

void ocg_calls_prejoin_closed(void) {
    newcall_preview_close();
}

void ocg_calls_draw_prejoin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_nc_btn_from = ocg_msgtext_n_call_btns();
    newcall_preview_tick();
    const oca_call_view *v = oca_model_call(m, g_pj_id);
    float split = body.left + (body.right - body.left) * 0.56f;
    float x0 = body.left + 4, x1 = split - 16, y = body.top + 4;
    /* Who is in it. */
    if (v && v->n_parts) {
        float fx = x0 + ocg_msgtext_call_faces(rt, m, v->parts, v->n_parts < 3 ? v->n_parts : 3, x0, y + OCG_UIS(14)) + OCG_UIS(10);
        char who[200] = "";
        for (uint16_t i = 0; i < v->n_parts && i < 3; i++) {
            const char *nm = oca_model_user_name(m, v->parts[i]);
            size_t at = strlen(who);
            snprintf(who + at, sizeof who - at, "%s%s", i ? ", " : "", nm && nm[0] ? nm : "someone");
        }
        if (v->n_parts > 3) { size_t at = strlen(who); snprintf(who + at, sizeof who - at, " and %d more", v->n_parts - 3); }
        size_t at = strlen(who);
        snprintf(who + at, sizeof who - at, v->n_parts == 1 ? " is in it" : " are in it");
        ocg_draw_text(rt, who, ocg_draw_ui(), ocg_draw_rf(fx, y, x1, y + OCG_UIS(28)), OCG_COL_TEXT);
    } else {
        ocg_draw_text(rt, "Nobody is in it yet.", ocg_draw_ui(), ocg_draw_rf(x0, y, x1, y + OCG_UIS(28)), OCG_COL_MUTED);
    }
    y += OCG_UIS(40);
    /* Encrypted, or recorded: the notice, which Join answers. */
    if (v && v->recording) {
        ocg_rectf card = ocg_draw_rf(x0, y, x1, y + OCG_UIS(84));
        ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_SELECT);
        ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_REC_RED, 1.5f);
        ocg_draw_fill_round(rt, ocg_draw_rf(card.left + 14, card.top + 18, card.left + 26, card.top + 30), OCG_UIS(6), OCG_REC_RED);
        ocg_draw_text(rt, "This call is being recorded.", ocg_draw_ui_b(), ocg_draw_rf(card.left + 36, card.top + 10, card.right - 10, card.top + 36),
                  OCG_COL_TEXT);
        ocg_draw_text(rt, "Everyone in it is told it is.", ocg_draw_meta(), ocg_draw_rf(card.left + 36, card.top + 38, card.right - 10, card.top + 58),
                  OCG_COL_MUTED);
        ocg_draw_text(rt, "Nothing of yours is sent until you join.", ocg_draw_meta(),
                  ocg_draw_rf(card.left + 36, card.top + 58, card.right - 10, card.top + 78), OCG_COL_MUTED);
        y = card.bottom + 12;
    } else {
        ocg_draw_lucide(rt, OCP_ICON_SHIELD, ocg_draw_rf(x0, y + 2, x0 + OCG_UIS(18), y + OCG_UIS(20)), OCG_COL_ONLINE);
        ocg_draw_text(rt, "End-to-end encrypted: only the people in it can hear it.", ocg_draw_meta(),
                  ocg_draw_rf(x0 + OCG_UIS(26), y, x1, y + OCG_UIS(22)), OCG_COL_MUTED);
        y += OCG_UIS(34);
    }
    /* How to join: the microphone and the camera, on or off. */
    int cam_ok = !g_nc_err;
    const char *ml = g_pj_mic ? "Microphone: on" : "Microphone: off";
    ocg_rectf mb = ocg_draw_rf(x0, y, x0 + ocg_msgtext_call_button_w(ml, OCP_ICON_MIC), y + OCG_UIS(38));
    ocg_msgtext_call_button(rt, mb, g_pj_mic ? OCP_ICON_MIC : OCP_ICON_MIC_OFF, ml, g_pj_mic, 0);
    ocg_msgtext_call_btn_add(mb, OCG_CC_PJ_MIC, "prejoin.mic", g_pj_mic ? "Join with the microphone on" : "Join muted");
    const char *cl = !cam_ok ? "No camera" : g_pj_cam ? "Camera: on" : "Camera: off";
    ocg_rectf cb = ocg_draw_rf(mb.right + 10, y, mb.right + 10 + ocg_msgtext_call_button_w(cl, OCP_ICON_VIDEO), y + OCG_UIS(38));
    ocg_msgtext_call_button(rt, cb, OCP_ICON_VIDEO, cl, g_pj_cam && cam_ok, 0);
    if (cam_ok) ocg_msgtext_call_btn_add(cb, OCG_CC_PJ_CAM, "prejoin.camera", g_pj_cam ? "Join with the camera on" : "Join with the camera off");
    y = mb.bottom + 10;
    if (!cam_ok)
        ocg_draw_text(rt, "Your camera could not start: you will join with audio only.", ocg_draw_meta(),
                  ocg_draw_rf(x0, y, x1, y + OCG_UIS(22)), OCG_COL_DANGER);
    /* The preview: as it would join. */
    float px0 = split, px1 = body.right - 4, pw = px1 - px0;
    ocg_rectf pv = ocg_draw_rf(px0, body.top + 4, px1, body.top + 4 + pw * 3 / 4);
    ocg_draw_fill_round(rt, pv, OCG_R_CONTROL, 0x101418);
    if (g_pj_cam && g_nc_tex && g_nc_tw > 0) {
        float s = pw / (float)g_nc_tw;
        if ((float)g_nc_th * s > pv.bottom - pv.top) s = (pv.bottom - pv.top) / (float)g_nc_th;
        float dw = (float)g_nc_tw * s, dh = (float)g_nc_th * s;
        float dx = (pv.left + pv.right - dw) / 2, dy = (pv.top + pv.bottom - dh) / 2;
        ocg_gfx_tex_draw(rt, g_nc_tex, ocg_draw_gr(ocg_draw_rf(dx, dy, dx + dw, dy + dh)), 0.0f, 1.0f);
    } else {
        ocg_draw_text(rt, !cam_ok ? "No camera" : "Your camera is off", ocg_draw_meta(),
                  ocg_draw_rf(pv.left + 12, (pv.top + pv.bottom) / 2 - 10, pv.right - 12, (pv.top + pv.bottom) / 2 + 10), OCG_COL_MUTED);
    }
    float yy = pv.bottom + 10;
    ocg_rectf lv = ocg_draw_rf(px0, yy, px1, yy + OCG_UIS(6));
    ocg_draw_fill_round(rt, lv, OCG_UIS(3), OCG_COL_INPUT);
    float lw = g_pj_mic ? pw * level_shown(g_nc_level) : 0;
    if (lw > 0) ocg_draw_fill_round(rt, ocg_draw_rf(lv.left, lv.top, lv.left + lw, lv.bottom), OCG_UIS(3), CALL_SPEAKING);
    yy = lv.bottom + 10;
    const char *dl[3] = { "Microphone…", "Speaker…", "Camera…" };
    const int dc[3] = { OCG_CC_MICMENU, OCG_CC_SPKMENU, OCG_CC_CAMMENU };
    const char *da[3] = { "call.mic", "call.speaker", "call.camera.picker" };
    for (int k = 0; k < 3; k++) {
        ocg_rectf db = ocg_draw_rf(px0, yy, px1, yy + OCG_UIS(30));
        ocg_msgtext_call_button(rt, db, -1, dl[k], 0, 0);
        ocg_msgtext_call_btn_add(db, dc[k], da[k], dl[k]);
        yy = db.bottom + 6;
    }
    g_nc_btn_to = ocg_msgtext_n_call_btns();
}

static void call_devices_refresh(void) {
    g_call_nmics = ocg_plat_audio_list(1, g_call_mics, CC_MAX_DEV);
    if (g_call_nmics < 0) g_call_nmics = 0;
    g_call_nspks = ocg_plat_audio_list(0, g_call_spks, CC_MAX_DEV);
    if (g_call_nspks < 0) g_call_nspks = 0;
    g_ncams = ocv_capture_list(g_cams, CC_MAX_DEV);
    if (g_ncams < 0) g_ncams = 0;
}

/* The camera a remembered hash names, if this machine has it; else the default. */
static const char *cam_dev_id(void) {
    for (int i = 0; ocg_prefs_cam_h() && i < g_ncams; i++) if (ocg_ui_hash32(g_cams[i].id) == ocg_prefs_cam_h()) return g_cams[i].id;
    return NULL;
}

/* Why the camera could not be used, as the video recorder says it (REQ-166). */
static const char *cam_error_text(int err) {
    static char why[160];
    switch (err) {
    case OCV_CAP_DENIED:
        snprintf(why, sizeof why, "%s is blocking camera access for OpenChime.", ocg_plat_privacy_name()); return why;
    case OCV_CAP_NODEVICE: return "No camera was found.";
    case OCV_CAP_BUSY:     return "The camera is in use by another app.";
    default:              return "The camera could not be opened.";
    }
}

/* Turn this device's camera on or off in the call (REQ-160): the engine opens
 * it -- its picture is the preview at once -- and the daemon is told, whose
 * roster marking it on is when it goes out. */
static void cam_set(int on) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_call_here(m) || !g_call_engine || on == g_cam_on) return;
    if (on) {
        call_devices_refresh();
        int w, h, fps;
        ocg_plat_camera_limits(&w, &h, &fps);
        if (occ_call_engine_camera_start(g_call_engine, cam_dev_id(), w, h, fps) != 0) {
            ocg_feedback_failed("The camera could not start.");
            return;
        }
        g_cam_on = 1;
        g_cam_err = 0;
        g_cam_err_until = 0;
        oca_client_call_camera(ocg_ui_client(), m->call.call_id, 1);
        ocg_a11y_announce("Camera on");
    } else {
        occ_call_engine_camera_stop(g_call_engine);
        g_cam_on = 0;
        oca_client_call_camera(ocg_ui_client(), m->call.call_id, 0);
        ocg_a11y_announce("Camera off");
    }
}

/* Once a tick: the camera stopping by itself -- refused, unplugged, or the call
 * gone or rejoined, which turns it off -- and whose cameras to take: those of
 * the people the view drew last, sent when that changes (REQ-160). */
static void cam_tick(void) {
    const oca_model *m = ocg_ui_model();
    int in = ocg_ui_call_here(m);
    if (g_cam_on) {
        occ_call_stats st;
        memset(&st, 0, sizeof st);
        if (g_call_engine) occ_call_engine_stats(g_call_engine, &st);
        if (!in || st.camera_state == 0) {
            g_cam_on = 0;
            if (in) oca_client_call_camera(ocg_ui_client(), m->call.call_id, 0);
            if (in && st.camera_error) {
                g_cam_err = st.camera_error;
                g_cam_err_until = ocg_ui_now_ms() + 8000;
                ocg_feedback_failed(cam_error_text(st.camera_error));
            }
        }
    }
    if (!in) { g_cam_sub_call = 0; return; }
    /* A new call starts at every camera, in the daemon and the engine alike. */
    if (g_cam_sub_call != m->call.call_id) { g_cam_sub_call = m->call.call_id; g_cam_sub_all = 1; g_cam_sub_n = 0; }
    uint64_t want[OCW_MAX_CALL_PARTICIPANTS];
    int n = 0;
    for (int i = 0; i < g_n_cam_drawn && n < (int)OCW_MAX_CALL_PARTICIPANTS; i++) {
        uint64_t u = g_cam_drawn[i].uid;
        int dup = u == m->user_id;
        for (int k = 0; k < n && !dup; k++) if (want[k] == u) dup = 1;
        if (!dup) want[n++] = u;
    }
    /* Everyone else drawn is every camera there is. */
    int all = n == m->call.n_parts - 1 && n > 0;
    for (int i = 0; all && i < m->call.n_parts; i++) {
        uint64_t u = m->call.parts[i];
        int found = u == m->user_id;
        for (int k = 0; k < n && !found; k++) if (want[k] == u) found = 1;
        if (!found) all = 0;
    }
    int same = all ? g_cam_sub_all : !g_cam_sub_all && n == g_cam_sub_n;
    for (int k = 0; same && !all && k < n; k++) {
        int found = 0;
        for (int j = 0; j < g_cam_sub_n && !found; j++) if (g_cam_sub[j] == want[k]) found = 1;
        if (!found) same = 0;
    }
    if (same) return;
    g_cam_sub_all = all;
    g_cam_sub_n = all ? 0 : n;
    if (!all) memcpy(g_cam_sub, want, (size_t)n * sizeof want[0]);
    if (g_call_engine) occ_call_engine_camera_subscribe(g_call_engine, all, want, all ? 0 : n);
    oca_client_call_video_sub(ocg_ui_client(), m->call.call_id, all, want, all ? 0 : n);
}

/* The device a remembered hash names, if this machine has it; else the default. */
static const char *call_dev_id(const ocv_audio_device *d, int n, uint32_t h) {
    for (int i = 0; h && i < n; i++) if (ocg_ui_hash32(d[i].id) == h) return d[i].id;
    return NULL;
}

/* What the call's engine opened, by hash ([1] microphone, [0] speaker); 0 before. */
static uint32_t g_dev_open_h[2];              /* what the call's engine opened, by hash; 0 before */

static void call_engine_ensure(void) {
    if (g_call_engine) return;
    call_devices_refresh();
    occ_call_engine_opts o;
    memset(&o, 0, sizeof o);
    o.mic_id = call_dev_id(g_call_mics, g_call_nmics, ocg_prefs_call_mic_h());
    o.speaker_id = call_dev_id(g_call_spks, g_call_nspks, ocg_prefs_call_spk_h());
    o.noise_suppression = ocg_prefs_call_ns();
    /* What it opens, by hash: the chosen device, or the default. */
    g_dev_open_h[1] = o.mic_id ? ocg_ui_hash32(o.mic_id) : g_call_nmics ? ocg_ui_hash32(g_call_mics[0].id) : 0;
    g_dev_open_h[0] = o.speaker_id ? ocg_ui_hash32(o.speaker_id) : g_call_nspks ? ocg_ui_hash32(g_call_spks[0].id) : 0;
    g_call_engine = occ_call_engine_new(&o);
    if (g_call_engine) occ_call_engine_camera_blur(g_call_engine, ocg_prefs_call_blur());
}

/* The engine serves one client at a time -- there is one microphone. Joining
 * from another workspace leaves the call this one was in first. */
/* ---- The preferred microphone and speaker ------------------------
 * A preference missing, or there but not in use, is asked about before a call
 * or voice input, and when it changes during a call: switch to it, carry on
 * with the one in use this session, or make that one the preference. A pause,
 * never a block. */
static int      g_dev_session_ok[2];          /* [1] microphone, [0] speaker */
static int      g_dev_last[2];                /* the last answer during a call */
static uint64_t g_dev_poll_ms;
static int      g_dev_due;                    /* bit 1 microphone, bit 0 speaker: a card to show */

static int dev_state(int cap, uint32_t *sel_out, int *pref_at, char *cur_name, size_t cn) {
    uint32_t pref = 0; const char *pname = "";
    ocg_prefs_audio_pref(cap, &pref, &pname);
    call_devices_refresh();
    const ocv_audio_device *d = cap ? g_call_mics : g_call_spks;
    int n = cap ? g_call_nmics : g_call_nspks;
    uint32_t hs[CC_MAX_DEV], sel = cap ? ocg_prefs_call_mic_h() : ocg_prefs_call_spk_h();
    int sel_here = 0, cur = -1;
    *pref_at = -1;
    for (int i = 0; i < n && i < CC_MAX_DEV; i++) {
        hs[i] = ocg_ui_hash32(d[i].id);
        if (hs[i] == sel) { sel_here = 1; cur = i; }
        if (hs[i] == pref) *pref_at = i;
    }
    if (!sel_here) {
        /* None chosen here: what the call opened, while there is one; else the
         * default, which a call would open. */
        uint32_t open = ocg_ui_call_here(ocg_ui_model()) ? g_dev_open_h[cap] : 0;
        sel = n > 0 ? hs[0] : 0; cur = n > 0 ? 0 : -1;
        for (int i = 0; open && i < n && i < CC_MAX_DEV; i++) if (hs[i] == open) { sel = open; cur = i; }
    }
    snprintf(cur_name, cn, "%s", cur >= 0 ? d[cur].name : "none");
    *sel_out = sel;
    return oca_audio_pref_check(pref, hs, n < CC_MAX_DEV ? n : CC_MAX_DEV, sel);
}

/* Asks, when it should, about one device; 1 always: the call goes on. */
static int dev_ask(ocg_window *hwnd, int cap, int state, uint32_t sel, int pref_at, const char *cur) {
    if (state != OCA_APREF_ABSENT && state != OCA_APREF_NOT_SELECTED) return 1;
    uint32_t pref = 0; const char *pname = "";
    ocg_prefs_audio_pref(cap, &pref, &pname);
    const char *what = cap ? "microphone" : "speaker";
    static char label[400], opts[400];
    (void)what;
    if (state == OCA_APREF_ABSENT) snprintf(label, sizeof label, "%s is not here. In use: %s.", pname, cur);
    else                           snprintf(label, sizeof label, "%s is here. In use: %s.", pname, cur);
    int sw = state == OCA_APREF_NOT_SELECTED && pref_at >= 0;
    if (sw) snprintf(opts, sizeof opts, "Switch to %s|Continue with %s|Make %s my preference", pname, cur, cur);
    else    snprintf(opts, sizeof opts, "Continue with %s|Make %s my preference", cur, cur);
    ocg_text_field f[1] = { { OCG_FF_CHOICE, label, opts, "0" } };
    if (!ocg_modal_form_dialog(hwnd, cap ? "Your preferred microphone" : "Your preferred speaker", f, 1)) { g_dev_session_ok[cap] = 1; return 1; }
    int v = atoi(f[0].value) - (sw ? 0 : 1);
    if (v == 0 && sw) ocg_calls_call_cmd(hwnd, (cap ? OCG_CC_MIC0 : OCG_CC_SPK0) + pref_at);   /* switch, live too */
    else if (v == 1) g_dev_session_ok[cap] = 1;                                                 /* this session */
    else if (v == 2) ocg_prefs_audio_pref_set(cap, sel, cur);                                    /* the new preference */
    return 1;
}

void ocg_calls_device_check(ocg_window *hwnd, int speaker_too) {
    for (int cap = 1; cap >= (speaker_too ? 0 : 1); cap--) {
        if (g_dev_session_ok[cap]) continue;
        uint32_t sel = 0; int at = -1; char cur[256];
        int st = dev_state(cap, &sel, &at, cur, sizeof cur);
        g_dev_last[cap] = st;
        dev_ask(hwnd, cap, st, sel, at, cur);
    }
}

/* During a call, every few seconds: a preferred device gone, or back while
 * another is in use, is asked about again. */
static void dev_poll(ocg_window *hwnd) {
    uint64_t now = ocg_ui_now_ms();
    if (now - g_dev_poll_ms < 3000) return;
    g_dev_poll_ms = now;
    for (int cap = 1; cap >= 0; cap--) {
        uint32_t sel = 0; int at = -1; char cur[256];
        int st = dev_state(cap, &sel, &at, cur, sizeof cur);
        int was = g_dev_last[cap];
        g_dev_last[cap] = st;
        if (st != was && (st == OCA_APREF_ABSENT || st == OCA_APREF_NOT_SELECTED)) g_dev_due |= 1 << cap;
    }
    (void)hwnd;
}

/* During a call a dialog would stop the call view, so a change is a notice
 * with one action: Switch when the preferred device is back, Make it my
 * preference when it is gone and another is in use. */
static int g_dev_notice_state[2];

void ocg_calls_device_due_show(ocg_window *hwnd) {
    (void)hwnd;
    for (int cap = 1; cap >= 0; cap--) {
        if (!(g_dev_due & (1 << cap))) continue;
        g_dev_due &= ~(1 << cap);
        uint32_t sel = 0, pref = 0; int at = -1; char cur[256]; const char *pname = "";
        int st = dev_state(cap, &sel, &at, cur, sizeof cur);
        ocg_prefs_audio_pref(cap, &pref, &pname);
        g_dev_last[cap] = st;
        g_dev_notice_state[cap] = st;
        char text[400];
        const char *what = cap ? "microphone" : "speaker";
        if (st == OCA_APREF_NOT_SELECTED) {
            snprintf(text, sizeof text, "Your preferred %s, %s, is here, but %s is in use.", what, pname, cur);
            ocp_fb_show(ocg_feedback_fb(), OCP_FB_NOTICE, text, "Switch", OCG_FBA_DEVICE + cap, ocg_feedback_now());
        } else if (st == OCA_APREF_ABSENT) {
            snprintf(text, sizeof text, "Your preferred %s, %s, is not here. %s is in use.", what, pname, cur);
            ocp_fb_show(ocg_feedback_fb(), OCP_FB_NOTICE, text, "Make it my preference", OCG_FBA_DEVICE + cap, ocg_feedback_now());
        }
    }
}

void ocg_calls_device_notice_act(ocg_window *hwnd, int cap) {
    uint32_t sel = 0; int at = -1; char cur[256];
    int st = dev_state(cap, &sel, &at, cur, sizeof cur);
    if (st == OCA_APREF_NOT_SELECTED && at >= 0) ocg_calls_call_cmd(hwnd, (cap ? OCG_CC_MIC0 : OCG_CC_SPK0) + at);
    else if (st == OCA_APREF_ABSENT) ocg_prefs_audio_pref_set(cap, sel, cur);
    g_dev_last[cap] = dev_state(cap, &sel, &at, cur, sizeof cur);
}

static void call_claim(void) {
    call_engine_ensure();
    if (!g_call_engine || !ocg_ui_client()) return;
    if (ocg_ui_call_client() && ocg_ui_call_client() != ocg_ui_client()) {
        const oca_model *om = oca_client_model(ocg_ui_call_client());
        if (om && (om->in_call || om->call_rejoining)) oca_client_call_leave(ocg_ui_call_client(), om->call.call_id);
        oca_client_set_call_media(ocg_ui_call_client(), NULL, NULL);
    }
    oca_client_set_call_media(ocg_ui_client(), occ_call_engine_media(), g_call_engine);
    ocg_ui_call_client_set(ocg_ui_client());
}

/* The call's chat beside the call or its page (ocg_ui_call_chat_left). */
static void call_chat_select(uint64_t chat) {
    ocg_ui_call_view_ch_set(chat);
    if (chat && ocg_ui_sel() != chat && oca_model_channel((oca_model *)ocg_ui_model(), chat)) ocg_ui_select_channel(chat);
}

void ocg_calls_call_open_view(ocg_window *hwnd, uint64_t id) {
    ocg_ui_close_overlays();
    g_call_view_id = id;
    const oca_call_view *v = view_call(ocg_ui_model());
    call_chat_select(v ? v->chat_channel : 0);
    ocg_ui_view_set(OCG_VIEW_CALL);
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

/* Calls home: the history asked for afresh. */
static void call_open_home(ocg_window *hwnd) {
    ocg_ui_close_overlays();
    ocg_ui_view_set(OCG_VIEW_CALLS);
    g_home_scroll = 0;
    g_home_more_asked = 0;
    if (ocg_ui_client()) oca_client_call_history(ocg_ui_client(), 0);
    /* The missed calls are seen: the sidebar's mark goes, and stays gone. */
    if (ocg_ui_client()) {
        ocg_prefs_calls_seen_ms_set((uint64_t)ocg_ui_app_time() * 1000);
        oca_client_calls_seen(ocg_ui_client(), ocg_prefs_calls_seen_ms());
        ocg_prefs_save();
    }
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

/* A call's page, fetched; its chat beside it. */
static void call_open_page(ocg_window *hwnd, uint64_t id) {
    if (!id) return;
    ocg_ui_close_overlays();
    g_cpage_id = id;
    g_cpage_scroll = 0;
    if (ocg_ui_client()) oca_client_call_detail(ocg_ui_client(), id, 0);
    const oca_model *m = ocg_ui_model();
    uint64_t chat = 0;
    const oca_call_view *v = oca_model_call(m, id);
    if (v) chat = v->chat_channel;
    if (!chat && m && (m->in_call || m->call_rejoining) && m->call.call_id == id) chat = m->call.chat_channel;
    for (size_t i = 0; !chat && m && i < m->n_call_hist; i++) if (m->call_hist[i].call_id == id) chat = m->call_hist[i].chat_channel;
    call_chat_select(chat);
    ocg_ui_view_set(OCG_VIEW_CALLPAGE);
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

/* The microphone has one owner (ARCH-112): a call takes it from voice input and
 * from a recording, as they take it from each other. */
static void call_take_microphone(ocg_window *hwnd) {
    ocg_composer_dict_stop(hwnd, 0);
    if (ocg_ui_vm()) ocg_composer_vm_close(hwnd);
}

/* Join call `id`. A recorded one shows its notice first (CALLS.md §8): its
 * Join joins, and says the recording was seen. */
static void call_join_id(ocg_window *hwnd, uint64_t id, int seen) {
    ocg_calls_device_check(hwnd, 1);   /* the preferred devices, asked about first */
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !id || !m) return;
    /* Every join goes through the pre-join screen; its Join comes back here. */
    if (!seen) { prejoin_open(hwnd, id); return; }
    g_rec_ack_id = id;                     /* whatever was shown there was seen */
    call_take_microphone(hwnd);
    call_claim();
    oca_client_call_join(ocg_ui_client(), id);
    ocg_calls_call_open_view(hwnd, id);
}

void ocg_calls_call_join_here(ocg_window *hwnd, uint64_t ch) {
    call_join_id(hwnd, ocg_calls_call_id_from(ocg_ui_model(), ch), 0);
}

/* Everyone a start in `c` would ask, most recently active first: those who
 * spoke last in it, newest first, then the rest of the members. */
static int call_candidates(const oca_model *m, const oca_channel *c, uint64_t *out, int cap) {
    int n = 0;
    #define CAND_ADD(u) do { uint64_t _u = (u); int _d = 0; \
        if (!_u || _u == m->user_id) break; \
        for (int _k = 0; _k < n; _k++) if (out[_k] == _u) _d = 1; \
        if (!_d && n < cap) out[n++] = _u; } while (0)
    if (c->kind == OCW_CHANNEL_KIND_DM) {
        if (c->n_peers) for (int i = 0; i < c->n_peers; i++) CAND_ADD(c->peers[i]);
        else CAND_ADD(c->peer_id);
        return n;
    }
    for (size_t i = c->n_msgs; i-- > 0 && n < cap; ) CAND_ADD(c->msgs[i].author_id);
    if (m->chanmem_channel == c->channel_id)
        for (size_t i = 0; i < m->n_chanmem; i++) CAND_ADD(m->chanmem[i].user_id);
    #undef CAND_ADD
    return n;
}

/* New Call (CALLS.md §2), the one dialog: to start a call from conversation
 * `ch` (0: from anywhere else) with its subject, or to invite more to the call
 * one is in. `cand` are the suggestions, the first `room` of them asked; then
 * those called lately. Starting, the camera and microphone are previewed. */
static uint64_t g_cpick_thread;   /* started from a thread: its root (REQ-304), else 0 */

static void call_pick_open(ocg_window *hwnd, uint64_t ch, int invite, const uint64_t *cand, int n, int room) {
    /* A new call's devices, asked about before its picker: a card cannot
     * open over the picker as it closes. */
    if (!invite) ocg_calls_device_check(hwnd, 1);
    const oca_model *m = ocg_ui_model();
    ocg_ui_modal_enter(hwnd, ocg_ui_cpick_open_ref());
    g_cpick_from = ch;
    g_cpick_thread = 0;                /* a thread's start sets it after */
    g_cpick_invite = invite;
    g_cpick_msg[0] = '\0';
    g_cpick_n = n < OCG_CC_MAX_PICK ? n : OCG_CC_MAX_PICK;
    for (int i = 0; i < g_cpick_n; i++) { g_cpick_uid[i] = cand[i]; g_cpick_on[i] = i < room; }
    /* ...then those called lately: who took part in the newest calls. */
    for (size_t i = 0; m && i < m->n_call_hist && g_cpick_n < OCG_CC_MAX_PICK; i++)
        for (uint8_t k = 0; k < m->call_hist[i].n_faces && g_cpick_n < OCG_CC_MAX_PICK; k++) {
            uint64_t u = m->call_hist[i].faces[k];
            int dup = u == m->user_id;
            for (int j = 0; j < g_cpick_n && !dup; j++) dup = g_cpick_uid[j] == u;
            if (invite && ocg_ui_call_here(m))
                for (uint16_t j = 0; j < m->call.n_parts && !dup; j++) dup = m->call.parts[j] == u;
            if (!dup) { g_cpick_uid[g_cpick_n] = u; g_cpick_on[g_cpick_n] = 0; g_cpick_n++; }
        }
    if (g_cpick_q) ocg_field_set(g_cpick_q, "");
    if (!invite && g_cpick_subject) {
        char subject[OCW_CALL_SUBJECT_MAX + 1] = "";
        if (ch && m) call_subject_suggest(m, ch, subject, sizeof subject);
        ocg_field_set(g_cpick_subject, subject);
        ocg_field_select_all(g_cpick_subject);
        ocg_field_show(g_cpick_subject, 1);
        /* From a conversation everything is filled in: Enter starts it. */
        ocg_field_focus_set(ch ? NULL : g_cpick_subject);
        newcall_preview_open();
    } else if (g_cpick_q) {
        ocg_field_focus_set(g_cpick_q);
    }
    ocg_ui_invalidate();
}

void ocg_calls_call_start_here(ocg_window *hwnd, uint64_t ch) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ch) return;
    if (oca_model_call_from(m, ch)) { ocg_calls_call_join_here(hwnd, ch); return; }
    const oca_channel *c = oca_model_channel((oca_model *)m, ch);
    if (!c) return;
    if (!oca_model_may_call(m, ch)) {   /* the channel keeps it to some, or to nobody (REQ-301) */
        ocg_feedback_failed(c->call_policy == OCW_CALLS_NOBODY ? "Calls can't be started from this channel."
                                                               : "Only this channel's managers and admins can start calls here.");
        return;
    }
    if (c->kind != OCW_CHANNEL_KIND_DM && (m->chanmem_channel != ch || m->chanmem_loading)) {
        if (m->chanmem_channel != ch) oca_client_list_members(ocg_ui_client(), ch);
        g_call_start_pending = ch;
        ocg_calls_call_open_view(hwnd, 0);
        return;
    }
    g_call_start_pending = 0;
    uint64_t cand[OCG_CC_MAX_PICK];
    int n = call_candidates(m, c, cand, OCG_CC_MAX_PICK);
    int room = (m->call_max ? m->call_max : 10) - 1;
    /* The picker (CALLS.md §1): the subject, and the conversation's people
     * ticked -- as many as the call holds, the most recently active first. */
    if (!g_call_start_ok) { call_pick_open(hwnd, ch, 0, cand, n, room); return; }
    /* A channel with more than one other member asks first, naming how many it
     * will ring: a press on the header's phone is easy to make by mistake, and
     * a call rings everyone in it. A DM rings who you are already talking to. */
    if (c->kind != OCW_CHANNEL_KIND_DM && n > 1 && !g_call_start_ok) {
        char lbl[96], body[200];
        ocg_calls_call_conv_label(m, ch, lbl, sizeof lbl);
        snprintf(body, sizeof body, "This rings %d people in %s and asks them to join.", n, lbl);
        ocg_modal_confirm_open(hwnd, OCG_CONF_CALL_START, ch, "Start a call?", body, "Start the call");
        return;
    }
    call_take_microphone(hwnd);
    call_claim();
    char subject[OCW_CALL_SUBJECT_MAX + 1];
    call_subject_suggest(m, ch, subject, sizeof subject);
    oca_client_call_start(ocg_ui_client(), ch, subject, cand, n < room ? n : room);
    ocg_calls_call_open_view(hwnd, 0);
}

/* From a thread (REQ-304): the picker, its subject the root's first line and
 * the thread's people ticked, the most recent first, as many as the call
 * holds; the call's message goes in the thread. */
void ocg_calls_call_start_thread(ocg_window *hwnd, uint64_t ch, uint64_t root) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ch || !root) return;
    if (oca_model_call_from(m, ch)) { ocg_calls_call_join_here(hwnd, ch); return; }
    const oca_channel *c = oca_model_channel((oca_model *)m, ch);
    const oca_msg *rm = c ? ocg_ui_find_msg(c, root) : NULL;
    uint64_t cand[OCG_CC_MAX_PICK];
    int n = 0;
    for (size_t i = m->n_thread_msgs + 1; i-- > 0 && n < OCG_CC_MAX_PICK; ) {
        uint64_t u = i == 0 ? (rm ? rm->author_id : 0) : m->thread_msgs[i - 1].author_id;
        int dup = !u || u == m->user_id;
        for (int k = 0; k < n && !dup; k++) dup = cand[k] == u;
        if (!dup) cand[n++] = u;
    }
    int room = (m->call_max ? m->call_max : 10) - 1;
    call_pick_open(hwnd, ch, 0, cand, n, room);
    g_cpick_thread = root;
    if (g_cpick_subject) {
        char subject[OCW_CALL_SUBJECT_MAX + 1] = "";
        const char *b = rm && rm->body ? rm->body : "";
        size_t k = strcspn(b, "\n");
        if (k > OCW_CALL_SUBJECT_MAX) k = OCW_CALL_SUBJECT_MAX;
        while (k > 0 && ((unsigned char)b[k] & 0xC0) == 0x80) k--;   /* not inside a character */
        memcpy(subject, b, k); subject[k] = '\0';
        if (!subject[0]) call_subject_suggest(m, ch, subject, sizeof subject);
        ocg_field_set(g_cpick_subject, subject);
        ocg_field_select_all(g_cpick_subject);
    }
}

void ocg_calls_call_start_confirmed(ocg_window *hwnd, uint64_t ch) {
    g_call_start_ok = 1;
    ocg_calls_call_start_here(hwnd, ch);
    g_call_start_ok = 0;
}

/* The automatic "In a call" status (oca_auto_status_call): as this client
 * joins and leaves a call, set it when there is no status of the person's own,
 * and clear only the one set here. */
static void auto_status_tick(const oca_model *m) {
    static int was_in, auto_set;
    if (!m || !ocg_ui_client() || !m->authed) return;
    int in = m->in_call != 0;
    if (in == was_in) return;
    was_in = in;
    const char *em = "", *tx = "";
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id) { em = m->users[i].status_emoji; tx = m->users[i].status_text; break; }
    int act = oca_auto_status_call(in, em, tx, ocg_prefs_status_in_call(), auto_set);
    if (act == OCA_AUTO_STATUS_SET) { oca_client_set_status(ocg_ui_client(), OCA_AUTO_STATUS_EMOJI, OCA_AUTO_STATUS_TEXT, 0); auto_set = 1; }
    else if (act == OCA_AUTO_STATUS_CLEAR) { oca_client_set_status(ocg_ui_client(), "", "", 0); auto_set = 0; }
    else if (!in) auto_set = 0;
}

void ocg_calls_call_tick(ocg_window *hwnd) {
    auto_status_tick(ocg_ui_model());
    /* Blur background, however it was last chosen: the call's settings,
     * Preferences, or Preferences cancelled. */
    if (g_call_engine) occ_call_engine_camera_blur(g_call_engine, ocg_prefs_call_blur());
    const oca_model *m = ocg_ui_model();
    if (m && ocg_ui_call_here(m) && !ocg_ui_modal_open()) dev_poll(hwnd);   /* */
    if (g_call_start_pending && m && m->chanmem_channel == g_call_start_pending && !m->chanmem_loading)
        ocg_calls_call_start_here(hwnd, g_call_start_pending);
    /* The talk key held when the call ended lets go of nothing. */
    if (g_call_ptt && !ocg_ui_call_here(m)) g_call_ptt = 0;
    /* A call started from the picker: the view takes its id, and its chat,
     * once it has them. */
    if (m && ocg_ui_view() == OCG_VIEW_CALL && !g_call_view_id && !ocg_ui_cpick_open() && ocg_ui_call_here(m) && m->call.call_id) {
        g_call_view_id = m->call.call_id;
        call_chat_select(m->call.chat_channel);
        ocg_composer_layout_composer(hwnd);
    }
    /* The call's chat, once the view has it. */
    if (m && ocg_ui_view() == OCG_VIEW_CALL && g_call_view_id && !ocg_ui_call_view_ch()) {
        const oca_call_view *v = view_call(m);
        if (v && v->chat_channel && oca_model_channel((oca_model *)m, v->chat_channel)) {
            call_chat_select(v->chat_channel);
            ocg_composer_layout_composer(hwnd);
        }
    }
    /* New Call: a channel's members, asked for to add, are here. */
    if (g_cpick_conv_pending && m && m->chanmem_channel == g_cpick_conv_pending && !m->chanmem_loading) {
        for (size_t u = 0; u < m->n_chanmem; u++) if (newcall_set(m, m->chanmem[u].user_id, 1) < 0) break;
        g_cpick_conv_pending = 0;
        ocg_ui_invalidate();
    }
    /* A call that ended while Calls is shown moves to Past: the history again. */
    {
        static size_t last_calls;
        if (m && (ocg_ui_view() == OCG_VIEW_CALLS || ocg_ui_view() == OCG_VIEW_CALLPAGE) && m->n_calls < last_calls && ocg_ui_client()) {
            g_home_more_asked = 0;
            oca_client_call_history(ocg_ui_client(), 0);
        }
        last_calls = m ? m->n_calls : 0;
    }
    /* While Calls is on screen, what it lists is seen: the watermark is the
     * newest call's own start, on the daemon's clock, so a machine whose clock
     * differs from the daemon's does not see them come back. */
    if (m && ocg_ui_view() == OCG_VIEW_CALLS && m->n_call_missed && ocg_ui_client()) {
        uint64_t newest = ocg_prefs_calls_seen_ms();
        for (size_t i = 0; i < m->n_call_hist; i++) if (m->call_hist[i].started_at > newest) newest = m->call_hist[i].started_at;
        ocg_prefs_calls_seen_ms_set(newest);
        oca_client_calls_seen(ocg_ui_client(), newest);
        ocg_prefs_save();
    }
    /* A card's Play: the page is here, so its recording plays. */
    if (g_card_play_id && m && m->call_page && m->call_page->call_id == g_card_play_id) {
        const oca_call_page_view *pg = m->call_page;
        for (uint16_t i = 0; i < pg->n_recordings; i++)
            if (pg->recordings[i].state == OCW_CALL_REC_READY && pg->recordings[i].attachment_id) {
                oca_attachment at;
                memset(&at, 0, sizeof at);
                at.id = pg->recordings[i].attachment_id;
                snprintf(at.filename, sizeof at.filename, "Recording of %.100s.mp4", pg->subject);
                snprintf(at.mime, sizeof at.mime, "video/mp4");
                at.size = pg->recordings[i].bytes;
                ocg_composer_vm_open_player(hwnd, &at);
                break;
            }
        g_card_play_id = 0;
    }
    /* Call back: its page is here, so New Call opens with its people and subject. */
    if (g_callback_id && m && m->call_page && m->call_page->call_id == g_callback_id) {
        const oca_call_page_view *pg = m->call_page;
        uint64_t who[OCG_CC_MAX_PICK]; int n = 0;
        #define WHO_ADD(u) do { uint64_t _u = (u); int _d = !_u || _u == m->user_id; \
            for (int _k = 0; _k < n && !_d; _k++) _d = who[_k] == _u; if (!_d && n < OCG_CC_MAX_PICK) who[n++] = _u; } while (0)
        WHO_ADD(pg->starter);
        for (uint16_t k = 0; k < pg->n_invitees; k++) WHO_ADD(pg->invitees[k].user_id);
        for (uint16_t k = 0; k < pg->n_stays; k++) WHO_ADD(pg->stays[k].user_id);
        #undef WHO_ADD
        char subject[OCW_CALL_SUBJECT_MAX + 1];
        snprintf(subject, sizeof subject, "%s", pg->subject);
        uint64_t from = pg->from_channel;
        g_callback_id = 0;
        call_pick_open(hwnd, from, 0, who, n, n);
        if (g_cpick_subject) ocg_field_set(g_cpick_subject, subject);
    }
    /* Said to a screen reader (CALLS.md §8): a recording started or stopped,
     * and each join and leave, once each, in the call this user is in. */
    {
        static uint64_t said_call, said_parts[OCW_MAX_CALL_PARTICIPANTS];
        static int said_rec, said_n;
        if (!ocg_ui_call_here(m)) {
            said_call = 0;
        } else if (said_call != m->call.call_id) {
            said_call = m->call.call_id;
            said_n = 0;
            for (int i = 0; i < m->call.n_parts && said_n < (int)OCW_MAX_CALL_PARTICIPANTS; i++)
                if (!m->call.recorder[i]) said_parts[said_n++] = m->call.parts[i];
            said_rec = m->call.recording;
            if (said_rec) {
                char t[112], lbl[96];
                ocg_msgtext_rec_mark_text(m, m->call.rec_by, 1, lbl, sizeof lbl);
                snprintf(t, sizeof t, "This call is being recorded. %s", lbl);
                call_say(t);
            }
        } else {
            char t[112];
            for (int i = 0; i < m->call.n_parts; i++) {
                if (m->call.recorder[i] || m->call.parts[i] == m->user_id) continue;
                int had = 0;
                for (int k = 0; k < said_n; k++) had |= said_parts[k] == m->call.parts[i];
                if (!had) {
                    const char *nm = oca_model_user_name(m, m->call.parts[i]);
                    snprintf(t, sizeof t, "%s joined", nm && nm[0] ? nm : "Someone");
                    call_say(t);
                }
            }
            for (int k = 0; k < said_n; k++) {
                if (said_parts[k] == m->user_id) continue;
                int has = 0;
                for (int i = 0; i < m->call.n_parts; i++) has |= !m->call.recorder[i] && m->call.parts[i] == said_parts[k];
                if (!has) {
                    const char *nm = oca_model_user_name(m, said_parts[k]);
                    snprintf(t, sizeof t, "%s left", nm && nm[0] ? nm : "Someone");
                    call_say(t);
                }
            }
            said_n = 0;
            for (int i = 0; i < m->call.n_parts && said_n < (int)OCW_MAX_CALL_PARTICIPANTS; i++)
                if (!m->call.recorder[i]) said_parts[said_n++] = m->call.parts[i];
            if (m->call.recording != said_rec) {
                said_rec = m->call.recording;
                if (said_rec) {
                    if (m->call.rec_by == m->user_id) snprintf(t, sizeof t, "You started recording");
                    else {
                        const char *nm = m->call.rec_by ? oca_model_user_name(m, m->call.rec_by) : NULL;
                        snprintf(t, sizeof t, "%s started recording", nm && nm[0] ? nm : "Someone");
                    }
                } else {
                    snprintf(t, sizeof t, "Recording stopped");
                }
                call_say(t);
            }
        }
    }
    /* Back in after a rejoin that turned the camera on again (the daemon was
     * told already): the engine opens it, and if it cannot, the daemon is told
     * it is off after all. While a retry waits, the countdown is redrawn each
     * second. */
    {
        static const oca_model *cam_m;
        static uint32_t cam_seq;
        if (m && m != cam_m) { cam_m = m; cam_seq = m->call_cam_seq; }
        if (m && m->call_cam_seq != cam_seq) {
            cam_seq = m->call_cam_seq;
            if (ocg_ui_call_here(m) && g_call_engine && !g_cam_on) {
                call_devices_refresh();
                int w, h, fps;
                ocg_plat_camera_limits(&w, &h, &fps);
                if (occ_call_engine_camera_start(g_call_engine, cam_dev_id(), w, h, fps) == 0) g_cam_on = 1;
                else oca_client_call_camera(ocg_ui_client(), m->call.call_id, 0);
            }
        }
        static uint64_t shown_s;
        if (call_back_here(m) && m->call_rejoin_next_ms) {
            uint64_t s_now = ocg_ui_now_ms() / 1000;
            if (s_now != shown_s) { shown_s = s_now; ocg_ui_invalidate(); }
        }
    }
    /* Joined from the pre-join screen: muted, and the camera on, as it chose. */
    if (g_pj_apply_id && ocg_ui_call_here(m) && m->call.call_id == g_pj_apply_id && g_call_engine) {
        if (g_pj_apply_mute) occ_call_engine_set_mute(g_call_engine, 1);
        if (g_pj_apply_cam && !g_cam_on) cam_set(1);
        g_pj_apply_id = 0;
    }
    /* Joined from the recorded call's notice: what it said was seen, so the
     * engine sends (CALLS.md §8). */
    if (g_rec_ack_id && ocg_ui_call_here(m) && m->call.call_id == g_rec_ack_id && g_call_engine &&
        occ_call_engine_recording_gated(g_call_engine)) {
        occ_call_engine_ack_recording(g_call_engine);
        g_rec_ack_id = 0;
    }
    if (m && m->call_error_seq != g_call_err_seq) {
        g_call_err_seq = m->call_error_seq;
        g_call_err_at = ocg_ui_now_ms();
        if (m->call_error == OCW_ERR_CALL_FULL) ocg_a11y_announce("The call is full");
        if (m->call_error == OCW_ERR_SHARE_LIMIT && g_share_on) {
            /* Refused at the cap: this share never began (REQ-161). */
            ocg_calls_share_end(0);
            ocg_feedback_failed("Four people are sharing already. You can share once one of them stops.");
        }
    }
    /* Someone else's hand going up is said, once a raising (CALLS.md §5.8). */
    if (m && g_call_engine && ocg_ui_call_here(m)) {
        static uint64_t up_seen[32];
        static int n_up_seen;
        static occ_call_stats hs;
        memset(&hs, 0, sizeof hs);
        occ_call_engine_stats(g_call_engine, &hs);
        uint64_t now_up[32];
        int n_now = 0;
        for (int k = 0; k < hs.n_peers && n_now < 32; k++) {
            if (!hs.peers[k].hand) continue;
            uint64_t u = hs.peers[k].user_id;
            now_up[n_now++] = u;
            int was = 0;
            for (int j = 0; j < n_up_seen; j++) was |= up_seen[j] == u;
            if (!was) {
                char t[160];
                const char *nm = oca_model_user_name(m, u);
                snprintf(t, sizeof t, "%s raised their hand", nm && nm[0] ? nm : "Someone");
                ocg_a11y_announce(t);
            }
        }
        memcpy(up_seen, now_up, (size_t)n_now * sizeof now_up[0]);
        n_up_seen = n_now;
    }
    /* Getting back into a call (PROTOCOL.md §5.17): said as it starts, and how
     * it ended -- each once, and only for the model they happened in. */
    static const oca_model *seq_m;
    static uint32_t back_seq, lost_seq;
    static uint64_t rejoin_said;
    if (m && m != seq_m) { seq_m = m; back_seq = m->call_back_seq; lost_seq = m->call_lost_seq; rejoin_said = 0; }
    if (m && ocg_ui_call_client() == ocg_ui_client()) {
        if (m->call_rejoining && m->call_rejoining != rejoin_said) ocg_a11y_announce("Reconnecting to the call");
        rejoin_said = m->call_rejoining;
        if (m->call_back_seq != back_seq) { back_seq = m->call_back_seq; ocg_feedback_confirm("Back in the call."); }
        if (m->call_lost_seq != lost_seq) {
            lost_seq = m->call_lost_seq;
            ocg_feedback_failed("Lost the call. Join it again from the channel.");
        }
    }
    if (m) share_tick(hwnd);
    tr_tick(hwnd, m);
    if (m) cam_tick();
    /* Out of the call, no picture of anyone is kept. */
    if (!ocg_ui_call_here(m) && g_cam_pics_held) cam_pics_clear();
}

static void call_open_device_menu(ocg_window *hwnd, int speakers) {
    (void)hwnd;
    call_devices_refresh();
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION(speakers ? "SPEAKER" : "MICROPHONE");
    char lbl[300];
    uint32_t cur = speakers ? ocg_prefs_call_spk_h() : ocg_prefs_call_mic_h();
    const ocv_audio_device *d = speakers ? g_call_spks : g_call_mics;
    int n = speakers ? g_call_nspks : g_call_nmics;
    int any = 0;
    for (int i = 0; i < n; i++) if (ocg_ui_hash32(d[i].id) == cur) any = 1;
    for (int i = 0; i < n && i < CC_MAX_DEV; i++) {
        int on = any ? ocg_ui_hash32(d[i].id) == cur : d[i].is_default;
        snprintf(lbl, sizeof lbl, "%s%s", on ? "\xE2\x9C\x93 " : "    ", d[i].name);
        OCG_MI_ITEM((speakers ? OCG_CC_SPK0 : OCG_CC_MIC0) + i, lbl);
    }
    ocg_rectf field = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < ocg_msgtext_n_call_btns(); i++)
        if (ocg_msgtext_call_btns()[i].cmd == (speakers ? OCG_CC_SPKMENU : OCG_CC_MICMENU)) field = ocg_msgtext_call_btns()[i].r;
    ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_w_set(OCG_UIS(300));
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    ocg_menu_x_set(field.left);
    ocg_menu_y_set(field.top - 4 - h);             /* the controls sit at the bottom: open upward */
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    ocg_ui_invalidate();
}

/* The camera picker (REQ-160): the cameras there are, the chosen one ticked. */
static void call_open_camera_menu(void) {
    call_devices_refresh();
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("CAMERA");
    char lbl[300];
    int any = 0;
    for (int i = 0; i < g_ncams; i++) if (ocg_ui_hash32(g_cams[i].id) == ocg_prefs_cam_h()) any = 1;
    if (!g_ncams) OCG_MI_ITEM(-1, "No camera was found");
    for (int i = 0; i < g_ncams && i < CC_MAX_DEV; i++) {
        int on = any ? ocg_ui_hash32(g_cams[i].id) == ocg_prefs_cam_h() : i == 0;
        snprintf(lbl, sizeof lbl, "%s%s", on ? "\xE2\x9C\x93 " : "    ", g_cams[i].name);
        OCG_MI_ITEM(OCG_CC_CAM0 + i, lbl);
    }
    ocg_rectf field = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < ocg_msgtext_n_call_btns(); i++) if (ocg_msgtext_call_btns()[i].cmd == OCG_CC_CAMMENU) field = ocg_msgtext_call_btns()[i].r;
    ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_w_set(OCG_UIS(300));
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    ocg_menu_x_set(field.left);
    ocg_menu_y_set(field.top - 4 - h);             /* the controls sit at the bottom: open upward */
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    ocg_ui_invalidate();
}

/* The "+" on Calls: which conversation to call, the most recently active first. */
static void call_open_conv_menu(ocg_window *hwnd) {
    (void)hwnd;
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("START A CALL IN");
    int n = 0;
    uint64_t last[CC_MAX_CONV]; uint64_t at[CC_MAX_CONV];
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (!c->joined || c->archived) continue;
        uint64_t t = c->n_msgs ? c->msgs[c->n_msgs - 1].server_time : c->created_at;
        int k = n < CC_MAX_CONV ? n++ : CC_MAX_CONV - 1;
        if (k == CC_MAX_CONV - 1 && n == CC_MAX_CONV && at[k] > t) continue;
        while (k > 0 && at[k - 1] < t) { at[k] = at[k - 1]; last[k] = last[k - 1]; k--; }
        at[k] = t; last[k] = c->channel_id;
    }
    char lbl[140];
    for (int i = 0; i < n && i < 12; i++) {
        g_call_convs[i] = last[i];
        ocg_calls_call_conv_label(m, last[i], lbl, sizeof lbl);
        OCG_MI_ITEM(OCG_CC_CONV0 + i, lbl);
    }
    ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_w_set(OCG_UIS(280));
    ocg_menu_x_set(g_calls_plus.left);
    ocg_menu_y_set(g_calls_plus.bottom + 4);
    ocg_ui_invalidate();
}

static void call_prefs_changed(void) { ocg_prefs_save(); }

void ocg_calls_pdm_cmd(ocg_window *hwnd, int cmd) {
    oca_model *m = (oca_model *)ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    if (cmd >= OCG_PD_ACCEPT0 && cmd < OCG_PD_DECLINE0 + OCA_PDM_VIEW_MAX) {
        int dec = cmd >= OCG_PD_DECLINE0;
        size_t i = (size_t)(cmd - (dec ? OCG_PD_DECLINE0 : OCG_PD_ACCEPT0));
        if (i < m->n_pdms && m->pdms[i].state == OCA_PDM_EV_INVITED) {
            if (dec) oca_client_pdm_decline(ocg_ui_client(), m->pdms[i].id);
            else { oca_client_pdm_accept(ocg_ui_client(), m->pdms[i].id); g_pdm_ask_peer = m->pdms[i].peer; }
        }
        ocg_ui_invalidate();
        return;
    }
    const oca_channel *c = ocg_ui_sel() ? oca_model_channel(m, ocg_ui_sel()) : NULL;
    oca_pdm_view *v = c && c->e2e ? oca_model_pdm(m, c->channel_id) : NULL;
    if (!v) return;
    char body[480], rows[80];
    /* The seven words as two rows, four and three, as they are read aloud. */
    {
        size_t o = 0; int g = 0;
        for (const char *p = v->safety; *p && o + 2 < sizeof rows; p++) {
            if (*p == ' ') { rows[o++] = (++g == 4) ? '\n' : ' '; continue; }
            rows[o++] = *p;
        }
        rows[o] = '\0';
    }
    switch (cmd) {
    case OCG_PD_CLOSE: oca_client_pdm_close(ocg_ui_client(), v->id); break;
    case PD_FORGET:
        oca_model_pdm_forget(m, v->id);
        ocg_ui_sel_set(0);
        ocg_ui_ensure_selection(m);
        ocg_composer_layout_composer(hwnd);
        break;
    case OCG_PD_SAFETY:
        snprintf(body, sizeof body, "%s\n\nThe same seven words should show on %s's device. Compare every "
                 "word, in person or on a call, not only the first few: if they all match, no one is in the middle.",
                 rows, oca_model_user_name(m, v->peer));
        ocg_modal_confirm_open(hwnd, OCG_CONF_PDM_SAFETY, v->id, "Safety words", body, "Done");
        break;
    case PD_TRUST:
        snprintf(body, sizeof body, "%s\n\nTrust this key only if %s's device shows the same seven words, "
                 "every one of them.", rows, oca_model_user_name(m, v->peer));
        ocg_modal_confirm_open(hwnd, OCG_CONF_PDM_TRUST, v->id, "Compare the safety words", body, "They match: trust");
        break;
    }
    ocg_ui_invalidate();
}

void ocg_calls_pdm_tick(ocg_window *hwnd) {
    static const oca_model *seq_m;
    static uint32_t seen_seq, refused_seq;
    static struct { uint64_t id; uint8_t state; } said[OCA_PDM_VIEW_MAX];
    const oca_model *cm = ocg_ui_model();
    oca_model *m = (oca_model *)cm;
    if (!m) return;
    if (m != seq_m) { seq_m = m; seen_seq = m->pdm_seq; refused_seq = m->pdm_refused_seq; memset(said, 0, sizeof said); }
    if (m->pdm_refused_seq != refused_seq) {
        refused_seq = m->pdm_refused_seq;
        char t[200];
        /* One sentence for every refusal, as the daemon gives one answer: true
         * whether they are signed out, block you or take no new DMs, and
         * saying nothing of which. */
        snprintf(t, sizeof t, "Couldn't start an encrypted conversation with %s. They may not be signed in.",
                 oca_model_user_name(m, m->pdm_refused_peer));
        ocg_feedback_failed(t);
        g_pdm_ask_peer = 0;
        free(g_pdm_ask_text); g_pdm_ask_text = NULL;
    }
    /* Asked for (or accepted) here: shown as soon as its channel is. */
    static uint64_t shown;
    for (size_t i = 0; g_pdm_ask_peer && i < m->n_pdms; i++) {
        const oca_pdm_view *v = &m->pdms[i];
        if (v->peer != g_pdm_ask_peer || v->id == shown || v->state == OCA_PDM_EV_INVITED ||
            v->state == OCA_PDM_EV_ENDED || !oca_model_channel(m, v->id)) continue;
        shown = v->id;
        ocg_ui_select_channel(v->id);
        ocg_ui_view_set(OCG_VIEW_HOME);
        ocg_composer_layout_composer(hwnd);
        ocg_ui_invalidate();
    }
    if (m->pdm_seq == seen_seq) return;
    seen_seq = m->pdm_seq;
    for (size_t i = 0; i < m->n_pdms; i++) {
        oca_pdm_view *v = &m->pdms[i];
        int k = -1, fk = -1;
        for (int j = 0; j < OCA_PDM_VIEW_MAX; j++) { if (said[j].id == v->id) k = j; if (!said[j].id && fk < 0) fk = j; }
        if (k < 0 && fk >= 0) { k = fk; said[k].id = v->id; said[k].state = 0; }
        if (k < 0 || said[k].state == v->state) continue;
        said[k].state = v->state;
        if (v->state == OCA_PDM_EV_INVITED) {
            char t[200];
            snprintf(t, sizeof t, "%s asks for an end-to-end encrypted conversation.", oca_model_user_name(m, v->peer));
            /* The words of the request only, never of a message. */
            if (ocg_prefs_pref_notify() != OCG_NOTIFY_OFF) ocg_notify_plain("Encrypted conversation", t);
        }
        /* Open: what was typed in New message goes into it, checked as the
         * text New message opens any DM for is (ocg_composer_bc_gate, REQ-221). The daemon
         * cannot read it, so a broadcast in it notifies nobody, and the check
         * says so without its member list. */
        if (v->state == OCA_PDM_EV_OPEN && g_pdm_ask_peer == v->peer) {
            if (g_pdm_ask_text && ocg_composer_bc_gate(OCG_BCS_OPENED, v->id, 0, g_pdm_ask_text))
                oca_client_send(ocg_ui_client(), v->id, g_pdm_ask_text);
            free(g_pdm_ask_text); g_pdm_ask_text = NULL;
            g_pdm_ask_peer = 0;
        }
        if (v->state == OCA_PDM_EV_ENDED && g_pdm_ask_peer == v->peer) {
            g_pdm_ask_peer = 0;
            free(g_pdm_ask_text); g_pdm_ask_text = NULL;
        }
    }
    ocg_ui_invalidate();
}

void ocg_calls_call_cmd(ocg_window *hwnd, int cmd) {
    if (cmd >= OCG_CC_REACT0 && cmd < OCG_CC_REACT0 + OCC_N_REACTIONS) {
        if (g_call_engine && occ_call_engine_react(g_call_engine, cmd - OCG_CC_REACT0) != 0)
            ocg_feedback_failed("One reaction a second.");
        ocg_ui_invalidate();
        return;
    }
    if (cmd >= OCG_PD_FIRST && cmd <= OCG_PD_LAST) { ocg_calls_pdm_cmd(hwnd, cmd); return; }
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    int in = ocg_ui_call_here(m);
    if (cmd >= OCG_CH_MORE && cmd <= OCG_CH_LAST) {
        if (cmd == OCG_CH_MORE) {
            if (m->n_call_hist) oca_client_call_history(ocg_ui_client(), m->call_hist[m->n_call_hist - 1].started_at);
        } else if (cmd == OCG_CH_TMORE) {
            if (m->call_page && m->call_page->call_id == g_cpage_id)
                oca_client_call_detail(ocg_ui_client(), g_cpage_id, m->call_page->n_lines);
        } else if (cmd == OCG_CH_PAGE_JOIN) {
            if (in && m->call.call_id == g_cpage_id) ocg_calls_call_open_view(hwnd, g_cpage_id);
            else call_join_id(hwnd, g_cpage_id, 0);
            return;
        } else if (cmd >= OCG_CH_PLAY0 && cmd < OCG_CH_PLAY0 + 16) {
            /* A recording, played as a video message is (ARCH-110). */
            const oca_call_page_view *p = m->call_page;
            int i = cmd - OCG_CH_PLAY0;
            if (p && p->call_id == g_cpage_id && i < p->n_recordings && p->recordings[i].attachment_id) {
                oca_attachment at;
                memset(&at, 0, sizeof at);
                at.id = p->recordings[i].attachment_id;
                snprintf(at.filename, sizeof at.filename, "Recording of %.100s.mp4", p->subject);
                snprintf(at.mime, sizeof at.mime, "video/mp4");
                at.size = p->recordings[i].bytes;
                ocg_composer_vm_open_player(hwnd, &at);
            }
        } else if (cmd >= OCG_CH_FILTER0 && cmd < OCG_CH_FILTER0 + 3) {
            g_home_filter = cmd - OCG_CH_FILTER0;
            g_home_scroll = 0;
        } else if (cmd == OCG_CH_BACK) {
            ocg_ui_view_set(OCG_VIEW_CALLS);
            ocg_composer_layout_composer(hwnd);
        } else if (cmd == OCG_CH_OPENFULL) {
            if (g_cpage_id) call_open_page(hwnd, g_cpage_id);
            return;
        } else if (cmd >= OCG_CH_ROW0 && cmd < OCG_CH_ROW0 + OCG_CH_ROWS_MAX) {
            int i = cmd - OCG_CH_ROW0;
            if (i >= ocg_msgtext_n_home()) return;
            /* On a wide window the page opens beside the list; else in its place. */
            if (ocg_ui_view() == OCG_VIEW_CALLS && g_home_split) {
                g_cpage_id = ocg_msgtext_home_ids()[i];
                g_cpage_scroll = 0;
                if (ocg_ui_client()) oca_client_call_detail(ocg_ui_client(), g_cpage_id, 0);
            } else {
                call_open_page(hwnd, ocg_msgtext_home_ids()[i]);
            }
            ocg_ui_invalidate();
            return;
        } else if (cmd >= OCG_CH_CALLBACK0 && cmd < OCG_CH_CALLBACK0 + OCG_CH_ROWS_MAX) {
            /* Call back: the same people and subject, in New Call, once the
             * call's page says who they were. */
            int i = cmd - OCG_CH_CALLBACK0;
            if (i < ocg_msgtext_n_home() && ocg_ui_client()) { g_callback_id = ocg_msgtext_home_ids()[i]; oca_client_call_detail(ocg_ui_client(), g_callback_id, 0); }
            return;
        } else if (cmd >= OCG_CH_JOIN0 && cmd < OCG_CH_JOIN0 + OCG_CH_ROWS_MAX) {
            int i = cmd - OCG_CH_JOIN0;
            if (i < ocg_msgtext_n_home()) {
                if (in && m->call.call_id == ocg_msgtext_home_ids()[i]) ocg_calls_call_open_view(hwnd, ocg_msgtext_home_ids()[i]);
                else call_join_id(hwnd, ocg_msgtext_home_ids()[i], 0);
            }
            return;
        } else if (cmd >= OCG_CH_CARDPLAY0 && cmd <= OCG_CH_LAST) {
            /* A card's Play: its page asked for, the recording played from it. */
            int i = cmd - OCG_CH_CARDPLAY0;
            if (i < ocg_msgtext_n_home() && ocg_ui_client()) { g_card_play_id = ocg_msgtext_home_ids()[i]; oca_client_call_detail(ocg_ui_client(), g_card_play_id, 0); }
            return;
        } else if (cmd >= OCG_CH_NCRES0 && cmd < OCG_CH_NCRES0 + 32) {
            /* A search result: a person asked (or not), a group's people or a
             * conversation's asked -- a channel's once its members are here. */
            int r = cmd - OCG_CH_NCRES0;
            if (r >= g_n_nc_res) return;
            if (g_nc_res[r].kind == NCR_USER) {
                int on = 0;
                for (int k = 0; k < g_cpick_n; k++) if (g_cpick_uid[k] == g_nc_res[r].id) on = g_cpick_on[k];
                newcall_set(m, g_nc_res[r].id, !on);
            } else if (g_nc_res[r].kind == NCR_GROUP) {
                for (size_t k = 0; k < m->n_groups; k++)
                    if (m->groups[k] && m->groups[k]->id == g_nc_res[r].id)
                        for (uint16_t u = 0; u < m->groups[k]->n_members; u++)
                            if (newcall_set(m, m->groups[k]->members[u], 1) < 0) break;
            } else {
                const oca_channel *c = oca_model_channel((oca_model *)m, g_nc_res[r].id);
                if (c && m->chanmem_channel == c->channel_id && !m->chanmem_loading) {
                    for (size_t u = 0; u < m->n_chanmem; u++) if (newcall_set(m, m->chanmem[u].user_id, 1) < 0) break;
                } else if (c) {
                    g_cpick_conv_pending = c->channel_id;
                    oca_client_list_members(ocg_ui_client(), c->channel_id);
                }
            }
            if (g_cpick_q) ocg_field_set(g_cpick_q, "");
            ocg_ui_invalidate();
            return;
        } else if (cmd >= OCG_CH_DECLINE0 && cmd < OCG_CH_DECLINE0 + OCG_CH_ROWS_MAX) {
            int i = cmd - OCG_CH_DECLINE0;
            if (i < ocg_msgtext_n_home()) oca_client_call_decline(ocg_ui_client(), ocg_msgtext_home_ids()[i]);
        }
        ocg_ui_invalidate();
        return;
    }
    switch (cmd) {
    case OCG_CC_MUTE:
        if (g_call_engine && in) {
            int mu = !occ_call_engine_muted(g_call_engine);
            occ_call_engine_set_mute(g_call_engine, mu);
            ocg_a11y_announce(mu ? "Muted" : "Unmuted");
        }
        break;
    case OCG_CC_LEAVE:
        if (in || call_back_here(m)) oca_client_call_leave(ocg_ui_client(), m->call.call_id);
        break;
    case OCG_CC_END:
        /* Asked first: it ends the call for everyone in it. */
        if (in) ocg_modal_confirm_open(hwnd, OCG_CONF_CALL_END, m->call.call_id, "End the call for everyone?",
                             "Everyone in it is taken out of the call, not only you.", "End for everyone");
        return;
    case OCG_CC_JOIN:
        if (g_call_view_id) call_join_id(hwnd, g_call_view_id, 0);
        break;
    case OCG_CC_DECLINE:
        if (g_call_view_id) oca_client_call_decline(ocg_ui_client(), g_call_view_id);
        break;
    case OCG_CC_RECORD:
        if (in) oca_client_call_record(ocg_ui_client(), m->call.call_id, !m->call.recording);
        break;
    case OCG_CC_REC_STOP:
        /* The mark's Stop. */
        if (in && m->call.recording) oca_client_call_record(ocg_ui_client(), m->call.call_id, 0);
        break;
    case OCG_CC_SELFVIEW:
        ocg_prefs_selfview_set((ocg_prefs_selfview() + 1) % 3);
        ocg_a11y_announce(ocg_prefs_selfview() == 0 ? "Self-view shown" : ocg_prefs_selfview() == 1 ? "Self-view small" : "Self-view hidden");
        call_prefs_changed();
        break;
    case OCG_CC_REC_JOIN:
        /* Join: from the pre-join screen, in the call with what it chose and
         * the recording seen; in a call held back for one, it is seen now. */
        if (ocg_ui_pj_open()) {
            uint64_t id = g_pj_id;
            g_pj_apply_id = id;
            g_pj_apply_mute = !g_pj_mic;
            g_pj_apply_cam = g_pj_cam && !g_nc_err;
            ocg_ui_close_overlays();                         /* the preview lets the devices go first */
            call_join_id(hwnd, id, 1);
        } else if (in && g_call_engine && occ_call_engine_recording_gated(g_call_engine)) {
            occ_call_engine_ack_recording(g_call_engine);
            ocg_a11y_announce("Joined. This call is being recorded");
        }
        break;
    case OCG_CC_PJ_MIC:
        g_pj_mic = !g_pj_mic;
        break;
    case OCG_CC_PJ_CAM:
        if (!g_nc_err) g_pj_cam = !g_pj_cam;
        break;
    case OCG_CC_REC_CANCEL:
        call_open_home(hwnd);
        return;
    case OCG_CC_PAGE_OPEN:
        if (g_call_view_id) call_open_page(hwnd, g_call_view_id);
        return;
    case OCG_CC_HOME_OPEN:
        call_open_home(hwnd);
        return;
    case OCG_CC_HOME_NEW: {
        /* New call from Calls home: a subject, and anyone in the workspace. */
        uint64_t cand[OCG_CC_MAX_PICK];
        int n = 0;
        for (size_t i = 0; i < m->n_users && n < OCG_CC_MAX_PICK; i++)
            if (m->users[i].user_id && m->users[i].user_id != m->user_id) cand[n++] = m->users[i].user_id;
        call_pick_open(hwnd, 0, 0, cand, n, 0);
        return;
    }
    case OCG_CC_BANNER_JOIN:
        /* The conversation's banner: into its call, or to it when you are in. */
        if (!ocg_ui_sel()) break;
        if (in && m->call.from_channel == ocg_ui_sel()) ocg_calls_call_open_view(hwnd, m->call.call_id);
        else ocg_calls_call_start_here(hwnd, ocg_ui_sel());
        break;
    case OCG_CC_BANNER_DECLINE:
        if (ocg_ui_sel()) oca_client_call_decline(ocg_ui_client(), ocg_calls_call_id_from(m, ocg_ui_sel()));
        break;
    case OCG_CC_SETTINGS:
        g_call_settings = !g_call_settings;
        if (g_call_settings) call_devices_refresh();
        break;
    case OCG_CC_CHAT:
        ocg_ui_call_chat_hidden_set(!ocg_ui_call_chat_hidden());
        ocg_composer_layout_composer(hwnd);
        break;
    case OCG_CC_CALLBACK:
        /* A missed call's Call back: a new call in the conversation it was in. */
        if (ocg_ui_sel()) ocg_calls_call_start_here(hwnd, ocg_ui_sel());
        break;
    case OCG_CC_INVITE: {
        if (!in) break;
        /* Those of the conversation it was started from, or -- one started
         * from Calls home -- of the workspace. */
        const oca_channel *c = oca_model_channel((oca_model *)m, m->call.from_channel);
        if (c && c->kind != OCW_CHANNEL_KIND_DM && m->chanmem_channel != c->channel_id)
            oca_client_list_members(ocg_ui_client(), c->channel_id);
        uint64_t cand[OCG_CC_MAX_PICK], keep[OCG_CC_MAX_PICK];
        int n = 0, k = 0;
        if (c) n = call_candidates(m, c, cand, OCG_CC_MAX_PICK);
        else for (size_t i = 0; i < m->n_users && n < OCG_CC_MAX_PICK; i++)
            if (m->users[i].user_id && m->users[i].user_id != m->user_id) cand[n++] = m->users[i].user_id;
        for (int i = 0; i < n; i++) {          /* not those already in it or asked */
            int skip = 0;
            for (int j = 0; j < m->call.n_parts; j++) if (m->call.parts[j] == cand[i]) skip = 1;
            for (int j = 0; j < m->call.n_invited; j++) if (m->call.invited[j] == cand[i]) skip = 1;
            if (!skip) keep[k++] = cand[i];
        }
        call_pick_open(hwnd, c ? c->channel_id : 0, 1, keep, k, 0);
        break;
    }
    case OCG_CC_TRANSCRIBE: {
        const oca_model *tm = ocg_ui_model();
        if (tm && ocg_ui_call_here(tm))
            oca_client_call_transcribe(ocg_ui_client(), tm->call.call_id, tm->call.tr_on ? OCW_TRANSCRIBE_STOP : OCW_TRANSCRIBE_START);
        break;
    }
    case OCG_CC_TRANSCRIBE_ME: {
        const oca_model *tm = ocg_ui_model();
        if (!tm || !ocg_ui_call_here(tm) || !tm->call.tr_on) break;
        int me = 0;
        for (int i = 0; i < tm->call.n_tr_consent; i++) if (tm->call.tr_consent[i] == tm->user_id) me = 1;
        oca_client_call_transcribe(ocg_ui_client(), tm->call.call_id, me ? OCW_TRANSCRIBE_REFUSE : OCW_TRANSCRIBE_ALLOW);
        break;
    }
    case OCG_CC_CAPTIONS:
        ocg_prefs_call_captions_set(!ocg_prefs_call_captions());
        ocg_prefs_save();
        break;
    case OCG_CC_BLUR: {   /* off, light, medium, heavy, and round again */
        char say[48];
        ocg_prefs_call_blur_set((ocg_prefs_call_blur() + 1) % OCC_BLUR_COUNT);
        if (g_call_engine) occ_call_engine_camera_blur(g_call_engine, ocg_prefs_call_blur());
        snprintf(say, sizeof say, "Blur background: %s", ocg_prefs_blur_name[ocg_prefs_call_blur()]);
        ocg_a11y_announce(say);
        call_prefs_changed();
        break; }
    case OCG_CC_NS:
        ocg_prefs_call_ns_set(!ocg_prefs_call_ns());
        if (g_call_engine) occ_call_engine_set_noise_suppression(g_call_engine, ocg_prefs_call_ns());
        call_prefs_changed();
        break;
    case OCG_CC_MICMENU: call_open_device_menu(hwnd, 0); return;
    case OCG_CC_SPKMENU: call_open_device_menu(hwnd, 1); return;
    case OCG_CC_HDR:
        if (!ocg_ui_sel()) break;
        if (in && m->call.from_channel == ocg_ui_sel()) ocg_calls_call_open_view(hwnd, m->call.call_id);
        else if (oca_model_call_from(m, ocg_ui_sel())) ocg_calls_call_open_view(hwnd, oca_model_call_from(m, ocg_ui_sel())->call_id);
        else ocg_calls_call_start_here(hwnd, ocg_ui_sel());
        break;
    case OCG_CC_PLUS: call_open_conv_menu(hwnd); return;
    case OCG_CC_THREAD:
        if (m->thread_open) ocg_calls_call_start_thread(hwnd, m->thread_channel, m->thread_parent);
        break;
    case OCG_CC_OPEN:
        if (in || call_back_here(m)) ocg_calls_call_open_view(hwnd, m->call.call_id);
        break;
    case OCG_CC_PICK_GO: {
        uint64_t uids[OCG_CC_MAX_PICK];
        int n = 0;
        for (int i = 0; i < g_cpick_n; i++) if (g_cpick_on[i]) uids[n++] = g_cpick_uid[i];
        if (!n) break;
        if (n > ocg_calls_newcall_room(m)) break;                     /* the counter says so */
        if (g_cpick_invite) {
            if (in) oca_client_call_invite(ocg_ui_client(), m->call.call_id, uids, n);
            ocg_ui_close_overlays();
            break;
        }
        /* A call says what it is about: what was given, or who is asked. */
        char subject[OCW_CALL_SUBJECT_MAX + 1];
        snprintf(subject, sizeof subject, "%s", g_cpick_subject ? g_cpick_subject->buf : "");
        size_t sl = strlen(subject);
        while (sl && subject[sl - 1] == ' ') subject[--sl] = '\0';
        if (!sl) newcall_subject_auto(m, subject, sizeof subject);
        uint64_t from = g_cpick_from;
        ocg_ui_close_overlays();                                   /* the preview lets the devices go first */
        call_take_microphone(hwnd);
        call_claim();
        uint64_t root = g_cpick_thread;
        g_cpick_thread = 0;
        if (root) oca_client_call_start_thread(ocg_ui_client(), from, root, subject, uids, n);
        else      oca_client_call_start(ocg_ui_client(), from, subject, uids, n);
        ocg_calls_call_open_view(hwnd, 0);                            /* the call's own id comes with it */
        break;
    }
    case OCG_CC_PICK_CANCEL:
        ocg_ui_close_overlays();
        break;
    case OCG_CC_SHARE:
        if (in && !g_share_on) share_open_picker(hwnd);
        return;
    case OCG_CC_SHARE_STOP:
        if (g_share_on) { ocg_calls_share_end(1); ocg_a11y_announce("You stopped sharing"); }
        break;
    case OCG_CC_SHARE_FULL:
        g_share_full = share_other(m) ? !g_share_full : 0;
        break;
    case OCG_CC_SHARE_DRAW:
        if (g_call_engine) {
            int on = !occ_call_engine_my_drawing(g_call_engine);
            occ_call_engine_set_drawing(g_call_engine, on);
            ocg_a11y_announce(on ? "Drawing allowed" : "Drawing turned off");
        }
        break;
    case OCG_CC_SHARE_ACTUAL:
        g_share_actual = !g_share_actual;
        g_share_sx = g_share_sy = 0;
        break;
    case OCG_CC_SHAREPICK0: case OCG_CC_SHAREPICK0 + 1: case OCG_CC_SHAREPICK0 + 2: case OCG_CC_SHAREPICK_LAST: {
        /* Another's screen to see: the core tells the engine and the relay. */
        const oca_model *pm = ocg_ui_model();
        uint64_t sh[OCW_MAX_CALL_SHARERS];
        int nsh = pm ? share_others(pm, sh) : 0, k = cmd - OCG_CC_SHAREPICK0;
        if (k < nsh) {
            g_share_pick = sh[k];
            oca_client_call_watch_share(ocg_ui_client(), pm->call.call_id, sh[k]);
            ocg_ui_invalidate();
        }
        break;
    }
    case OCG_CC_CAMERA:
        cam_set(!g_cam_on);
        break;
    case OCG_CC_CAMMENU: call_open_camera_menu(); return;
    case OCG_CC_HAND:
        if (g_call_engine) {
            int up = !occ_call_engine_hand(g_call_engine);
            occ_call_engine_set_hand(g_call_engine, up);
            ocg_a11y_announce(up ? "Hand raised" : "Hand lowered");
        }
        break;
    case OCG_CC_REACT: {
        /* The six, and Be right back, opening upward from the button. */
        ocg_menu_n_mi_set(0);
        OCG_MI_ITEM(OCG_CC_HAND, g_call_engine && occ_call_engine_hand(g_call_engine) ? "Lower hand" : "Raise hand");
        OCG_MI_SECTION("REACT");
        for (int i = 0; i < OCC_N_REACTIONS; i++) OCG_MI_ITEM(OCG_CC_REACT0 + i, OCC_REACTIONS[i]);
        OCG_MI_SECTION("STATUS");
        OCG_MI_ITEM(OCG_CC_BRB, g_call_engine && occ_call_engine_brb(g_call_engine) ? "I'm back" : "Be right back");
        ocg_rectf field = ocg_draw_rf(0, 0, 0, 0);
        for (int i = 0; i < ocg_msgtext_n_call_btns(); i++) if (ocg_msgtext_call_btns()[i].cmd == OCG_CC_REACT) field = ocg_msgtext_call_btns()[i].r;
        ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
        ocg_menu_w_set(OCG_UIS(200));
        float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
        ocg_menu_x_set(field.left);
        ocg_menu_y_set(field.top - 4 - h);
        if (ocg_menu_y() < 8) ocg_menu_y_set(8);
        ocg_ui_invalidate();
        return;
    }
    case OCG_CC_BRB:
        if (g_call_engine) {
            int on = !occ_call_engine_brb(g_call_engine);
            occ_call_engine_set_brb(g_call_engine, on);
            ocg_a11y_announce(on ? "Be right back" : "You're back");
        }
        break;
    case OCG_CC_LAYOUT:
        ocg_prefs_call_layout_set(!ocg_prefs_call_layout());
        ocg_a11y_announce(ocg_prefs_call_layout() ? "Speaker view" : "Grid view");
        call_prefs_changed();
        break;
    default:
        if (cmd >= OCG_CC_SRC0 && cmd < OCG_CC_SRC0 + CC_MAX_SRC) {
            int i = cmd - OCG_CC_SRC0;
            if (in && !g_share_on && i < g_share_nsrcs) share_begin(hwnd, g_share_srcs[i].id, g_share_srcs[i].name);
            break;
        }
        if (cmd >= OCG_CC_CAM0 && cmd < OCG_CC_CAM0 + CC_MAX_DEV) {
            /* Another camera: remembered, and the one in use now if it is on. */
            int i = cmd - OCG_CC_CAM0;
            if (i < g_ncams) ocg_prefs_cam_h_set(ocg_ui_hash32(g_cams[i].id));
            if (g_cam_on) { cam_set(0); cam_set(1); }
            call_prefs_changed();
            break;
        }
        if (cmd >= OCG_CC_MIC0 && cmd < OCG_CC_MIC0 + CC_MAX_DEV) {
            int i = cmd - OCG_CC_MIC0;
            if (i < g_call_nmics) ocg_prefs_call_mic_h_set(ocg_ui_hash32(g_call_mics[i].id));
        } else if (cmd >= OCG_CC_SPK0 && cmd < OCG_CC_SPK0 + CC_MAX_DEV) {
            int i = cmd - OCG_CC_SPK0;
            if (i < g_call_nspks) ocg_prefs_call_spk_h_set(ocg_ui_hash32(g_call_spks[i].id));
        } else if (cmd >= OCG_CC_CONV0 && cmd < OCG_CC_CONV0 + CC_MAX_CONV) {
            ocg_calls_call_start_here(hwnd, g_call_convs[cmd - OCG_CC_CONV0]);
            break;
        } else if ((cmd >= OCG_CC_VOLDN0 && cmd < OCG_CC_VOLDN0 + 40) || (cmd >= OCG_CC_VOLUP0 && cmd < OCG_CC_VOLUP0 + 40)) {
            int up = cmd >= OCG_CC_VOLUP0, i = cmd - (up ? OCG_CC_VOLUP0 : OCG_CC_VOLDN0);
            if (g_call_engine && in && i < m->call.n_parts) {
                uint64_t uid = m->call.parts[i];
                float g = occ_call_engine_volume(g_call_engine, uid) + (up ? 0.25f : -0.25f);
                occ_call_engine_set_volume(g_call_engine, uid, g);
            }
            break;
        } else if (cmd >= OCG_CC_PICK0 && cmd < OCG_CC_PICK0 + OCG_CC_MAX_PICK) {
            int i = cmd - OCG_CC_PICK0;
            if (i < g_cpick_n) newcall_set(m, g_cpick_uid[i], !g_cpick_on[i]);
            break;
        } else {
            return;
        }
        if (g_call_engine)
            occ_call_engine_set_devices(g_call_engine, call_dev_id(g_call_mics, g_call_nmics, ocg_prefs_call_mic_h()),
                                       call_dev_id(g_call_spks, g_call_nspks, ocg_prefs_call_spk_h()));
        call_prefs_changed();
        break;
    }
    ocg_ui_invalidate();
}

int ocg_calls_call_click(ocg_window *hwnd, int x, int y) {
    for (int i = 0; i < ocg_msgtext_n_call_btns(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_call_btns()[i].r, x, y)) { ocg_calls_call_cmd(hwnd, ocg_msgtext_call_btns()[i].cmd); return 1; }
    if (ocg_draw_in_rect(g_cstrip_mute, x, y))  { ocg_calls_call_cmd(hwnd, OCG_CC_MUTE); return 1; }
    if (ocg_draw_in_rect(g_cstrip_leave, x, y)) { ocg_calls_call_cmd(hwnd, OCG_CC_LEAVE); return 1; }
    if (ocg_draw_in_rect(g_cstrip, x, y))       { ocg_calls_call_cmd(hwnd, OCG_CC_OPEN); return 1; }
    if (ocg_draw_in_rect(g_calls_plus, x, y))   { ocg_calls_call_cmd(hwnd, OCG_CC_PLUS); return 1; }
    for (int i = 0; i < g_n_call_rows; i++)
        if (ocg_draw_in_rect(g_call_rows[i].r, x, y)) { ocg_calls_call_cmd(hwnd, OCG_CC_ROW0 + i); return 1; }
    if (ocg_draw_in_rect(g_call_hdr_btn, x, y)) { ocg_calls_call_cmd(hwnd, OCG_CC_HDR); return 1; }
    return 0;
}

int ocg_app_call_ptt(ocg_window *hwnd, int down) {
    (void)hwnd;
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_call_here(m) || !g_call_engine) return 0;
    if (down == g_call_ptt) return 1;
    g_call_ptt = down;
    occ_call_engine_set_ptt(g_call_engine, down);
    ocg_ui_invalidate();
    return 1;
}

/* The screens and windows there are to share, as the recorder lists them. */
static void share_open_picker(ocg_window *hwnd) {
    (void)hwnd;
    g_share_nsrcs = ocv_capture_list_screens(g_share_srcs, CC_MAX_SRC);
    if (g_share_nsrcs < 0) g_share_nsrcs = 0;
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("SHARE");
    char lbl[300];
    if (!g_share_nsrcs) OCG_MI_ITEM(0, "Nothing here can be shared");
    for (int i = 0; i < g_share_nsrcs && i < CC_MAX_SRC; i++) {
        snprintf(lbl, sizeof lbl, "%s: %s", g_share_srcs[i].kind == OCV_SOURCE_WINDOW ? "Window" : "Screen",
                 g_share_srcs[i].name);
        OCG_MI_ITEM(OCG_CC_SRC0 + i, lbl);
    }
    ocg_rectf field = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < ocg_msgtext_n_call_btns(); i++) if (ocg_msgtext_call_btns()[i].cmd == OCG_CC_SHARE) field = ocg_msgtext_call_btns()[i].r;
    ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_w_set(OCG_UIS(340));
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    ocg_menu_x_set(field.right > field.left ? field.left : OCG_UIS(300));
    ocg_menu_y_set((field.bottom > field.top ? field.top : OCG_UIS(400)) - 4 - h);
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    ocg_ui_invalidate();
}

/* Share `id` (a device id from ocv_capture_list_screens) under the name `name`. */
static int share_begin(ocg_window *hwnd, const char *id, const char *name) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_call_here(m) || !g_call_engine) return 0;
    int smw, smh; ocg_plat_share_limits(&smw, &smh);
    if (occ_call_engine_share_start(g_call_engine, id, smw, smh) != 0) {
        ocg_feedback_failed("Screen sharing could not start.");
        return 0;
    }
    snprintf(ocg_bars_share_id(), OCG_BARS_SHARE_ID_CAP, "%s", id);
    snprintf(ocg_bars_share_name(), OCG_BARS_SHARE_NAME_CAP, "%s", name && name[0] ? name : "your screen");
    g_share_on = 1;
    g_share_err_until = 0;
    oca_client_call_share(ocg_ui_client(), m->call.call_id, 1);
    ocg_bars_sharebar_close();
    ocg_bars_sharebar_open(hwnd);
    ocg_a11y_announce("You are sharing your screen");
    return 1;
}

void ocg_calls_share_end(int tell) {
    const oca_model *m = ocg_ui_model();
    if (g_call_engine) occ_call_engine_share_stop(g_call_engine);
    /* Told even before the daemon has named this device: the start is on its
     * way, and a stop after it undoes it. A stop from a non-sharer is nothing. */
    if (tell && g_share_on && ocg_ui_call_here(m)) oca_client_call_share(ocg_ui_client(), m->call.call_id, 0);
    g_share_on = 0;
    ocg_bars_sharebar_close();
}

/* Once a tick, from ocg_calls_call_tick: what the engine and the daemon say about sharing. */
/* A call's transcript (REQ-306, CALLS.md §8.5): this device's part in it. Its
 * speech goes while it consents and not a frame longer; someone else's start
 * asks it once a run; and each start and stop is said. */
static ocvo_calltr *g_tr;
static uint64_t     g_tr_call;

static void tr_send(void *ctx, uint8_t mode, uint64_t ch, uint64_t root, const int16_t *pcm, size_t n) {
    oca_client_stt_send((oca_client *)ctx, mode, ch, root, pcm, n);
}

static void tr_heard(void *ctx, const int16_t *frame) { ocvo_calltr_frame(ctx, frame); }

static void tr_stop_local(void) {
    if (!g_tr) return;
    if (g_call_engine) occ_call_engine_set_heard(g_call_engine, NULL, NULL);   /* no frame reaches it after */
    ocvo_calltr_free(g_tr);
    g_tr = NULL;
    g_tr_call = 0;
}

static void tr_tick(ocg_window *hwnd, const oca_model *m) {
    static int was_on, asked;
    int in = m && ocg_ui_call_here(m) && ocg_ui_call_client() == ocg_ui_client();
    int on = in && m->call.tr_on, mine = 0;
    for (int i = 0; on && i < m->call.n_tr_consent; i++) if (m->call.tr_consent[i] == m->user_id) mine = 1;
    if (mine && g_call_engine && (!g_tr || g_tr_call != m->call.call_id)) {
        tr_stop_local();
        g_tr = ocvo_calltr_new(tr_send, ocg_ui_call_client(), m->call.call_id, m->stt_max_ms);
        if (g_tr) {
            g_tr_call = m->call.call_id;
            occ_call_engine_set_heard(g_call_engine, tr_heard, g_tr);
        }
    } else if (!mine && g_tr) {
        tr_stop_local();
    }
    static int showing;
    int now_showing = captions_showing(m);
    if (showing || now_showing) ocg_ui_invalidate();      /* they come, fade and go by the clock */
    showing = now_showing;
    if (on != was_on) {
        ocg_a11y_announce(on ? "This call is being transcribed" : "Transcription stopped");
        was_on = on;
        asked = 0;
    }
    if (on && !mine && !asked && m->call.tr_by != m->user_id && !ocg_ui_modal_open()) {
        asked = 1;
        const char *bn = oca_model_user_name(m, m->call.tr_by);
        char body[400];
        snprintf(body, sizeof body, "%s started transcribing this call. If you allow it, what you say from now on is "
                 "written down, and the transcript is posted in the call's chat when it stops. Speech of anyone who "
                 "does not allow it is never sent.", (bn && bn[0]) ? bn : "Someone");
        ocg_modal_confirm_open(hwnd, OCG_CONF_CALL_TRANSCRIBE, m->call.call_id, "Allow your speech to be transcribed?", body,
                               "Allow");
    }
}

static void share_tick(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    int in = ocg_ui_call_here(m);
    if (g_share_pick_pending) {
        int drawn = 0;
        for (int i = 0; i < ocg_msgtext_n_call_btns(); i++) if (ocg_msgtext_call_btns()[i].cmd == OCG_CC_SHARE) drawn = 1;
        if (drawn || !in) g_share_pick_pending = 0;
        if (drawn) share_open_picker(hwnd);
    }
    if (g_share_on) {
        occ_call_stats st;
        memset(&st, 0, sizeof st);
        if (g_call_engine) occ_call_engine_stats(g_call_engine, &st);
        if (!in) {
            ocg_calls_share_end(0);                              /* the call is over for this device */
        } else if (st.share_taken) {
            /* The daemon no longer lists this share. */
            ocg_calls_share_end(0);
            ocg_feedback_confirm("Your screen is no longer shared.");
        } else if (st.share_state == 0) {
            ocg_calls_share_end(1);                              /* the source went away, or never opened */
            g_share_err_until = ocg_ui_now_ms() + 8000;
            ocg_feedback_failed("Screen sharing stopped.");
        } else {
            ocg_bars_shareborder_place();                       /* a shared window moves */
            static occ_stroke st_mine[OCC_STROKES_MAX];
            uint64_t now = 0;
            int nst = occ_call_engine_my_strokes(g_call_engine, st_mine, OCC_STROKES_MAX, &now);
            ocg_bars_shareover_tick(g_call_engine && occ_call_engine_my_drawing(g_call_engine), st_mine, nst, now);
        }
    }
    /* The share shown changed: its picture starts over. */
    static uint64_t shown_seen;
    uint64_t shown = in ? share_other(m) : 0;
    if (shown != shown_seen) {
        share_tex_drop();
        g_share_full = 0;
        g_share_actual = 0;
        g_share_sx = g_share_sy = 0;
        shown_seen = shown;
        ocg_ui_invalidate();
    }
    if (!in) g_share_pick = 0;
    uint64_t sharer = in ? m->call.sharer : 0;
    if (sharer != g_share_seen) {
        if (sharer && sharer != m->user_id) {
            const char *sn = oca_model_user_name(m, sharer);
            char t[160];
            snprintf(t, sizeof t, "%s started sharing their screen", (sn && sn[0]) ? sn : "Someone");
            ocg_a11y_announce(t);
            /* A toast only when the call is not on screen: there, the picture says it. */
            if (!(ocg_ui_view() == OCG_VIEW_CALL && g_call_view_id == m->call.call_id)) ocg_feedback_confirm(t);
        }
        if (!sharer || sharer == m->user_id) { share_tex_drop(); g_share_full = 0; }
        g_share_actual = 0;
        g_share_sx = g_share_sy = 0;
        g_share_seen = sharer;
        ocg_ui_invalidate();
    }
}

void ocg_calls_draw_share_full(ocg_gfx *rt, const oca_model *m, float W, float H) {
    uint64_t other = share_other(m);
    if (!g_share_full || !other) { g_share_full = 0; return; }
    ocg_calls_call_rects_reset();                            /* nothing underneath answers a click */
    share_frame_update();
    float bar = OCG_UIS(56);
    draw_share_stage(rt, ocg_draw_rf(0, 0, W, H - bar));
    ocg_rectf b = ocg_draw_rf(0, H - bar, W, H);
    ocg_draw_fill(rt, b, OCG_COL_BASE);
    const char *sn = oca_model_user_name(m, other);
    char sl[160];
    snprintf(sl, sizeof sl, "%s's screen", (sn && sn[0]) ? sn : "Someone's");
    float bh = OCG_UIS(36), by = b.top + (bar - bh) / 2, x = W - 16;
    ocg_rectf ex = ocg_draw_rf(x - ocg_msgtext_call_button_w("Exit full screen", OCP_ICON_MINIMIZE), by, x, by + bh);
    ocg_msgtext_call_button(rt, ex, OCP_ICON_MINIMIZE, "Exit full screen", 0, 0);
    ocg_msgtext_call_btn_add(ex, OCG_CC_SHARE_FULL, "call.share.fullscreen", "Exit full screen");
    const char *al = g_share_actual ? "Fit to window" : "Actual size";
    ocg_rectf ab = ocg_draw_rf(ex.left - 10 - ocg_msgtext_call_button_w(al, -1), by, ex.left - 10, by + bh);
    ocg_msgtext_call_button(rt, ab, -1, al, g_share_actual, 0);
    ocg_msgtext_call_btn_add(ab, OCG_CC_SHARE_ACTUAL, "call.share.actualsize", al);
    ocg_draw_text(rt, sl, ocg_draw_ui_b(), ocg_draw_rf(16, b.top, ab.left - 10, b.bottom), OCG_COL_TEXT);
}

void ocg_calls_notify_call(const char *title, const char *body, const char *source,
                        uint64_t ws_slot, uint64_t channel_id) {
    int snd = ocg_prefs_snd_muted() ? OCG_SNDV_SILENT : ocg_prefs_snd_choice()[OCG_OCSND_CALL];
    if (ocg_prefs_pref_deliver() == OCG_DELIVER_OS && (ocp_osn_caps() & OCP_OSN_CAP_ACTIONS)) {
        char tag[64], grp[64], arg[96], ja[96], da[96];
        snprintf(tag, sizeof tag, "call%llu", (unsigned long long)channel_id);
        snprintf(grp, sizeof grp, "w%llu", (unsigned long long)ws_slot);
        snprintf(arg, sizeof arg, "openchime://%s/c/%llu", ocg_ui_host()[0] ? ocg_ui_host() : "workspace",
                 (unsigned long long)channel_id);
        snprintf(ja, sizeof ja, "join|%llu|%llu|", (unsigned long long)ws_slot, (unsigned long long)channel_id);
        snprintf(da, sizeof da, "decline|%llu|%llu|", (unsigned long long)ws_slot, (unsigned long long)channel_id);
        const char *labels[2] = { "Join", "Decline" }, *args[2] = { ja, da };
        ocg_notify_last_notify_ws_set(ws_slot); ocg_notify_last_notify_cid_set(channel_id);
        ocp_osn n = { title, body, source, tag, grp, arg, snd, NULL, labels, args, 2 };
        if (ocp_osn_show(&n) == OCP_OSN_SHOWN) {
            return;
        }
    }
    ocg_notify_deliver(title, body, source, ws_slot, channel_id, snd);
}

/* What the header's phone does here, as its tooltip and its published name. */
static const char *call_hdr_words(const oca_model *m) {
    if (m && ocg_ui_sel() && ocg_ui_call_here(m) && m->call.from_channel == ocg_ui_sel()) return "Open the call";
    return m && ocg_ui_sel() && oca_model_call_from(m, ocg_ui_sel()) ? "Join the call" : "Start a call";
}

/* Mute's tooltip, in the call view and on the sidebar's strip: the state you are
 * in, not the action (a button reading "Mute" while you are muted says nothing
 * about which you are), and its key. */
static const char *call_mute_words(void) {
    return g_call_engine && occ_call_engine_muted(g_call_engine) ? "You are currently muted"
                                                                 : "You are currently not muted";
}

void ocg_calls_call_tips_draw(ocg_gfx *rt, const oca_model *m, float W) {
    if (ocg_ui_pointer_blocked()) return;
    ocg_rectf b = ocg_draw_in_rect(g_call_mute_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y()) ? g_call_mute_btn
            : ocg_draw_in_rect(g_cstrip_mute, ocg_draw_mouse_x(), ocg_draw_mouse_y()) ? g_cstrip_mute : ocg_draw_rf(0, 0, 0, 0);
    if (b.right > b.left) { ocg_draw_tip(rt, b, call_mute_words(), "Ctrl+Shift+M", 0, W); return; }
    if (ocg_draw_in_rect(g_call_hdr_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y()))
        ocg_draw_tip_below(rt, g_call_hdr_btn, call_hdr_words(m), 0, W);
}

/* This component's state, as the other components reach it. */
occ_call_engine *ocg_calls_call_engine(void) { return g_call_engine; }
uint64_t        ocg_calls_call_view_id(void) { return g_call_view_id; }
float           ocg_calls_home_scroll(void) { return g_home_scroll; }
void            ocg_calls_home_scroll_set(float y) { g_home_scroll = y; }
float           ocg_calls_cpage_scroll(void) { return g_cpage_scroll; }
void            ocg_calls_cpage_scroll_set(float y) { g_cpage_scroll = y; }
int             ocg_calls_home_split(void) { return g_home_split; }
void            ocg_calls_cpick_subject_set(ocg_field *f) { g_cpick_subject = f; }
void            ocg_calls_cpick_q_set(ocg_field *f) { g_cpick_q = f; }
uint64_t ocg_calls_pj_id(void) { return g_pj_id; }
int             ocg_calls_n_sb_live(void) { return g_n_sb_live; }
void            ocg_calls_n_sb_live_set(int n) { g_n_sb_live = n; }
int             ocg_calls_call_ptt(void) { return g_call_ptt; }
void            ocg_calls_call_ptt_set(int on) { g_call_ptt = on; }
int             ocg_calls_cpick_invite(void) { return g_cpick_invite; }
ocg_rectf       ocg_calls_call_hdr_btn(void) { return g_call_hdr_btn; }
void            ocg_calls_call_hdr_btn_set(ocg_rectf r) { g_call_hdr_btn = r; }
ocg_rectf       ocg_calls_cstrip(void) { return g_cstrip; }
ocg_rectf       ocg_calls_cstrip_mute(void) { return g_cstrip_mute; }
ocg_rectf       ocg_calls_cstrip_leave(void) { return g_cstrip_leave; }
const ocg_call_rows *ocg_calls_call_rows(void) { return g_call_rows; }
int             ocg_calls_n_call_rows(void) { return g_n_call_rows; }
void     ocg_calls_pdm_ask_peer_set(uint64_t uid) { g_pdm_ask_peer = uid; }
char    *ocg_calls_pdm_ask_text(void) { return g_pdm_ask_text; }
void     ocg_calls_pdm_ask_text_set(char *text) { g_pdm_ask_text = text; }
int      ocg_calls_share_on(void) { return g_share_on; }
int      ocg_calls_share_full(void) { return g_share_full; }
void     ocg_calls_share_full_set(int on) { g_share_full = on; }
int      ocg_calls_share_actual(void) { return g_share_actual; }
float    ocg_calls_share_sx(void) { return g_share_sx; }
void     ocg_calls_share_sx_set(float x) { g_share_sx = x; }
float    ocg_calls_share_sy(void) { return g_share_sy; }
void     ocg_calls_share_sy_set(float y) { g_share_sy = y; }
ocg_gfx_tex *ocg_calls_share_tex(void) { return g_share_tex; }
ocg_rectf       ocg_calls_share_stage(void) { return g_share_stage; }
void     ocg_calls_share_pick_pending_set(int on) { g_share_pick_pending = on; }
ocg_rectf       ocg_calls_home_list(void) { return g_home_list; }
int ocg_calls_nc_btn_from(void) { return g_nc_btn_from; }
int ocg_calls_nc_btn_to(void) { return g_nc_btn_to; }
