/* Drawing: the primitives over gfx, text and its cache, typefaces, glyphs and
 * custom emoji, icons, avatars and the image cache, chips and tips. */

#include "ocg/draw.h"
#include "ocg/ui.h"
#include "oct/mathlayout.h"

#include <stdio.h>

/* Typography tokens (ARCH-97), in DIPs. Named for their ROLE; the family comes
 * from the platform (ui_family()). One table, so a size is stated once and every
 * format sharing it cannot drift. */
#define FONT_DISPLAY  17.0f       /* view + workspace titles */

#define FONT_TITLE    15.0f       /* channel header, author names */

#define FONT_BODY     15.0f       /* message text AND the composer — one constant,
                                   * so the two can never disagree */

#define FONT_UI       14.0f       /* controls, list rows */

#define FONT_META     12.5f       /* timestamps, sublabels, chips, counts */

#define FONT_MICRO    10.0f       /* rail labels */

/* Dimensions are captured at decode time from ocg_plat_image_decode's
 * out-params (the by-value GetSize ABI hazard is recorded in git history).
 * `px` is the decoded PBGRA image, kept alongside the texture so it can be
 * re-uploaded if the renderer's device resets — same shape the D2D cache had,
 * one target dance lighter: an SDL texture draws into every render pass, screenshots
 * included, so the per-shot bitmap machinery is gone. */
typedef struct { uint64_t id; ocg_gfx_tex *tex; unsigned w, h; uint8_t *px; unsigned stride; } thumbs_entry;

/* ---- the text engine ------------------------------------------------------
 * Every string the chrome draws goes through here: an st_layout shaped by
 * sdltext, rasterized once, kept as a texture keyed by what produced it,
 * and re-blitted for free on the frames between changes. The cache is what
 * turns the raster path's ~0.3 ms per layout into ~zero per frame; a full
 * invalidation (theme, zoom, DPI) just bumps the generation. */
enum { TXT_CACHE = 512 };

typedef struct {
    uint64_t  key;
    ocg_gfx_tex  *tex;
    int       pw, ph;         /* texture pixels */
    float     mw, mh;         /* layout metrics, DIPs */
    float     ox, oy;         /* ink offset inside the layout box, DIPs */
    unsigned  gen, stamp;
} txt_ent;

#define g_txt (g_txt_c[g_txt_target])

static int draw_custom_emoji(ocg_gfx *rt, const char *s, ocg_rectf r);

/* Pinned vertical metrics per token (ARCH-108): the app owns the baseline.
 * DirectWrite's natural metrics are per-font-file and fractional, so a label's
 * seat depended on which weight drew it and which letters it contained. Every
 * UI-family format is pinned instead: an integer baseline and line box derived
 * from the token size, identical across weights and styles of that size.
 *
 * The derivation, not a table of constants, so it holds at every text scale and
 * in every family (ocg_typeface_pin, typeface.c):
 *   baseline = ceil(ascent)          — the raster has no headroom above line 1,
 *                                      so ink must not rise past the box top;
 *   line_h   = round(2·bl − cap)     — puts the cap-ink centre on the line-box
 *                                      centre, which is what makes a MID-seated
 *                                      label agree with a geometrically centred
 *                                      icon without per-site nudges.
 * The ascent and cap height are the chosen family's own, read from the font
 * when the formats are built (ocg_draw_fonts_build -> st_family_metrics); Segoe UI's
 * (unitsPerEm 2048: ascent 2210, cap 1434) are the fallback when they cannot
 * be read. With Segoe UI's this yields, at scale 1, display 26/19, title 23/17,
 * ui 22/16, meta 19/14, micro 15/11. */
static float g_font_asc;   /* the UI family's figures; 0 = Segoe UI's */

/* Pinned vertical metrics per token (ARCH-108): the app owns the baseline.
 * DirectWrite's natural metrics are per-font-file and fractional, so a label's
 * seat depended on which weight drew it and which letters it contained. Every
 * UI-family format is pinned instead: an integer baseline and line box derived
 * from the token size, identical across weights and styles of that size.
 *
 * The derivation, not a table of constants, so it holds at every text scale and
 * in every family (oc_typeface_pin, typeface.c):
 *   baseline = ceil(ascent)          — the raster has no headroom above line 1,
 *                                      so ink must not rise past the box top;
 *   line_h   = round(2·bl − cap)     — puts the cap-ink centre on the line-box
 *                                      centre, which is what makes a MID-seated
 *                                      label agree with a geometrically centred
 *                                      icon without per-site nudges.
 * The ascent and cap height are the chosen family's own, read from the font
 * when the formats are built (fonts_build -> st_family_metrics); Segoe UI's
 * (unitsPerEm 2048: ascent 2210, cap 1434) are the fallback when they cannot
 * be read. With Segoe UI's this yields, at scale 1, display 26/19, title 23/17,
 * ui 22/16, meta 19/14, micro 15/11. */
static float g_font_cap;

/* Avatar tints. Deliberately contains NO green and NO amber: those are the
 * presence colours, and two entries here used to be byte-identical to them
 * (0x3BA55D == online, 0xD9A441 == away). A user whose id hashed to one got an
 * avatar the exact colour of the status dot drawn on its corner, so the dot
 * vanished. Colour means one thing at a time. */
static const uint32_t g_avpal[6] =
    { 0x2563EB, 0x8B5CF6, 0xEC4899, 0xE0725A, 0x0EA5E9, 0x64748B };

static SDL_Window   *g_win;

static SDL_Renderer *g_ren;

static ocg_gfx          *g_gfx;

static st_ctx       *g_st;

static ocg_gfx_tex *g_cap_tex;

static int      g_cap_w;

static int      g_cap_h;

static float    g_cap_dx;   /* ink offset, DIPs — aligned layouts */

static float    g_cap_dy;

static int   g_txt_target;

static ocg_gfx  *g_gfx_for[OCG_TXT_TARGET_COUNT];

static ocg_fmtw *g_display;  /* 17/600 — view + workspace titles */

static ocg_fmtw *g_title;    /* 15/600 — channel header, author names */

static ocg_fmtw *g_body;     /* 15/400 — message text (wrapping) */

static ocg_fmtw *g_ui;       /* 14/400 — controls, list rows */

static ocg_fmtw *g_ui_b;     /* 14/600 — the same, emphasised */

static ocg_fmtw *g_meta;     /* 12.5/400 — timestamps, sublabels, chips */

static ocg_fmtw *g_meta_w;   /* the same, wrapping — paragraphs of explanation */

static ocg_fmtw *g_meta_r;   /* the same, trailing-aligned — timestamps */

static ocg_fmtw *g_avatar;   /* title weight, centred in the avatar tile */

static ocg_fmtw *g_micro;    /* 10/600 — rail labels */

static ocg_fmtw *g_meta_i;   /* meta, ITALIC — placeholder text only */

static ocg_fmtw *g_ui_w;     /* ui, wrapping — the table editor's cell being typed in */

static ocg_fmtw *g_fmt_bold;

static ocg_fmtw *g_fmt_ital;

static ocg_fmtw *g_fmt_quote;

static ocg_fmtw *g_emoji;   /* Segoe UI Emoji, picker cells (22px) */

static ocg_fmtw *g_code;    /* the code family at meta size: snippets (REQ-226) */

static ocg_fmtw *g_code_w;  /* the same, wrapping: a message's source */

static ocg_fmtw *g_emoji_s; /* the same, sized for reaction chips */

static int      g_preview;

/* One cache per render target, for the reason cap_blit gives: a texture cannot
 * cross renderers, so a shared cache would hand the notification window a
 * texture belonging to the shell and draw nothing. */
static txt_ent  g_txt_c[OCG_TXT_TARGET_COUNT][TXT_CACHE];

static unsigned g_txt_gen = 1;

static unsigned g_txt_stamp;

static int   g_pref_textsize = 1;      /* 0 Small … 3 Largest */

static int   g_pref_font = OCG_TYPEFACE_DEFAULT;

static const char *g_font_used;        /* the family the formats are built with */

static int   g_font_missing;           /* the family asked for is not installed */

static ocg_agtbtns g_agtbtns[96];

static int      g_n_agtbtns;

static ocg_dl g_dl[8];

static thumbs_entry g_thumbs[OCG_THUMB_CACHE];

static int      g_n_thumbs;

static uint64_t g_thumb_missing[OCG_THUMB_CACHE];   /* asked for, nothing came back */

static int      g_n_thumb_missing;

static uint64_t g_thumb_pending;                /* one fetch in flight */

static uint64_t g_thumb_deadline;

static int g_mouse_x = -1;

static int g_mouse_y = -1;

static float g_ovl_scroll;

static float g_ovl_max;

static int   g_ovl_kind;          /* which overlay the offset belongs to */

static ocg_rectf g_pane_close;

ocg_gfx_rect ocg_draw_gr(ocg_rectf r) {
    ocg_gfx_rect g = { r.left, r.top, r.right - r.left, r.bottom - r.top };
    return g;
}

static void pin_metrics(float size_scaled, float *lh, float *bl) {
    ocg_typeface_pin(size_scaled, g_font_asc, g_font_cap, lh, bl);
}

void ocg_draw_conn_dot(ocg_gfx *rt, float cx, float cy, float r, int live) {
    if (live) ocg_gfx_ellipse(rt, cx, cy, r, r, OCG_COL_ONLINE, 1.0f);
    else      ocg_gfx_ellipse_stroke(rt, cx, cy, r, r, 1.8f, OCG_COL_ACCENT, 1.0f);
}

void ocg_draw_presence_dot_dnd(ocg_gfx *rt, float cx, float cy, float r,
                                  uint8_t presence, uint32_t surface, int dnd,
                                  float ring) {
    int mark = ocg_presence_mark(presence, dnd);
    uint32_t c = mark == OCG_PMARK_ONLINE ? OCG_COL_ONLINE
               : mark == OCG_PMARK_AWAY   ? OCG_COL_AWAY
               : mark == OCG_PMARK_DND    ? OCG_COL_MUTED : OCG_COL_FAINT;
    /* A ring in the surface colour, as Slack's has: the dot sits ON the
     * avatar, and without a ring it reads as a speck stuck to the edge. The
     * WIDTH is the caller's, because a ring that stays 2 DIP while the dot
     * scales with its tile is most of a small marker. */
    ocg_gfx_ellipse(rt, cx, cy, r + ring, r + ring, surface, 1.0f);
    if (mark == OCG_PMARK_AWAY) {
        /* Half filled, as the terminal client's away glyph is: a ring of the
         * away colour with its left half solid. The ring's width is a fraction
         * of the dot for the same reason the offline hole is, and it sits
         * inside the dot's radius so away is no larger than online. */
        float w = r * 0.3f;
        if (w < 1.0f) w = 1.0f;
        ocg_gfx_ellipse_stroke(rt, cx, cy, r - w / 2.0f, r - w / 2.0f, w, c, 1.0f);
        ocg_gfx_clip_push(rt, (ocg_gfx_rect){ cx - r - 1.0f, cy - r - 1.0f, r + 1.0f, 2.0f * r + 2.0f });
        ocg_gfx_ellipse(rt, cx, cy, r, r, c, 1.0f);
        ocg_gfx_clip_pop(rt);
        return;
    }
    ocg_gfx_ellipse(rt, cx, cy, r, r, c, 1.0f);
    /* Offline reads as an outline, so "not here" is not just a dim fill. The
     * hole is a fraction of the dot for the same reason the ring is: a fixed
     * 1.3 DIP hole in a small dot is a filled dot, and in a large one it is a
     * hairline. */
    if (mark == OCG_PMARK_OFFLINE)
        ocg_gfx_ellipse(rt, cx, cy, r * 0.55f, r * 0.55f, surface, 1.0f);
    if (mark == OCG_PMARK_DND)   /* carve the crescent with the surface colour */
        ocg_gfx_ellipse(rt, cx + r * 0.55f, cy - r * 0.55f, r * 0.95f, r * 0.95f, surface, 1.0f);
}

float ocg_draw_avatar_corner(ocg_rectf tile) {
    float w = tile.right - tile.left, h = tile.bottom - tile.top;
    return (w < h ? w : h) * 0.25f;
}

void ocg_draw_avatar_presence(ocg_gfx *rt, ocg_rectf tile,
                                 uint8_t presence, uint32_t surface, int dnd) {
    float w = tile.right - tile.left, h = tile.bottom - tile.top;
    float side = w < h ? w : h;
    if (side < 8.0f) return;          /* nothing this small can say anything */
    float corner = ocg_draw_avatar_corner(tile);

    float r = side * 0.15f;
    if (r < 2.5f) r = 2.5f;
    if (r > 7.0f) r = 7.0f;
    float ring = r * 0.45f;
    if (ring < 1.0f) ring = 1.0f;

    /* Where the bottom-right diagonal leaves the tile: on the corner arc, whose
     * centre is inset by the corner radius. */
    float cx0 = tile.right - corner, cy0 = tile.bottom - corner;
    const float DIAG = 0.70710678f;
    float cx = cx0 + corner * DIAG, cy = cy0 + corner * DIAG;

    ocg_draw_presence_dot_dnd(rt, cx, cy, r, presence, surface, dnd, ring);
}

static void cap_blit(void *user, const void *bgra, int stride, int pw, int ph,
                     float dx, float dy) {
    (void)user;
    ocg_gfx *dst = g_gfx_for[g_txt_target] ? g_gfx_for[g_txt_target] : g_gfx;
    if (g_cap_tex) { ocg_gfx_tex_destroy(g_cap_tex); g_cap_tex = NULL; }
    g_cap_tex = ocg_gfx_tex_create_text(dst, bgra, stride, pw, ph);
    g_cap_w = pw; g_cap_h = ph;
    g_cap_dx = dx; g_cap_dy = dy;
}

int ocg_draw_in_rect(ocg_rectf r, int x, int y) {
    /* AN EMPTY ocg_irect CONTAINS NOTHING. The app disables a control by zeroing its
     * rect -- a row scrolled out of view, a button a view does not draw -- and an
     * inclusive test made every one of those match a click at exactly (0,0):
     * found live, where one click in the top-left corner added a recipient from a
     * suggestion list that was not on screen. */
    if (r.right <= r.left || r.bottom <= r.top) return 0;
    return (float)x >= r.left && (float)x <= r.right && (float)y >= r.top && (float)y <= r.bottom;
}

ocg_rectf ocg_draw_rf(float l, float t, float r, float b) {
    ocg_rectf x = { l, t, r, b }; return x;
}

void ocg_draw_fill(ocg_gfx *rt, ocg_rectf r, uint32_t rgb) {
    ocg_gfx_fill(rt, ocg_draw_gr(r), rgb, 1.0f);
}

void ocg_draw_fill_round(ocg_gfx *rt, ocg_rectf r, float rad, uint32_t rgb) {
    ocg_gfx_fill_round(rt, ocg_draw_gr(r), rad, rgb, 1.0f);
}

void ocg_draw_fill_round_a(ocg_gfx *rt, ocg_rectf r, float rad, uint32_t rgb, float a) {
    ocg_gfx_fill_round(rt, ocg_draw_gr(r), rad, rgb, a);
}

void ocg_draw_fill_rect_a(ocg_gfx *rt, ocg_rectf r, uint32_t rgb, float a) {
    ocg_gfx_fill(rt, ocg_draw_gr(r), rgb, a);
}

void ocg_draw_stroke_round(ocg_gfx *rt, ocg_rectf r, float rad,
                         uint32_t rgb, float w) {
    ocg_gfx_stroke_round(rt, ocg_draw_gr(r), rad, w, rgb, 1.0f);
}

static uint64_t txt_hash(const char *s, const ocg_fmtw *fm, float w, uint32_t rgb) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        h = (h ^ *p) * 1099511628211ull;
    h = (h ^ (uint64_t)(uintptr_t)fm->f) * 1099511628211ull;
    h = (h ^ (uint64_t)(int)(w * 4.0f)) * 1099511628211ull;
    h = (h ^ rgb) * 1099511628211ull;
    h = (h ^ (uint64_t)fm->align) * 1099511628211ull;
    return h ? h : 1;
}

void ocg_draw_txt_drop_all(void) {
    g_txt_gen++;
}

void ocg_draw_txt_drop_target(int target) {
    for (int i = 0; i < TXT_CACHE; i++) {
        txt_ent *e = &g_txt_c[target][i];
        if (e->tex) ocg_gfx_tex_destroy(e->tex);
        memset(e, 0, sizeof *e);
    }
}

/* Rasterize (or fetch) `s` in `fm` at width `w`; returns the texture and its
 * DIP metrics. NULL when the string is empty. */
static txt_ent *txt_get(const char *s, ocg_fmtw *fm, float w, uint32_t rgb) {
    if (!s || !s[0] || !fm || !fm->f) return NULL;
    uint64_t key = txt_hash(s, fm, w, rgb);
    unsigned slot = (unsigned)(key % TXT_CACHE);
    /* Small open-address probe; collisions evict the older entry. */
    txt_ent *best = &g_txt[slot];
    for (unsigned i = 0; i < 8; i++) {
        txt_ent *e = &g_txt[(slot + i) % TXT_CACHE];
        if (e->key == key && e->gen == g_txt_gen && e->tex) { e->stamp = ++g_txt_stamp; return e; }
        if (!e->tex || e->gen != g_txt_gen) { best = e; break; }
        if (e->stamp < best->stamp) best = e;
    }
    st_layout *l = st_layout_create(g_st, fm->f, s, strlen(s), w, 4000.0f, fm->align);
    if (!l) return NULL;
    st_metrics m;
    st_layout_metrics(l, &m);
    st_draw(g_st, l, 0, 0, rgb, 1.0f);      /* -> cap_blit -> g_cap_tex */
    st_layout_destroy(l);
    if (!g_cap_tex) return NULL;
    if (best->tex) ocg_gfx_tex_destroy(best->tex);
    best->key = key;
    best->tex = g_cap_tex; g_cap_tex = NULL;
    best->pw = g_cap_w; best->ph = g_cap_h;
    best->ox = g_cap_dx; best->oy = g_cap_dy;
    best->mw = m.w; best->mh = m.h;
    best->gen = g_txt_gen;
    best->stamp = ++g_txt_stamp;
    return best;
}

/* Blit a cached raster into `r` honouring the wrapper's paragraph alignment.
 * The texture is drawn at its natural DIP size — never scaled — so glyphs stay
 * exactly as sdltext rasterized them. */
/* Where the LAYOUT BOX's top sits inside `r` for this format's para mode.
 * Shared by the blit below and ocg_draw_text_hl, so highlight fills and glyphs
 * cannot disagree about the origin again. */
static float txt_seat_y(const ocg_fmtw *fm, float mh, ocg_rectf r) {
    float rh = r.bottom - r.top;
    return fm->para == OCG_PARA_MID ? r.top + (rh - mh) / 2.0f
         : fm->para == OCG_PARA_BOT ? r.bottom - mh
                                : r.top;
}

ocg_rectf ocg_draw_baseline_align(ocg_rectf anchor, const ocg_fmtw *af, const ocg_fmtw *of,
                            float l, float r) {
    float dy = (af->baseline - of->baseline)
             - (af->line_h - of->line_h) / 2.0f;
    return ocg_draw_rf(l, anchor.top + dy, r, anchor.bottom + dy);
}

static void txt_blit(ocg_gfx *rt, txt_ent *e, ocg_rectf r, const ocg_fmtw *fm) {
    if (!e) return;
    float scale = ocg_gfx_scale(rt);
    float dw = e->pw / scale, dh = e->ph / scale;
    /* CENTER/RIGHT place the INK box horizontally: for a lone avatar initial
     * or a toolbar letter the line's side bearings read as an off-center
     * glyph, and horizontal optical centering is what a centered label wants.
     *
     * VERTICALLY the FORMAT owns everything (ARCH-108): the line box and the
     * baseline are pinned per size token, so e->mh is string-independent and
     * the seat below is a function of (rect, token) only. The string owns
     * nothing — which is precisely what stops a bold swap or a descender
     * moving a label. The baseline, not the ink top, is snapped to the device
     * pixel grid: integer DIPs are not integer device pixels at 150% DPI, and
     * rounding the top would let two weights of one size land a device row
     * apart. Unpinned formats (emoji, Georgia decorations) keep the natural
     * layout-box seat. */
    float rw = r.right - r.left;
    /* The raster pads two DIPs below-right of the ink (see st_draw). */
    float iw = dw - 2.0f;
    float x = fm->align == ST_ALIGN_CENTER ? r.left + (rw - iw) / 2.0f
            : fm->align == ST_ALIGN_RIGHT  ? r.right - iw
                                           : r.left + e->ox;
    float y_layout = txt_seat_y(fm, e->mh, r);
    float y;
    if (fm->baseline > 0.0f) {
        float top_dev = roundf((y_layout + fm->baseline) * scale)
                      - roundf((fm->baseline - e->oy) * scale);
        y = top_dev / scale;
    } else {
        y = y_layout + e->oy;
    }
    ocg_gfx_rect dst = { x, y, dw, dh };
    ocg_gfx_clip_push(rt, ocg_draw_gr(r));
    ocg_gfx_tex_draw(rt, e->tex, dst, 0.0f, 1.0f);
    ocg_gfx_clip_pop(rt);
}

float ocg_draw_text_width(const char *s, ocg_fmtw *fmt) {
    if (!s || !s[0] || !fmt || !fmt->f) return 0;
    return st_text_width(g_st, fmt->f, s, strlen(s));
}

float ocg_draw_text_height(const char *s, ocg_fmtw *fmt, float w) {
    if (!s || !s[0] || !fmt || !fmt->f || w <= 0) return 0;
    st_layout *l = st_layout_create(g_st, fmt->f, s, strlen(s), w, 4000.0f,
                                    fmt->align);
    if (!l) return 0;
    st_metrics m;
    st_layout_metrics(l, &m);
    st_layout_destroy(l);
    return m.h;
}

/* ":name:" -> "name", or 0 when it is not one. Deliberately strict about the shape:
 * a bare colon in ordinary text must not be read as an emoji. */
static int custom_emoji_id(const char *s, char *name, size_t cap) {
    if (!s || s[0] != ':') return 0;
    const char *e = strchr(s + 1, ':');
    if (!e || e == s + 1) return 0;
    if (e[1] != '\0') return 0;                 /* ":a:b" is text, not one emoji */
    size_t L = (size_t)(e - s - 1);
    if (L + 1 >= cap) return 0;
    memcpy(name, s + 1, L); name[L] = '\0';
    return 1;
}

void ocg_draw_emoji_fmt(ocg_gfx *rt, const char *s, ocg_rectf r, ocg_fmtw *fmt) {
    /* A custom emoji first (REQ-072): every reaction chip, picker cell and reactor
     * row goes through here, so one test covers all of them. */
    if (s && s[0] == ':' && draw_custom_emoji(rt, s, r)) return;
    /* Then a SHORTCODE NAME. A reaction is stored as whatever the client that
     * sent it stored: this GUI's picker stores the glyph, but ":tada:" and a
     * bare "tada" are both legal on the wire and another client may send either.
     * Drawn literally they came out as ellipsized text in the chip -- "t... 1" --
     * which reads as a rendering bug rather than as a reaction.
     *
     * Resolved here rather than in the chip renderer because this is the one
     * place every emoji surface passes through, and a fix in only one of them
     * would leave the reactor list and the picker still showing the name. The
     * catalogue lookup fails closed: a glyph, or anything not in the table,
     * falls through to the text path exactly as before. */
    char name[64];
    if (s && s[0]) {
        const char *look = NULL;
        size_t len = strlen(s);
        if (s[0] == ':' && len > 2 && s[len - 1] == ':' && len - 2 < sizeof name) {
            memcpy(name, s + 1, len - 2);
            name[len - 2] = '\0';
            look = name;
        } else if ((unsigned char)s[0] < 0x80 && len < sizeof name) {
            look = s;                    /* ASCII: a bare name, never a glyph */
        }
        if (look) {
            const char *glyph = oca_emoji_by_name(look);
            if (glyph) s = glyph;
        }
    }
    if (!fmt) return;
    txt_blit(rt, txt_get(s, fmt, r.right - r.left, OCG_COL_TEXT), r, fmt);
}

void ocg_draw_emoji_glyph(ocg_gfx *rt, const char *s, ocg_rectf r) {
    ocg_draw_emoji_fmt(rt, s, r, g_emoji);
}

/* ---- what a frame drew for reading (draw.h) ---- */
static ocg_draw_drawn g_drawn[OCG_DRAWN_MAX];
static int            g_n_drawn, g_layer;
static ocg_draw_drawn g_controls[256];
static char           g_control_aid[256][64];
static int            g_n_controls;

void ocg_draw_drawn_reset(void) { g_n_drawn = 0; g_layer = 0; g_n_controls = 0; }
void ocg_draw_layer_up(void) { g_layer++; }
int  ocg_draw_layer(void) { return g_layer; }
int  ocg_draw_drawn_n(void) { return g_n_drawn; }
const ocg_draw_drawn *ocg_draw_drawn_at(int i) { return i >= 0 && i < g_n_drawn ? &g_drawn[i] : NULL; }

static void drawn_add(const char *s, ocg_rectf r) {
    if (!s || !s[0] || g_n_drawn >= OCG_DRAWN_MAX) return;
    ocg_draw_drawn *d = &g_drawn[g_n_drawn++];
    snprintf(d->text, sizeof d->text, "%s", s);
    d->r = r;
    d->layer = g_layer;
}

void ocg_draw_control(const char *aid, const char *name, ocg_rectf r) {
    if (!aid || g_n_controls >= (int)(sizeof g_controls / sizeof g_controls[0])) return;
    snprintf(g_control_aid[g_n_controls], sizeof g_control_aid[0], "%s", aid);
    snprintf(g_controls[g_n_controls].text, sizeof g_controls[0].text, "%s", name ? name : "");
    g_controls[g_n_controls].r = r;
    g_controls[g_n_controls].layer = g_layer;
    g_n_controls++;
}

int ocg_draw_controls_n(void) { return g_n_controls; }

/* Text a painter laid out itself (a rich layout ocg_draw_text did not draw),
 * recorded as ocg_draw_text records its own. */
void ocg_draw_drawn_add(const char *s, ocg_rectf r) { drawn_add(s, r); }

const ocg_draw_drawn *ocg_draw_control_at(int i, const char **aid) {
    if (i < 0 || i >= g_n_controls) return NULL;
    if (aid) *aid = g_control_aid[i];
    return &g_controls[i];
}

void ocg_draw_text(ocg_gfx *rt, const char *s, ocg_fmtw *fmt,
                      ocg_rectf r, uint32_t rgb) {
    if (!fmt) return;
    drawn_add(s, r);
    txt_blit(rt, txt_get(s, fmt, r.right - r.left, rgb), r, fmt);
}

void ocg_draw_text_hl(ocg_gfx *rt, const char *s, ocg_fmtw *fmt,
                         ocg_rectf r, uint32_t rgb, const char *terms) {
    if (!fmt) return;
    if (!terms || !terms[0] || !s || !s[0]) { ocg_draw_text(rt, s, fmt, r, rgb); return; }
    drawn_add(s, r);
    st_layout *tl = st_layout_create(g_st, fmt->f, s, strlen(s),
                                     r.right - r.left, r.bottom - r.top,
                                     fmt->align);
    if (tl) {
        /* Highlight fills and glyphs must share one origin: the seat the blit
         * will use, not the rect top — for MID formats those differ. */
        st_metrics hm; st_layout_metrics(tl, &hm);
        float hy0 = txt_seat_y(fmt, hm.h, r);
        /* Case-fold both sides byte-wise (ASCII); the daemon's LIKE fold is the
         * same, so highlight and hit agree. */
        size_t n = strlen(s);
        char low[1024];
        if (n >= sizeof low) n = sizeof low - 1;
        for (size_t i = 0; i < n; i++)
            low[i] = (char)((s[i] >= 'A' && s[i] <= 'Z') ? s[i] + 32 : s[i]);
        low[n] = 0;
        const char *p = terms;
        while (*p) {
            while (*p == ' ') p++;
            char term[64]; size_t tn = 0;
            while (*p && *p != ' ' && tn + 1 < sizeof term) {
                char c = *p++;
                term[tn++] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
            }
            term[tn] = 0;
            if (!tn) continue;
            for (const char *at = strstr(low, term); at; at = strstr(at + 1, term)) {
                st_rect hr[8];
                int nr = st_hit_range(tl, (size_t)(at - low), tn, hr, 8);
                if (nr > 8) nr = 8;
                for (int k = 0; k < nr; k++)
                    ocg_draw_fill_round_a(rt, ocg_draw_rf(r.left + hr[k].x - 1, hy0 + hr[k].y,
                                        r.left + hr[k].x + hr[k].w + 1,
                                        hy0 + hr[k].y + hr[k].h), OCG_R_CONTROL, OCG_COL_NOTICE, 0.34f);
            }
        }
        st_layout_destroy(tl);
    }
    ocg_draw_text(rt, s, fmt, r, rgb);
}

void ocg_draw_lucide(ocg_gfx *rt, int id, ocg_rectf box, uint32_t rgb) {
    ocg_gfx_icon(rt, id, ocg_draw_gr(box), 2.0f, rgb, 1.0f);
}

static void mathf_release(void);

static ocg_fmtw *mk_fmt_s(const char *family, float size, int wt,
                      int ta, int pa, int wrap, int italic,
                      float line_h, float baseline) {
    ocg_fmtw *fm = calloc(1, sizeof *fm);
    if (!fm) return NULL;
    st_format_desc d;
    memset(&d, 0, sizeof d);
    d.family = family;
    d.size = size;
    d.weight = wt;
    d.italic = italic ? true : false;
    d.wrap = wrap ? true : false;
    /* A single-line format that outgrows its box stops mid-glyph unless told
     * otherwise; ellipsis here, once, rather than at fifty call sites.
     * Wrapping formats wrap by design and get none. */
    d.trimming = wrap ? ST_TRIM_NONE : ST_TRIM_ELLIPSIS;
    /* The pin (ARCH-108): with both set, DirectWrite's uniform spacing makes
     * every line exactly line_h tall with the baseline exactly here — the same
     * numbers for every weight and style of the size, which is what stops a
     * bold swap or a descender moving a label. 0/0 = natural metrics, kept
     * only for decorations that sit on no shared baseline (emoji, Georgia). */
    d.line_height = line_h;
    d.baseline = baseline;
    fm->f = st_format_create(g_st, &d);
    fm->align = ta;
    fm->para = pa;
    fm->wrap = wrap;
    fm->size = size;
    fm->line_h = line_h;
    fm->baseline = baseline;
    if (!fm->f) { free(fm); return NULL; }
    return fm;
}

static ocg_fmtw *mk_fmt(const char *family, float size, int wt,
                    int ta, int pa, int wrap) {
    float lh, bl;
    pin_metrics(size, &lh, &bl);
    return mk_fmt_s(family, size, wt, ta, pa, wrap, 0, lh, bl);
}

float ocg_draw_textsize_mult(void) {
    static const float M[4] = { 0.90f, 1.00f, 1.12f, 1.25f };
    int i = (g_pref_textsize < 0) ? 0 : (g_pref_textsize > 3 ? 3 : g_pref_textsize);
    return M[i];
}

/* Is a family actually installed? DirectWrite silently substitutes for a
 * missing one, and its substitute is not necessarily the default — so ask
 * rather than hope. */
static int ui_family_present(void *user, const char *family) {
    (void)user;
    return g_st ? st_family_present(g_st, family) : 0;
}

/* Resolve the family and read its figures: once per ocg_draw_fonts_build. */
static void ui_family_resolve(void) {
    g_font_used = ocg_typeface_resolve(g_pref_font, ui_family_present, NULL, &g_font_missing);
    if (!g_st || !st_family_metrics(g_st, g_font_used, &g_font_asc, &g_font_cap))
        g_font_asc = g_font_cap = 0.0f;   /* Segoe UI's figures (ocg_typeface_pin) */
}

static const char *ui_family(void) {
    if (!g_font_used) ui_family_resolve();
    return g_font_used;
}

void ocg_draw_fmt_release(ocg_fmtw **f) {
    if (*f) { st_format_destroy((*f)->f); free(*f); *f = NULL; }
}

void ocg_draw_fonts_build(void) {
    /* The family, and its own ascent and cap height, which every pin below is
     * derived from (ARCH-108). */
    ui_family_resolve();
    const char *UI = ui_family();
    const float k = ocg_ui_text_scale();
    ocg_fmtw **all[] = { &g_display, &g_title, &g_body, &g_ui, &g_ui_b,
                     &g_meta, &g_meta_w, &g_meta_r, &g_avatar, &g_micro,
                     &g_meta_i, &g_fmt_bold, &g_fmt_ital, &g_fmt_quote, &g_ui_w, &g_code, &g_code_w };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) ocg_draw_fmt_release(all[i]);
    mathf_release();
    ocg_draw_txt_drop_all();

    /* Two weights in all chrome (ARCH-97). Bold 700 is markdown's, applied to a
     * range inside a body layout, and appears nowhere in this table. */
    const int REG = 400, SEM = 600;
    const int L = ST_ALIGN_LEFT, C = ST_ALIGN_CENTER, R = ST_ALIGN_RIGHT;
    const int MID = OCG_PARA_MID, TOP = OCG_PARA_TOP;

    g_display = mk_fmt(UI, FONT_DISPLAY * k, SEM, L, MID, 0);
    g_title   = mk_fmt(UI, FONT_TITLE   * k, SEM, L, MID, 0);
    /* Roomier line height on message bodies for readability (Slack-like); the
     * baseline is still the pinned one for its size, so body text and the
     * composer agree with everything else about where 15px text sits. */
    {
        float blh, bbl;
        pin_metrics(FONT_BODY * k, &blh, &bbl);
        g_body = mk_fmt_s(UI, FONT_BODY * k, REG, L, TOP, 1, 0, 22.0f * k, bbl);
    }
    g_ui      = mk_fmt(UI, FONT_UI      * k, REG, L, MID, 0);
    g_ui_b    = mk_fmt(UI, FONT_UI      * k, SEM, L, MID, 0);
    g_meta    = mk_fmt(UI, FONT_META    * k, REG, L, MID, 0);
    g_meta_w  = mk_fmt(UI, FONT_META    * k, REG, L, TOP, 1);
    g_ui_w    = mk_fmt(UI, FONT_UI      * k, REG, L, TOP, 1);
    g_meta_r  = mk_fmt(UI, FONT_META    * k, REG, R, MID, 0);
    /* The avatar initial is title-sized and centred in its tile, both axes. */
    g_avatar  = mk_fmt(UI, FONT_TITLE   * k, SEM, C, MID, 0);
    g_micro   = mk_fmt(UI, FONT_MICRO   * k, SEM, C, MID, 0);
    /* The ONE italic in the app (ARCH-97 names weights, not styles). It marks text
     * that is not content — an empty section's "Empty" — so it cannot be mistaken for
     * a conversation called Empty. A style, not a seventh size token. */
    {
        float ilh, ibl;
        pin_metrics(FONT_META * k, &ilh, &ibl);
        g_meta_i = mk_fmt_s(UI, FONT_META * k, REG, L, MID, 0, 1, ilh, ibl);
    }
    /* The toolbar's B and I; see the format table's history for why the italic
     * is serif (a sans italic capital I reads as a slash, not a letter). */
    g_fmt_bold = mk_fmt(UI, FONT_UI * k, 700, C, MID, 0);
    /* Georgia is a decoration here, on nobody's baseline — unpinned. */
    g_fmt_ital = mk_fmt_s("Georgia", (FONT_UI + 1.0f) * k, REG, C, MID, 0, 1, 0.0f, 0.0f);
    /* Oversized on purpose: a quotation mark occupies the top third of its em
     * box, so at text size it is a speck in the middle of a 24 px button. */
    g_fmt_quote = mk_fmt_s("Georgia", (FONT_UI + 9.0f) * k, 700, C, MID, 0, 0, 0.0f, 0.0f);
    /* A snippet's text (REQ-226): the code family, at meta size, one line per
     * draw, coloured span by span. */
    {
        /* Pinned with Segoe UI's figures whatever the interface font: Consolas
         * is not the chosen family, and its pair stays the one it always had. */
        float clh, cbl;
        ocg_typeface_pin(FONT_META * k, 0.0f, 0.0f, &clh, &cbl);
        g_code = mk_fmt_s("Consolas", FONT_META * k, REG, L, MID, 0, 0, clh, cbl);
        g_code_w = mk_fmt_s("Consolas", FONT_META * k, REG, L, TOP, 1, 0, clh, cbl);
    }
}

void ocg_draw_emoji_fonts_build(void) {
    const float k = ocg_ui_text_scale();
    ocg_draw_fmt_release(&g_emoji);
    ocg_draw_fmt_release(&g_emoji_s);
    /* Emoji are colour squares, not glyphs on a text baseline: they centre by
     * their own ink and never sit beside pinned text on one line — unpinned. */
    g_emoji = mk_fmt_s("Segoe UI Emoji", 22.0f * k, 400, ST_ALIGN_CENTER, OCG_PARA_MID, 0, 0, 0.0f, 0.0f);
    g_emoji_s = mk_fmt_s("Segoe UI Emoji", 13.0f * k, 400, ST_ALIGN_CENTER, OCG_PARA_MID, 0, 0, 0.0f, 0.0f);
}

int ocg_draw_gfx_stack_init(void) {
    g_ren = SDL_CreateRenderer(g_win, NULL);
    if (!g_ren) return 0;
    g_gfx = ocg_gfx_create(g_ren);
    if (!g_gfx) return 0;
    st_sink sink = { NULL, cap_blit };
    g_st = ocg_plat_text_create(&sink);
    if (!g_st) return 0;
    ocg_draw_fonts_build();
    ocg_draw_emoji_fonts_build();
    return 1;
}

void ocg_draw_chip_r(ocg_gfx *rt, ocg_rectf b, const char *label, int on) {
    int hover = !on && ocg_draw_in_rect(b, g_mouse_x, g_mouse_y);
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, on ? OCG_COL_ACCENT : hover ? OCG_COL_HOVER : OCG_COL_INPUT);
    if (!on) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    g_meta->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, g_meta, b, on ? OCG_COL_ON_ACCENT : hover ? OCG_COL_TEXT : OCG_COL_MUTED);
    g_meta->align = ST_ALIGN_LEFT;
}

void ocg_draw_agtbtn(ocg_gfx *rt, ocg_rectf r, const char *label, int danger, int kind, uint64_t id,
                   const char *aid, const char *name) {
    ocg_draw_mem_button(rt, r, label, danger, 0);
    if (g_n_agtbtns >= (int)(sizeof g_agtbtns / sizeof g_agtbtns[0])) return;
    g_agtbtns[g_n_agtbtns].r = r;
    g_agtbtns[g_n_agtbtns].kind = kind;
    g_agtbtns[g_n_agtbtns].id = id;
    snprintf(g_agtbtns[g_n_agtbtns].aid, sizeof g_agtbtns[0].aid, "%s", aid);
    snprintf(g_agtbtns[g_n_agtbtns].name, sizeof g_agtbtns[0].name, "%s", name);
    g_n_agtbtns++;
}

void ocg_draw_chan_dot(ocg_gfx *rt, float x, float cy, uint8_t color) {
    float d = OCG_CHAN_DOT;
    ocg_draw_fill_round(rt, ocg_draw_rf(x, cy - d / 2, x + d, cy + d / 2), OCG_R_PILL, ocg_theme_chan_color(color));
}

void ocg_draw_thumb_decode(uint64_t id, const uint8_t *data, size_t len) {
    if (!g_gfx || !data || !len) return;
    int iw = 0, ih = 0;
    uint8_t *thumb_px = ocg_plat_image_decode(data, len, &iw, &ih);
    unsigned thumb_stride = (unsigned)iw * 4;

    if (!thumb_px) {  /* not decodable: remember, so we do not re-fetch every frame */
        if (g_n_thumb_missing < OCG_THUMB_CACHE) g_thumb_missing[g_n_thumb_missing++] = id;
        return;
    }
    if (g_n_thumbs == OCG_THUMB_CACHE) {          /* oldest out */
        if (g_thumbs[0].tex) ocg_gfx_tex_destroy(g_thumbs[0].tex);
        free(g_thumbs[0].px);
        memmove(&g_thumbs[0], &g_thumbs[1], (OCG_THUMB_CACHE - 1) * sizeof g_thumbs[0]);
        g_n_thumbs--;
    }
    g_thumbs[g_n_thumbs].px = thumb_px;
    g_thumbs[g_n_thumbs].stride = thumb_stride;
    g_thumbs[g_n_thumbs].id = id;
    g_thumbs[g_n_thumbs].tex = ocg_gfx_tex_create_text(g_gfx, thumb_px,
                                                   (int)thumb_stride,
                                                   (int)iw, (int)ih);
    g_thumbs[g_n_thumbs].w = (unsigned)iw;
    g_thumbs[g_n_thumbs].h = (unsigned)ih;
    g_n_thumbs++;
}

void ocg_draw_download_attachment(ocg_window *hwnd, const oca_attachment *a) {
    char path[1024];
    if (!ocg_plat_pick_save(hwnd->sdl, a->filename, path, sizeof path)) return;
    oca_client_download(ocg_ui_client(), a->id, path);
    oca_client_file_opened(ocg_ui_client(), a->id);
    for (int i = 0; i < 8; i++)
        if (!g_dl[i].tag) { g_dl[i].tag = a->id; snprintf(g_dl[i].path, sizeof g_dl[i].path, "%s", path); break; }
}

void ocg_draw_tip(ocg_gfx *rt, ocg_rectf b, const char *name, const char *chord, float lim0, float lim1) {
    float nw = ocg_draw_text_width(name, g_meta);
    float cw = chord && chord[0] ? ocg_draw_text_width(chord, g_meta) : 0;
    float tw = nw + (cw > 0 ? 10 + cw : 0) + 24, th = 26.0f;
    float tx = (b.left + b.right) / 2 - tw / 2;
    if (tx + tw > lim1 + 4) tx = lim1 + 4 - tw;
    if (tx < lim0 - 4) tx = lim0 - 4;
    ocg_rectf tip = ocg_draw_rf(tx, b.top - th - 6, tx + tw, b.top - 6);
    ocg_draw_fill_round(rt, ocg_draw_rf(tip.left + 1, tip.top + 2, tip.right + 1, tip.bottom + 2), OCG_R_CONTROL, OCG_COL_RAIL);   /* shadow */
    ocg_draw_fill_round_a(rt, tip, OCG_R_CONTROL, 0x000000, 0.82f);
    ocg_draw_text(rt, name, g_meta, ocg_draw_rf(tip.left + 12, tip.top, tip.right, tip.bottom), 0xFFFFFF);
    if (cw > 0)
        ocg_draw_text(rt, chord, g_meta, ocg_draw_rf(tip.left + 12 + nw + 10, tip.top, tip.right, tip.bottom), 0xA8ADB4);
}

void ocg_draw_tip_below(ocg_gfx *rt, ocg_rectf b, const char *name, float lim0, float lim1) {
    float tw = ocg_draw_text_width(name, g_meta) + 24, th = 26.0f;
    float tx = (b.left + b.right) / 2 - tw / 2;
    if (tx + tw > lim1 - 4) tx = lim1 - 4 - tw;
    if (tx < lim0 + 4) tx = lim0 + 4;
    ocg_rectf tip = ocg_draw_rf(tx, b.bottom + 6, tx + tw, b.bottom + 6 + th);
    ocg_draw_fill_round(rt, ocg_draw_rf(tip.left + 1, tip.top + 2, tip.right + 1, tip.bottom + 2), OCG_R_CONTROL, OCG_COL_RAIL);
    ocg_draw_fill_round_a(rt, tip, OCG_R_CONTROL, 0x000000, 0.82f);
    ocg_draw_text(rt, name, g_meta, ocg_draw_rf(tip.left + 12, tip.top, tip.right, tip.bottom), 0xFFFFFF);
}

float ocg_draw_btn_width(const char *label) {
    float w = ocg_draw_text_width(label, g_ui) + 34;
    return w < 88 ? 88 : w;      /* a floor, so "OK" is not a tiny target */
}

int ocg_draw_text_lines(const char *s, ocg_fmtw *fmt, float w) {
    if (!s || !s[0] || !fmt || !fmt->f || w <= 0) return 0;
    st_layout *l = st_layout_create(g_st, fmt->f, s, strlen(s), w, 4000.0f, fmt->align);
    if (!l) return 0;
    st_metrics m;
    st_layout_metrics(l, &m);
    st_layout_destroy(l);
    return m.lines;
}

void ocg_draw_mem_button(ocg_gfx *rt, ocg_rectf b, const char *label, int danger, int dimmed) {
    int hot = !dimmed && ocg_draw_in_rect(b, g_mouse_x, g_mouse_y);
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_SIDEBAR);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, dimmed ? OCG_COL_BORDER : danger ? OCG_COL_DANGER : OCG_COL_BORDER, 1.0f);
    g_meta->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, g_meta, b, dimmed ? OCG_COL_FAINT : danger ? OCG_COL_DANGER : OCG_COL_TEXT);
    g_meta->align = ST_ALIGN_LEFT;
}

void ocg_draw_mem_head_button(ocg_gfx *rt, ocg_rectf b, int icon) {
    int hot = ocg_draw_in_rect(b, g_mouse_x, g_mouse_y);
    if (hot) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
    float ic = OCG_UIS(14), cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2;
    ocg_draw_lucide(rt, icon, ocg_draw_rf(cx - ic / 2, cy - ic / 2, cx + ic / 2, cy + ic / 2),
                hot ? OCG_COL_TEXT : OCG_COL_MUTED);
}

float ocg_draw_agent_tag(ocg_gfx *rt, float x, ocg_rectf line) {
    static const char T[] = "Agent";
    float tw = ocg_draw_text_width(T, g_meta) + OCG_UIS(10), h = OCG_UIS(16), cy = (line.top + line.bottom) / 2;
    if (x + tw > line.right) return 0;
    ocg_rectf r = ocg_draw_rf(x, cy - h / 2, x + tw, cy + h / 2);
    ocg_draw_fill_round(rt, r, OCG_R_PILL, OCG_COL_HOVER);
    ocg_draw_stroke_round(rt, r, OCG_R_PILL, OCG_COL_BORDER, 1.0f);
    g_meta->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, T, g_meta, r, OCG_COL_MUTED);
    g_meta->align = ST_ALIGN_LEFT;
    return tw + OCG_UIS(6);
}

int ocg_draw_file_kind(const char *mime) {
    if (ocg_draw_mime_is_image(mime)) return OCG_FF_IMAGES;
    if (!mime) return OCG_FF_OTHER;
    if (!strncmp(mime, "video/", 6)) return OCG_FF_VIDEO;     /* video messages among them (REQ-165) */
    if (!strncmp(mime, "text/", 5) || strstr(mime, "pdf") || strstr(mime, "word") ||
        strstr(mime, "sheet") || strstr(mime, "presentation") || strstr(mime, "document"))
        return OCG_FF_DOCS;
    return OCG_FF_OTHER;
}

void ocg_draw_file_badge_named(ocg_gfx *rt, const char *filename, const char *mime, uint8_t media_kind,
                             int reclaimed, ocg_rectf r) {
    const char *ext = strrchr(filename, '.');
    char tag[6] = "FILE";
    uint32_t col = 0x5B6270;                       /* generic */
    if (media_kind == OCW_MEDIA_VIDEO_MESSAGE ||
        strncmp(mime, "video/", 6) == 0)             { col = 0xE0701A; snprintf(tag, sizeof tag, "VID"); }
    else if (media_kind == OCW_MEDIA_AUDIO_CLIP ||
             strncmp(mime, "audio/", 6) == 0)        { col = 0x0E9F8E; snprintf(tag, sizeof tag, "AUD"); }   /* audio clips (REQ-273) */
    else if (ocg_draw_mime_is_image(mime))                   { col = 0x8B5CF6; snprintf(tag, sizeof tag, "IMG"); }
    else if (ext && !SDL_strcasecmp(ext, ".pdf"))       { col = 0xD64545; snprintf(tag, sizeof tag, "PDF"); }
    else if (ext && (!SDL_strcasecmp(ext, ".doc") || !SDL_strcasecmp(ext, ".docx")))
                                                    { col = 0x2B5CE6; snprintf(tag, sizeof tag, "DOC"); }
    else if (ext && (!SDL_strcasecmp(ext, ".xls") || !SDL_strcasecmp(ext, ".xlsx") || !SDL_strcasecmp(ext, ".csv")))
                                                    { col = 0x1E8E4E; snprintf(tag, sizeof tag, "XLS"); }
    else if (ext && (!SDL_strcasecmp(ext, ".zip") || !SDL_strcasecmp(ext, ".gz") || !SDL_strcasecmp(ext, ".7z")))
                                                    { col = 0xB2802E; snprintf(tag, sizeof tag, "ZIP"); }
    else if (ext && !SDL_strcasecmp(ext, ".txt"))       { col = 0x4B7A9B; snprintf(tag, sizeof tag, "TXT"); }
    if (reclaimed) col = OCG_COL_FAINT;
    ocg_draw_fill_round(rt, r, OCG_R_CONTROL, col);
    g_meta->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, tag, g_meta, ocg_draw_rf(r.left, r.top + 2, r.right, r.bottom), 0xFFFFFF);
    g_meta->align = ST_ALIGN_LEFT;
}

void ocg_draw_file_badge(ocg_gfx *rt, const oca_file_view *f, ocg_rectf r) {
    ocg_draw_file_badge_named(rt, f->filename, f->mime, f->media_kind, f->reclaimed, r);
}

ocg_rectf ocg_draw_chip(ocg_gfx *rt, float x, float y, const char *label,
                        int on, uint32_t on_col) {
    ocg_rectf b = ocg_draw_rf(x, y, x + ocg_draw_text_width(label, g_meta) + 22, y + 24);
    int hover = !on && ocg_draw_in_rect(b, g_mouse_x, g_mouse_y);
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, on ? on_col : hover ? OCG_COL_HOVER : OCG_COL_INPUT);
    if (!on) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    g_meta->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, g_meta, b,
              on ? OCG_COL_ON_ACCENT : hover ? OCG_COL_TEXT : OCG_COL_MUTED);
    g_meta->align = ST_ALIGN_LEFT;
    return b;
}

float ocg_draw_drop_w(const char *label) {
    char txt[64];
    snprintf(txt, sizeof txt, "%s \xE2\x96\xBE", label);
    return ocg_draw_text_width(txt, g_meta) + 22;
}

ocg_rectf ocg_draw_drop_btn(ocg_gfx *rt, float right, float y, const char *label,
                            int active) {
    char txt[64];
    snprintf(txt, sizeof txt, "%s \xE2\x96\xBE", label);
    ocg_rectf b = ocg_draw_rf(right - (ocg_draw_text_width(txt, g_meta) + 22), y, right, y + 24);
    int hover = ocg_draw_in_rect(b, g_mouse_x, g_mouse_y);
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hover ? OCG_COL_HOVER : OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, active ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
    g_meta->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, txt, g_meta, b,
              (active || hover) ? OCG_COL_TEXT : OCG_COL_MUTED);
    g_meta->align = ST_ALIGN_LEFT;
    return b;
}

void ocg_draw_avatar_want(uint64_t aid) {
    if (!aid || g_thumb_pending || !ocg_ui_client()) return;
    if (ocg_draw_thumb_get(NULL, aid, NULL, NULL) || ocg_draw_thumb_failed(aid)) return;
    /* Previewing sends nothing (CLIENT.md): it stays a placeholder, and the draw
     * after the preview closes asks. */
    if (g_preview) return;
    g_thumb_pending = aid;
    g_thumb_deadline = ocg_ui_now_ms() + 8000;
    oca_client_fetch_attachment(ocg_ui_client(), aid);
}

/* Per-user avatar tints, shared by the transcript and the sidebar's DM rows so
 * one person is the same colour everywhere.
 *
 * The tile colour for a user's initial. Derived from the id, so one person is one
 * colour everywhere they appear — it is an identity cue, not decoration.
 *
 * This was a `tint` PARAMETER until 2026-07-31, which meant every caller
 * chose, and one of them chose differently: the rail's "You" avatar passed the
 * theme's accent while the transcript, sidebar and profile pane all passed
 * AVPAL[uid % 6], so the signed-in user was one colour in the rail and another
 * everywhere else. Invisible to anyone with a photo, since the photo path returns
 * before the tile is drawn — and wrong for everybody else, which is the default
 * state. A value that must agree across call sites should not be an argument. */
static uint32_t avatar_tint(uint64_t uid) {
    return g_avpal[uid % (sizeof g_avpal / sizeof g_avpal[0])];
}

void ocg_draw_user_avatar(ocg_gfx *rt, const oca_model *m, uint64_t uid,
                             const char *name, ocg_rectf box, ocg_fmtw *fmt) {
    uint32_t tint = avatar_tint(uid);
    uint64_t aid = ocg_draw_avatar_of(m, uid);
    float radius = ocg_draw_avatar_corner(box);
    /* The workspace's own sender: the workspace's mark, not a person's face. */
    if (oca_model_is_workspace_sender(m, uid)) {
        ocg_draw_fill_round(rt, box, radius, OCG_COL_ACCENT);
        float in = (box.right - box.left) * 0.22f;
        ocg_draw_lucide(rt, OCP_ICON_HOME, ocg_draw_rf(box.left + in, box.top + in, box.right - in, box.bottom - in), OCG_COL_ON_ACCENT);
        return;
    }
    /* Removed from the workspace (REQ-033): shown disabled, a plain grey tile
     * with the initial in place of the photo and the colour. */
    if (oca_model_user_disabled(m, uid)) {
        ocg_draw_fill_round(rt, box, radius, OCG_COL_INPUT);
        const char *dn = (name && name[0]) ? name : "user";
        char di[2] = { (char)(dn[0] >= 'a' && dn[0] <= 'z' ? dn[0] - 32 : dn[0]), 0 };
        int was = fmt->align;
        fmt->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, di, fmt, box, OCG_COL_MUTED);
        fmt->align = was;
        return;
    }
    if (aid) {
        if (ocg_draw_avatar_image(rt, aid, box, radius, 1)) return;
        ocg_draw_avatar_want(aid);        /* not here yet: fall through to the initial */
    }
    ocg_draw_fill_round(rt, box, radius, tint);
    const char *nm = (name && name[0]) ? name : "user";
    char ini[2] = { (char)(nm[0] >= 'a' && nm[0] <= 'z' ? nm[0] - 32 : nm[0]), 0 };
    int prev = fmt->align;
    fmt->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, ini, fmt, box, 0xFFFFFF);
    fmt->align = prev;
}

void ocg_draw_group_avatar(ocg_gfx *rt, const oca_model *m,
                              const oca_channel *c, ocg_rectf box) {
    (void)m;
    ocg_draw_fill_round(rt, box, ocg_draw_avatar_corner(box), OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, box, ocg_draw_avatar_corner(box), OCG_COL_BORDER, 1.0f);
    char cnt[8];
    snprintf(cnt, sizeof cnt, "%u", (unsigned)c->n_peers);
    g_micro->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, cnt, g_micro, ocg_draw_rf(box.left, box.top + 6, box.right, box.bottom), OCG_COL_MUTED);
    /* Back to CENTER, which is how micro was created. Restoring LEADING here
     * left every later micro draw left-aligned — most visibly the rail labels,
     * which centre themselves in a full-width rect and so drifted off the rail
     * the moment a group DM was on screen. */
    g_micro->align = ST_ALIGN_CENTER;
}

void ocg_draw_sidebar_surface(ocg_gfx *rt, float h) {
    ocg_draw_fill(rt, ocg_draw_rf(OCG_RAIL_W, 0, OCG_RAIL_W + OCG_SIDEBAR_W, h), OCG_COL_SIDEBAR);
    ocg_draw_fill(rt, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W - 1, 0, OCG_RAIL_W + OCG_SIDEBAR_W, h), OCG_COL_BORDER);
}

int ocg_draw_mime_is_image(const char *mime) {
    return mime && (strcmp(mime, "image/png") == 0 || strcmp(mime, "image/jpeg") == 0 ||
                    strcmp(mime, "image/gif") == 0 || strcmp(mime, "image/bmp") == 0 ||
                    strcmp(mime, "image/webp") == 0);
}

int ocg_draw_mime_is_pdf(const char *mime) { return mime && SDL_strcasecmp(mime, "application/pdf") == 0; }

void ocg_draw_thumb_missed(uint64_t key) {
    if (!ocg_draw_thumb_failed(key) && g_n_thumb_missing < OCG_THUMB_CACHE) g_thumb_missing[g_n_thumb_missing++] = key;
    if (g_thumb_pending == key) g_thumb_pending = 0;
}

int ocg_draw_mime_previewed(const char *mime) {
    return mime && (strcmp(mime, "image/png") == 0 || strcmp(mime, "image/jpeg") == 0 ||
                    strcmp(mime, "image/webp") == 0);
}

uint64_t ocg_draw_img_key(uint64_t id, const char *mime, uint8_t rung) {
    return ocg_draw_mime_previewed(mime) || ocg_draw_mime_is_pdf(mime) ? OCG_IMG_KEY(id, rung) : id;
}

void ocg_draw_img_fetch(uint64_t id, const char *mime, uint8_t rung) {
    if (ocg_draw_mime_is_pdf(mime)) oca_client_fetch_pdf(ocg_ui_client(), id);
    else if (ocg_draw_mime_previewed(mime)) oca_client_fetch_image(ocg_ui_client(), id, rung);
    else oca_client_fetch_attachment(ocg_ui_client(), id);
}

ocg_gfx_tex *ocg_draw_thumb_get(ocg_gfx *rt, uint64_t id, unsigned *w, unsigned *h) {
    (void)rt;
    for (int i = 0; i < g_n_thumbs; i++) {
        if (g_thumbs[i].id != id) continue;
        if (w) *w = g_thumbs[i].w;
        if (h) *h = g_thumbs[i].h;
        /* Device reset dropped the texture: re-upload from the kept pixels. */
        if (!g_thumbs[i].tex && g_thumbs[i].px)
            g_thumbs[i].tex = ocg_gfx_tex_create_text(g_gfx, g_thumbs[i].px,
                                                  (int)g_thumbs[i].stride,
                                                  (int)g_thumbs[i].w,
                                                  (int)g_thumbs[i].h);
        return g_thumbs[i].tex;
    }
    return NULL;
}

int ocg_draw_thumb_failed(uint64_t id) {
    for (int i = 0; i < g_n_thumb_missing; i++) if (g_thumb_missing[i] == id) return 1;
    return 0;
}

void ocg_draw_thumbs_drop(void) {
    for (int i = 0; i < g_n_thumbs; i++) {
        if (g_thumbs[i].tex) ocg_gfx_tex_destroy(g_thumbs[i].tex);
        free(g_thumbs[i].px);
        g_thumbs[i].px = NULL;
    }
    g_n_thumbs = 0;
}

uint64_t ocg_draw_avatar_of(const oca_model *m, uint64_t uid) {
    if (!m || !uid) return 0;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == uid) return m->users[i].avatar_id;
    return 0;
}

int ocg_draw_avatar_image(ocg_gfx *rt, uint64_t aid, ocg_rectf box,
                             float radius, int square) {
    unsigned iw = 0, ih = 0;
    ocg_gfx_tex *bmp = aid ? ocg_draw_thumb_get(rt, aid, &iw, &ih) : NULL;
    if (!bmp || !iw || !ih) return 0;
    float bw = box.right - box.left, bh = box.bottom - box.top;
    /* Cover-fit: the SHAPE is the box (a disc, or a rounded square) drawn
     * exactly; the image is sampled as if it filled the enlarged, centered
     * rect, so a non-square photo is cropped rather than squashed — the same
     * geometry the old bitmap-brush transform produced. */
    float scale = (iw * bh > ih * bw) ? (bh / (float)ih) : (bw / (float)iw);
    float dw = iw * scale, dh = ih * scale;
    ocg_gfx_rect map = { box.left + (bw - dw) / 2, box.top + (bh - dh) / 2, dw, dh };
    ocg_gfx_tex_draw_shaped(rt, bmp, ocg_draw_gr(box), square ? radius : bw / 2.0f, map, 1.0f);
    return 1;
}

/* An sdltext layout for a message body wrapped to `cw`; *wlen (optional) gets
 * the UTF-16 length — the unit hit-test positions are expressed in. */
/* A CUSTOM emoji (REQ-072) is a `:shortcode:`, not a codepoint, so anything that
 * draws "an emoji" has to be able to draw an image instead. Returns 0 when `s` is
 * not a custom shortcode, so callers fall through to their normal glyph path.
 * Defined next to ocg_draw_emoji_fmt because the two are the same decision. */

static int draw_custom_emoji(ocg_gfx *rt, const char *s, ocg_rectf r) {
    char nm[48];
    if (!custom_emoji_id(s, nm, sizeof nm)) return 0;
    const oca_model *m = ocg_ui_model();
    uint64_t aid = m ? oca_model_custom_emoji(m, nm) : 0;
    if (!aid) return 0;
    /* Square, inset a little, so it sits like a glyph rather than filling the cell. */
    float side = (r.right - r.left) < (r.bottom - r.top) ? (r.right - r.left) : (r.bottom - r.top);
    side -= 4; if (side < 8) side = 8;
    float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    ocg_rectf box = ocg_draw_rf(cx - side / 2, cy - side / 2, cx + side / 2, cy + side / 2);
    if (ocg_draw_avatar_image(rt, aid, box, 3.0f, 1)) return 1;
    ocg_draw_avatar_want(aid);
    ocg_draw_text(rt, ":\u2026:", g_meta, r, OCG_COL_FAINT);
    return 1;
}

void ocg_draw_ovl_use(int kind) {
    if (g_ovl_kind != kind) { g_ovl_kind = kind; g_ovl_scroll = 0; }
}

float ocg_draw_ovl_begin(ocg_gfx *rt, ocg_rectf body, float content_h) {
    float visible = body.bottom - body.top;
    g_ovl_max = content_h > visible ? content_h - visible : 0;
    if (g_ovl_scroll > g_ovl_max) g_ovl_scroll = g_ovl_max;
    if (g_ovl_scroll < 0) g_ovl_scroll = 0;
    ocg_gfx_clip_push(rt, ocg_draw_gr(body));
    return body.top + 6 - g_ovl_scroll;
}

void ocg_draw_ovl_end(ocg_gfx *rt, ocg_rectf body) {
    if (g_ovl_max > 0.5f) {
        float visible = body.bottom - body.top;
        float track = visible - 8, thumb = visible / (visible + g_ovl_max) * track;
        if (thumb < 30) thumb = 30;
        float top = body.top + 4 + (g_ovl_scroll / g_ovl_max) * (track - thumb);
        ocg_draw_fill_round(rt, ocg_draw_rf(body.right - 10, top, body.right - 4, top + thumb), OCG_R_PILL, OCG_COL_FAINT);
    }
    ocg_gfx_clip_pop(rt);
}

ocg_rectf ocg_draw_pane_header(ocg_gfx *rt, ocg_rectf reg, const char *title) {
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top, reg.right, reg.top + 34), OCG_COL_HEADER);
    ocg_draw_text(rt, title, g_title, ocg_draw_rf(reg.left + 20, reg.top, reg.right - 60, reg.top + 34), OCG_COL_TEXT);

    g_pane_close = ocg_draw_rf(reg.right - 42, reg.top + 5, reg.right - 18, reg.top + 29);
    int hot = ocg_draw_in_rect(g_pane_close, g_mouse_x, g_mouse_y);
    if (hot) ocg_draw_fill_round(rt, g_pane_close, OCG_R_CONTROL, OCG_COL_HOVER);
    g_ui->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "\u2715", g_ui, g_pane_close, hot ? OCG_COL_TEXT : OCG_COL_MUTED);
    g_ui->align = ST_ALIGN_LEFT;

    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top + 33, reg.right, reg.top + 34), OCG_COL_BORDER);
    return ocg_draw_rf(reg.left, reg.top + 34, reg.right, reg.bottom);
}

ocg_rectf ocg_draw_text_rect(float l, float t, float r, const char *s, ocg_fmtw *fmt, float min_h) {
    float h = ocg_draw_text_height(s, fmt, r - l);
    if (h < min_h) h = min_h;
    return ocg_draw_rf(l, t, r, t + h);
}

void ocg_draw_overlay_empty(ocg_gfx *rt, ocg_rectf body, const char *text) {
    g_ui->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, text, g_ui, body, OCG_COL_MUTED);
    g_ui->align = ST_ALIGN_LEFT;
}

/* This component's state, as the other components reach it. */
ocg_fmtw *ocg_draw_display(void) { return g_display; }
ocg_fmtw *ocg_draw_title(void) { return g_title; }
ocg_fmtw *ocg_draw_body(void) { return g_body; }
ocg_fmtw *ocg_draw_ui(void) { return g_ui; }
ocg_fmtw *ocg_draw_ui_b(void) { return g_ui_b; }
ocg_fmtw *ocg_draw_meta(void) { return g_meta; }
ocg_fmtw *ocg_draw_meta_w(void) { return g_meta_w; }
ocg_fmtw *ocg_draw_meta_r(void) { return g_meta_r; }
ocg_fmtw *ocg_draw_avatar(void) { return g_avatar; }
ocg_fmtw *ocg_draw_micro(void) { return g_micro; }
ocg_fmtw *ocg_draw_meta_i(void) { return g_meta_i; }
ocg_fmtw *ocg_draw_ui_w(void) { return g_ui_w; }
ocg_fmtw *ocg_draw_fmt_bold(void) { return g_fmt_bold; }
ocg_fmtw *ocg_draw_fmt_ital(void) { return g_fmt_ital; }
ocg_fmtw *ocg_draw_fmt_quote(void) { return g_fmt_quote; }
ocg_fmtw *ocg_draw_code(void) { return g_code; }
ocg_fmtw *ocg_draw_code_w(void) { return g_code_w; }
ocg_fmtw *ocg_draw_emoji_s(void) { return g_emoji_s; }
/* Formats for formulas, by size and slant: a few sizes a page of them needs,
 * kept until the fonts are built again. */
enum { MATHF_MAX = 24 };
static struct { float size; int italic; ocg_fmtw *f; unsigned stamp; } g_mathf[MATHF_MAX];
static unsigned g_mathf_stamp;

static void mathf_release(void) {
    for (int i = 0; i < MATHF_MAX; i++) ocg_draw_fmt_release(&g_mathf[i].f);
    memset(g_mathf, 0, sizeof g_mathf);
}

static ocg_fmtw *mathf(float size, int italic) {
    size = (float)(int)(size * 4.0f + 0.5f) / 4.0f;
    int slot = 0;
    for (int i = 0; i < MATHF_MAX; i++) {
        if (g_mathf[i].f && g_mathf[i].size == size && g_mathf[i].italic == italic) {
            g_mathf[i].stamp = ++g_mathf_stamp;
            return g_mathf[i].f;
        }
        if (!g_mathf[i].f) slot = i;
        else if (g_mathf[slot].f && g_mathf[i].stamp < g_mathf[slot].stamp) slot = i;
    }
    ocg_draw_fmt_release(&g_mathf[slot].f);
    float lh, bl;
    pin_metrics(size, &lh, &bl);
    g_mathf[slot].f = mk_fmt_s(ui_family(), size, 400, ST_ALIGN_LEFT, OCG_PARA_TOP, 0, italic, lh, bl);
    g_mathf[slot].size = size; g_mathf[slot].italic = italic; g_mathf[slot].stamp = ++g_mathf_stamp;
    return g_mathf[slot].f;
}

float ocg_draw_math_measure(void *user, const char *utf8, float size, int italic) {
    (void)user;
    ocg_fmtw *f = mathf(size, italic);
    return f ? ocg_draw_text_width(utf8, f) : size * 0.5f * (float)strlen(utf8);
}

void ocg_draw_math(ocg_gfx *rt, const void *box, float x, float y, uint32_t rgb) {
    const oct_math_box *b = box;
    for (int i = 0; b && i < b->n; i++) {
        const oct_math_item *it = &b->item[i];
        if (it->kind == OCT_MATH_TEXT) {
            ocg_fmtw *f = mathf(it->size, it->italic);
            if (!f) continue;
            float w = ocg_draw_text_width(it->text, f) + it->size;
            ocg_rectf r = ocg_draw_rf(x + it->x, y + it->y - f->baseline, x + it->x + w, y + it->y - f->baseline + f->line_h);
            txt_blit(rt, txt_get(it->text, f, w, rgb), r, f);
        } else if (it->kind == OCT_MATH_RULE) {
            ocg_draw_fill(rt, ocg_draw_rf(x + it->x, y + it->y, x + it->x + it->w, y + it->y + it->h), rgb);
        } else if (it->kind == OCT_MATH_LINE) {
            ocg_gfx_line(rt, x + it->x, y + it->y, x + it->x + it->w, y + it->y + it->h, it->size, rgb, 1.0f);
        }
    }
}

void ocg_draw_fmts_release(void) {
    mathf_release();
    ocg_draw_fmt_release(&g_display); ocg_draw_fmt_release(&g_title); ocg_draw_fmt_release(&g_body);
    ocg_draw_fmt_release(&g_ui); ocg_draw_fmt_release(&g_ui_b); ocg_draw_fmt_release(&g_meta);
    ocg_draw_fmt_release(&g_meta_w); ocg_draw_fmt_release(&g_meta_r); ocg_draw_fmt_release(&g_avatar);
    ocg_draw_fmt_release(&g_micro); ocg_draw_fmt_release(&g_meta_i); ocg_draw_fmt_release(&g_fmt_bold);
    ocg_draw_fmt_release(&g_fmt_ital); ocg_draw_fmt_release(&g_fmt_quote);
    ocg_draw_fmt_release(&g_emoji); ocg_draw_fmt_release(&g_emoji_s);
}
SDL_Window *ocg_draw_win(void) { return g_win; }
void        ocg_draw_win_set(SDL_Window *win) { g_win = win; }
SDL_Renderer *ocg_draw_ren(void) { return g_ren; }
ocg_gfx *ocg_draw_gfx(void) { return g_gfx; }
st_ctx *ocg_draw_st(void) { return g_st; }
ocg_gfx_tex *ocg_draw_cap_tex(void) { return g_cap_tex; }
void         ocg_draw_cap_tex_set(ocg_gfx_tex *tex) { g_cap_tex = tex; }
int   ocg_draw_cap_w(void) { return g_cap_w; }
int   ocg_draw_cap_h(void) { return g_cap_h; }
float ocg_draw_cap_dx(void) { return g_cap_dx; }
float ocg_draw_cap_dy(void) { return g_cap_dy; }
int   ocg_draw_txt_target(void) { return g_txt_target; }
void  ocg_draw_txt_target_set(int target) { g_txt_target = target; }
ocg_gfx **ocg_draw_gfx_for(void) { return g_gfx_for; }
int   ocg_draw_preview(void) { return g_preview; }
void  ocg_draw_preview_set(int on) { g_preview = on; }
unsigned ocg_draw_txt_gen(void) { return g_txt_gen; }
int   ocg_draw_pref_textsize(void) { return g_pref_textsize; }
void  ocg_draw_pref_textsize_set(int size) { g_pref_textsize = size; }
int   ocg_draw_pref_font(void) { return g_pref_font; }
void  ocg_draw_pref_font_set(int face) { g_pref_font = face; }
const ocg_agtbtns *ocg_draw_agtbtns(void) { return g_agtbtns; }
int   ocg_draw_n_agtbtns(void) { return g_n_agtbtns; }
void  ocg_draw_n_agtbtns_set(int n) { g_n_agtbtns = n; }
ocg_dl *ocg_draw_dl(void) { return g_dl; }
uint64_t *ocg_draw_thumb_missing(void) { return g_thumb_missing; }
int   ocg_draw_n_thumb_missing(void) { return g_n_thumb_missing; }
void  ocg_draw_n_thumb_missing_set(int n) { g_n_thumb_missing = n; }
uint64_t ocg_draw_thumb_pending(void) { return g_thumb_pending; }
void     ocg_draw_thumb_pending_set(uint64_t key) { g_thumb_pending = key; }
uint64_t ocg_draw_thumb_deadline(void) { return g_thumb_deadline; }
void     ocg_draw_thumb_deadline_set(uint64_t at_ms) { g_thumb_deadline = at_ms; }
int   ocg_draw_mouse_x(void) { return g_mouse_x; }
void  ocg_draw_mouse_x_set(int x) { g_mouse_x = x; }
int   ocg_draw_mouse_y(void) { return g_mouse_y; }
void  ocg_draw_mouse_y_set(int y) { g_mouse_y = y; }
float ocg_draw_ovl_scroll(void) { return g_ovl_scroll; }
void  ocg_draw_ovl_scroll_set(float y) { g_ovl_scroll = y; }
float ocg_draw_ovl_max(void) { return g_ovl_max; }
void  ocg_draw_ovl_kind_set(int kind) { g_ovl_kind = kind; }
ocg_rectf ocg_draw_pane_close(void) { return g_pane_close; }
