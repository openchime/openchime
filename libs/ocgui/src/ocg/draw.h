/* Drawing: the primitives over gfx, text and its cache, typefaces, glyphs and
 * custom emoji, icons, avatars and the image cache, chips and tips. */
#ifndef OCG_DRAW_H
#define OCG_DRAW_H

#include "ocg/ui.h"

/* The dot drawn before a coloured channel's name, in the sidebar and header. */
#define OCG_CHAN_DOT  OCG_UIS(8.0f)

/* ---- image previews (ARCH-137) ------------------------------------------------
 * The daemon keeps two smaller copies of an uploaded JPEG, PNG or WebP. An
 * image is asked for at the rung matching the size it is drawn at -- the
 * inline rung in the timeline, the expanded rung in the viewer -- and the core
 * fetches the original in its place where there is none (CLIENT.md, "Image
 * previews"). The cache holds each rung under a key of its own, the rung in
 * the top bits of the attachment id; an avatar, a poster and a GIF stay keyed
 * by the id alone, as the original. */
#define OCG_IMG_KEY(id, rung) ((uint64_t)(id) | ((uint64_t)(rung) << 60))

/* The scene's rectangle vocabulary, kept in left/top/right/bottom because every
 * hit-box and layout computation in this file speaks it; gr() converts at the
 * gfx seam, which speaks origin+size. */
typedef struct { float left, top, right, bottom; } ocg_rectf;

/* A text format as this client uses one: the immutable sdltext format plus the
 * per-draw state DirectWrite formats used to carry mutably (alignment, vertical
 * paragraph alignment, wrapping). Mutating `align` mid-paint is safe now — it
 * changes only the next draw through this wrapper, never a shared kernel
 * object. */
enum { OCG_PARA_TOP = 0, OCG_PARA_MID, OCG_PARA_BOT };

typedef struct ocg_fmtw {
    st_format *f;
    int   align;      /* ST_ALIGN_* */
    int   para;       /* PARA_* — vertical placement inside the draw rect */
    int   wrap;
    float size;
    float line_h;     /* pinned uniform line height; 0 = natural (decorations) */
    float baseline;   /* pinned baseline within the line box; 0 = unpinned */
} ocg_fmtw;

/* WHICH renderer text is being rasterised for. There are two windows now: the
 * shell, and the notification window that has to keep working when the shell is
 * hidden (REQ-138). An SDL texture belongs to the renderer that created it and
 * cannot be drawn by another, so the raster cache is per target and so is this.
 *
 * A single index rather than a struct per target: the cache is the only thing
 * that has to split, and threading a context through every draw call would
 * touch several hundred call sites to say what one variable says. */
enum { OCG_TXT_TARGET_MAIN = 0, OCG_TXT_TARGET_TOAST = 1, OCG_TXT_TARGET_RECBAR = 2, OCG_TXT_TARGET_SHAREBAR = 3, OCG_TXT_TARGET_COUNT };

enum { OCG_THUMB_CACHE = 32 };

enum { OCG_FF_ALL = 0, OCG_FF_IMAGES, OCG_FF_VIDEO, OCG_FF_DOCS, OCG_FF_OTHER, OCG_FF_KINDS };

typedef struct { ocg_rectf r; int kind; uint64_t id; char aid[OCG_ACC_AID_MAX]; char name[96]; } ocg_agtbtns;

/* Downloads in flight, by the attachment id their transfer carries: when the
 * core reports one done, the platform is told the file is there (a browser
 * downloads it only then). */
typedef struct { uint64_t tag; char path[1024]; } ocg_dl;

/* The rendering stack (ARCH-80): an SDL window the platform layer attaches to
 * (oc_plat_window_attach; on Win32 it subclasses the window so WM_GETOBJECT,
 * the tray and the handoff keep their Win32 handling), an SDL renderer drawn
 * through oc_gfx, and an sdltext context on the platform's text backend
 * (oc_plat_text_create: DirectWrite on Windows, the canvas in a browser). There is no render-target-owned state to lose —
 * per-range color is data — so the brush globals are gone. */
SDL_Window *ocg_draw_win(void);
void        ocg_draw_win_set(SDL_Window *win);
SDL_Renderer *ocg_draw_ren(void);
ocg_gfx *ocg_draw_gfx(void);
st_ctx *ocg_draw_st(void);
ocg_gfx_tex *ocg_draw_cap_tex(void);
void         ocg_draw_cap_tex_set(ocg_gfx_tex *tex);
int   ocg_draw_cap_w(void);
int   ocg_draw_cap_h(void);
float ocg_draw_cap_dx(void);
float ocg_draw_cap_dy(void);
int   ocg_draw_txt_target(void);
void  ocg_draw_txt_target_set(int target);
ocg_gfx **ocg_draw_gfx_for(void);                 /* OCG_TXT_TARGET_COUNT of them, by target */
/* Typography (ARCH-97). The platform owns the FAMILY, we own the SCALE, and
 * these names are the scale's tokens — the same six every graphical client
 * declares. They are named for their ROLE, not their size: the previous set
 * (g_hdr, g_small, g_time, g_ava, g_rail) described a measurement or a single
 * call site, and g_small duly grew to 208 uses spanning timestamps, chips,
 * counts, hints and section headers with no way to change one without changing
 * all of them. Sizes live in FONT_TOKENS; see docs/details/CLIENT.md. */
ocg_fmtw *ocg_draw_display(void);
ocg_fmtw *ocg_draw_title(void);
ocg_fmtw *ocg_draw_body(void);
ocg_fmtw *ocg_draw_ui(void);
ocg_fmtw *ocg_draw_ui_b(void);
ocg_fmtw *ocg_draw_meta(void);
ocg_fmtw *ocg_draw_meta_w(void);
ocg_fmtw *ocg_draw_meta_r(void);
ocg_fmtw *ocg_draw_avatar(void);
ocg_fmtw *ocg_draw_micro(void);
ocg_fmtw *ocg_draw_meta_i(void);
ocg_fmtw *ocg_draw_ui_w(void);
/* The formatting toolbar's two letterforms. A "B" that is not bold and
 * an "I" that is not italic would be labels for the thing rather than pictures
 * of it, which is the whole trick these two buttons have always used. */
ocg_fmtw *ocg_draw_fmt_bold(void);
ocg_fmtw *ocg_draw_fmt_ital(void);
ocg_fmtw *ocg_draw_fmt_quote(void);
ocg_fmtw *ocg_draw_code(void);
ocg_fmtw *ocg_draw_code_w(void);
ocg_fmtw *ocg_draw_emoji_s(void);
/* The composer's Preview (Ctrl+Shift+P): the draft drawn as the transcript
 * draws a message, by the same renderer, in place of the field. The ocg_field keeps
 * its text, caret and selection underneath, and takes no edits until Edit;
 * nothing is sent until Send. The conversation's composer only, and only while
 * the conversation it was opened in is the one shown. */
int   ocg_draw_preview(void);
void  ocg_draw_preview_set(int on);
unsigned ocg_draw_txt_gen(void);
/* ARCH-97 keeps two multipliers apart, and this is where one of them lives: the
 * user's TEXT SIZE (a preference, follows the account). DPI is the other and
 * belongs to the display. g_text_scale is the text size's multiplier — the one
 * number the font table multiplies by. There is no per-window zoom. */
int   ocg_draw_pref_textsize(void);
void  ocg_draw_pref_textsize_set(int size);
/* The interface font (ARCH-97): a choice from a short fixed list of families
 * the system ships, Default being the platform's own. Follows the account like
 * text size, and is its own preview like text size. */
int   ocg_draw_pref_font(void);
void  ocg_draw_pref_font_set(int face);
const ocg_agtbtns *ocg_draw_agtbtns(void);        /* ocg_draw_n_agtbtns() of them */
int   ocg_draw_n_agtbtns(void);
void  ocg_draw_n_agtbtns_set(int n);
ocg_dl *ocg_draw_dl(void);                        /* 8 of them */
uint64_t *ocg_draw_thumb_missing(void);            /* OCG_THUMB_CACHE of them, ocg_draw_n_thumb_missing() set */
int   ocg_draw_n_thumb_missing(void);
void  ocg_draw_n_thumb_missing_set(int n);
uint64_t ocg_draw_thumb_pending(void);
void     ocg_draw_thumb_pending_set(uint64_t key);
uint64_t ocg_draw_thumb_deadline(void);
void     ocg_draw_thumb_deadline_set(uint64_t at_ms);
/* The pointer, in DIPs, updated from on_mouse_move. The file tracked a dozen
 * derived hover states (g_nav_hover, g_hover_mid, …) but never the position
 * itself, so shared chrome — the modal frame's buttons — had nothing to ask. */
int   ocg_draw_mouse_x(void);
void  ocg_draw_mouse_x_set(int x);
int   ocg_draw_mouse_y(void);
void  ocg_draw_mouse_y_set(int y);
/* ---- shared overlay scrolling ---------------------------------------------
 * Every list overlay used to stop drawing at the pane bottom, so anything past
 * the fold was unreachable. One scroll offset serves them all: only one overlay
 * is ever open, and switching overlays resets it. */
float ocg_draw_ovl_scroll(void);
void  ocg_draw_ovl_scroll_set(float y);
/* ---- shared overlay scrolling ---------------------------------------------
 * Every list overlay used to stop drawing at the pane bottom, so anything past
 * the fold was unreachable. One scroll offset serves them all: only one overlay
 * is ever open, and switching overlays resets it. */
float ocg_draw_ovl_max(void);
void  ocg_draw_ovl_kind_set(int kind);
/* A PANE title bar — Thread, Search, Pins, Storage, Audit, Webhooks, the DM picker.
 *
 * These are not modals. They fill the middle column, the rest of the app stays live
 * beside them, and they used to wear modal furniture anyway: a right-aligned
 * "Esc to close" caption in place of a control. A caption is not a close button. It
 * told you a keystroke and then made you find it, while the obvious target — the ✕
 * every other window in the OS puts there — did not exist. Esc still works and is
 * listed in the shortcut sheet, where a keyboard fact belongs.
 *
 * The hit-box is a single global because at most one pane header is on screen: they
 * all occupy the same column. */
ocg_rectf ocg_draw_pane_close(void);

ocg_gfx_rect ocg_draw_gr(ocg_rectf r);
/* A presence dot with a ring in whatever surface it sits on. The ring is what
 * makes it legible against ANY avatar colour rather than just the ones we
 * happened to pick — a tint close to the status colour would otherwise swallow
 * it again the moment the palette changed. */
/* Connection state as a dot: filled when live, hollow when not.
 *
 * This started as THREE states — live / reconnecting / down — which sounded
 * better than it rendered. Measured against a killed daemon, the dot flickered:
 * the model reports a scheduled retry most of the time but nothing at all during
 * each dial attempt, so a "reconnecting" tint blinked to "down" every few
 * seconds. A 9px dot that blinks reads as broken, and the distinction was never
 * worth much anyway — the client retries forever, so "down" and "reconnecting"
 * are the same situation seen at different instants.
 *
 * The hollow ring is drawn in the ACCENT rather than a dead grey because it is
 * the honest reading: we are always trying. The detail — why, and how long until
 * the next attempt — belongs to the connection banner, which has room
 * for words and a Retry button.
 *
 * A widget rather than an inline blob because the rail's per-workspace avatars
 * want exactly this once N workspaces are held at once (REQ-012-015). */
void ocg_draw_conn_dot(ocg_gfx *rt, float cx, float cy, float r, int live);
/* `dnd` is do-not-disturb (REQ-122/278) and is deliberately NOT a third presence
 * value: somebody can be online and paused, so it is drawn as a crescent carved
 * out of the same dot rather than as a colour that would have to replace one.
 * Slack shows a moon for exactly this reason.
 *
 * WHICH shape is ocg_presence_mark()'s (theme.c), not this function's: presence
 * is never told by colour alone (REQ-122), so each state is a shape and the
 * colour repeats it. This draws whatever mark it is handed and does no presence
 * branching of its own, so no caller can show a state the test has not seen. */
void ocg_draw_presence_dot_dnd(ocg_gfx *rt, float cx, float cy, float r,
                                  uint8_t presence, uint32_t surface, int dnd,
                                  float ring);
/* ONE presence marker on an avatar, sized and seated BY THE TILE.
 *
 * Every call site used to pass its own centre and its own radius, and the
 * radius was 4.5 at all of them -- tuned for the 18 DIP tile in the sidebar and
 * then repeated onto tiles twice that size. The results disagreed in both
 * directions at once: on the 18px tile a marker better than a third of its
 * width collided with the initial underneath (and offline, a hollow ring, put a
 * grey donut through the glyph), while on the 40px menu avatar the same marker
 * at the same fixed inset floated clear OFF the disc entirely, because a
 * constant inset from a bounding box is not a point on a circle.
 *
 * So no call site passes geometry any more. Everything here derives from the
 * tile:
 *
 *   SIZE is a fraction of the tile, with the ring scaled too. A ring that stays
 *   2 DIP wide while the dot shrinks is most of a small marker.
 *
 *   THE SEAT is the rim at 45 degrees -- the point where the bottom-right
 *   diagonal crosses the tile's edge -- so the marker straddles the boundary
 *   and overlaps the picture by its own radius rather than being pushed into
 *   the middle of it. For a rounded square the corner arc is where that
 *   diagonal crosses, which is the same construction with the radius of the
 *   corner rather than of the tile.
 *
 * The structural part is that `tile` is the only geometry in the signature. A
 * call site cannot pass an inset, so no call site can get one wrong, and a new
 * avatar size is right on the day it is added rather than on the day somebody
 * notices. */
/* The one avatar shape: a rounded square, as the reference product draws every
 * person, with the corner a fixed fraction of the tile so an 18 DIP row avatar
 * and a 128 DIP profile photo read as the same shape. Every person tile and the
 * presence seat on it derive from this; no call site chooses a shape. */
float ocg_draw_avatar_corner(ocg_rectf tile);
void ocg_draw_avatar_presence(ocg_gfx *rt, ocg_rectf tile,
                                 uint8_t presence, uint32_t surface, int dnd);
/* Both axes, always. Declared up here because the modal frame hit-tests during
 * paint; it used to live beside the click router, which is why the frame could not
 * see it. */
int ocg_draw_in_rect(ocg_rectf r, int x, int y);
ocg_rectf ocg_draw_rf(float l, float t, float r, float b);
void ocg_draw_fill(ocg_gfx *rt, ocg_rectf r, uint32_t rgb);
void ocg_draw_fill_round(ocg_gfx *rt, ocg_rectf r, float rad, uint32_t rgb);
/* Rounded fill with alpha — for translucent overlays (Slack-style selection). */
void ocg_draw_fill_round_a(ocg_gfx *rt, ocg_rectf r, float rad, uint32_t rgb, float a);
void ocg_draw_fill_rect_a(ocg_gfx *rt, ocg_rectf r, uint32_t rgb, float a);
void ocg_draw_stroke_round(ocg_gfx *rt, ocg_rectf r, float rad,
                         uint32_t rgb, float w);
void ocg_draw_txt_drop_all(void);
/* One target's rasters, destroyed: its renderer is about to go, and a texture
 * of a dead renderer must not be drawn or destroyed later. */
void ocg_draw_txt_drop_target(int target);
/* The rect in which `of` must be drawn (MID) so its pinned baseline lands on
 * the baseline `af` gets when MID-seated in `anchor` — how a timestamp sits on
 * its author's baseline, a chevron on the workspace name's, a status on the
 * member's. Replaces the hand +1/+2 nudges that were right for one font
 * version and wrong for the next. Both formats must be pinned. */
ocg_rectf ocg_draw_baseline_align(ocg_rectf anchor, const ocg_fmtw *af, const ocg_fmtw *of,
                            float l, float r);
/* Width of `s` in `fmt`, for placing something immediately after it. */
float ocg_draw_text_width(const char *s, ocg_fmtw *fmt);
/* How tall `s` is once wrapped into `w` — the same question ocg_draw_text_width answers
 * for the other axis, and the one a header has to ask before it decides how much
 * room to leave. Without it a caller can only assume one line, which is what cut
 * every modal subtitle to "…" the moment the card was narrower than the sentence. */
float ocg_draw_text_height(const char *s, ocg_fmtw *fmt, float w);
/* Colour emoji render through the same engine — the sdltext backend
 * (DirectWrite on Windows) rasters colour glyph layers when the layout asks for them. */
void ocg_draw_emoji_fmt(ocg_gfx *rt, const char *s, ocg_rectf r, ocg_fmtw *fmt);
void ocg_draw_emoji_glyph(ocg_gfx *rt, const char *s, ocg_rectf r);
void ocg_draw_text(ocg_gfx *rt, const char *s, ocg_fmtw *fmt,
                      ocg_rectf r, uint32_t rgb);

/* What a frame drew for reading (ARCH-99, REQ-269): every text the two calls
 * above drew, with its rect and the layer it was drawn on, so the
 * accessibility tree can carry the words on screen that no item of its own
 * names -- a heading, a label, a note, an inline error (access.c). Emptied
 * when a frame begins (ocg_draw_drawn_reset); a dialog or a menu drawn over
 * the rest raises the layer first (ocg_draw_layer_up), so what it covers can
 * be told from what is on top. */
enum { OCG_DRAWN_MAX = 1200, OCG_DRAWN_TEXT = 320 };
typedef struct { char text[OCG_DRAWN_TEXT]; ocg_rectf r; int layer; } ocg_draw_drawn;
void ocg_draw_drawn_reset(void);
void ocg_draw_layer_up(void);
int  ocg_draw_layer(void);
int  ocg_draw_drawn_n(void);
const ocg_draw_drawn *ocg_draw_drawn_at(int i);
/* Text drawn by a layout of the caller's own, recorded for reading as the two calls above record theirs. */
void ocg_draw_drawn_add(const char *s, ocg_rectf r);
/* A control a painter drew with no item of its own in the tree: published by
 * `aid`, named `name` (access.c), and pressed by id at its centre. */
void ocg_draw_control(const char *aid, const char *name, ocg_rectf r);
int  ocg_draw_controls_n(void);
const ocg_draw_drawn *ocg_draw_control_at(int i, const char **aid);
/* Like ocg_draw_text, but tints every occurrence of a whitespace-separated term from
 * `terms`. Matching is case-insensitive and substring-based, which is
 * what the daemon's LIKE-based search does — highlighting on a stricter rule
 * than the search itself would leave hits visibly unmarked. The tint is a fill
 * BEHIND the cached raster, placed by the layout's own range rects. */
void ocg_draw_text_hl(ocg_gfx *rt, const char *s, ocg_fmtw *fmt,
                         ocg_rectf r, uint32_t rgb, const char *terms);
/* Draw a Lucide icon stroked (2px, round caps) fitted + centered in `box`. */
void ocg_draw_lucide(ocg_gfx *rt, int id, ocg_rectf box, uint32_t rgb);
float ocg_draw_textsize_mult(void);
void ocg_draw_fmt_release(ocg_fmtw **f);
void ocg_draw_fmts_release(void);                  /* every text format, at exit */

/* Formulas (MARKDOWN.md §1f): how wide a piece of one is set in the message
 * font at `size` (oct_math_layout's measure), and the laid-out formula drawn
 * with its left edge at x and its baseline at y. Like a message body, its
 * pieces are not words on screen for the accessibility tree: the message is
 * read from its text, a formula as "formula". */
float ocg_draw_math_measure(void *user, const char *utf8, float size, int italic);
void  ocg_draw_math(ocg_gfx *rt, const void *box, float x, float y, uint32_t rgb);
/* Build (or rebuild) every text format. Safe to call again: releases first, so a
 * text-size change is one call plus a relayout. */
void ocg_draw_fonts_build(void);
/* The emoji formats, rebuilt on every scale change like the rest.
 * Named explicitly, because falling back from "Segoe UI" reaches the monochrome
 * Segoe UI Symbol glyphs first — the picker rendered as outlines. */
void ocg_draw_emoji_fonts_build(void);
/* Bring up the rendering stack against the SDL window: renderer, gfx, the
 * sdltext context (the platform's backend via ocg_plat_text_create, sink in
 * capture mode), formats. */
int ocg_draw_gfx_stack_init(void);
/* ONE chip, everywhere. Accent when on; a hover fill when the pointer rests
 * on it — the scene repaints every tick, so paint-time hover costs nothing and
 * no site needs a tracker; label centred in the FULL rect (the per-site +4
 * top insets seated every chip label low once the metrics were pinned). */
void ocg_draw_chip_r(ocg_gfx *rt, ocg_rectf b, const char *label, int on);
void ocg_draw_agtbtn(ocg_gfx *rt, ocg_rectf r, const char *label, int danger, int kind, uint64_t id,
                   const char *aid, const char *name);
/* A person's channel colour, as a dot before the name (sidebar and header). */
void ocg_draw_chan_dot(ocg_gfx *rt, float x, float cy, uint8_t color);
/* Decode `len` bytes through the platform (ocg_plat_image_decode) and cache the
 * pixels + texture under `id`, from memory rather than via a file on disk. */
void ocg_draw_thumb_decode(uint64_t id, const uint8_t *data, size_t len);
void ocg_draw_download_attachment(ocg_window *hwnd, const oca_attachment *a);
/* A tooltip above `b`: its name, and its key in a quieter colour. Drawn in the
 * floating style the image hover-toolbar established — dark panel, light text,
 * theme-agnostic — above the button so it never covers what it names, clamped
 * inside [lim0, lim1] so a button flush to the window edge keeps its tip on
 * screen. */
void ocg_draw_tip(ocg_gfx *rt, ocg_rectf b, const char *name, const char *chord, float lim0, float lim1);
/* ocg_draw_tip's twin for a button at the top of the window: the tip hangs below
 * it, clamped to the window's width. */
void ocg_draw_tip_below(ocg_gfx *rt, ocg_rectf b, const char *name, float lim0, float lim1);
float ocg_draw_btn_width(const char *label);
/* How many lines `s` takes wrapped into `w` -- ocg_draw_text_height's count. */
int ocg_draw_text_lines(const char *s, ocg_fmtw *fmt, float w);
/* A small button in the members pane: Add group, Remove group, and a row's
 * Remove. Dimmed is drawn but does nothing of its own -- the click says why. */
void ocg_draw_mem_button(ocg_gfx *rt, ocg_rectf b, const char *label, int danger, int dimmed);
/* An icon-only button in the pane's heading row, hovered as the header's are. */
void ocg_draw_mem_head_button(ocg_gfx *rt, ocg_rectf b, int icon);
/* The tag, at `x` on `line`, vertically centred: its width and the gap after
 * it, or 0 when it would not fit before line's right edge. */
float ocg_draw_agent_tag(ocg_gfx *rt, float x, ocg_rectf line);
int ocg_draw_file_kind(const char *mime);
/* A coloured badge per family, the way every file browser worth using does it:
 * the extension is the fastest thing to scan for, so give it colour and a shape
 * rather than making every row the same grey page glyph. */
void ocg_draw_file_badge_named(ocg_gfx *rt, const char *filename, const char *mime, uint8_t media_kind,
                             int reclaimed, ocg_rectf r);
void ocg_draw_file_badge(ocg_gfx *rt, const oca_file_view *f, ocg_rectf r);
/* A chip. Returns its rect so the caller can record a hit-box. */
ocg_rectf ocg_draw_chip(ocg_gfx *rt, float x, float y, const char *label,
                        int on, uint32_t on_col);
/* What ocg_draw_drop_btn WILL be, without drawing it. The row above has to know whether
 * an arrangement fits before it commits to one, and measuring by drawing and
 * then regretting it is how the two runs came to overlap in the first place. */
float ocg_draw_drop_w(const char *label);
/* A dropdown button: "Types ▾", showing the current choice rather than the
 * axis name when one is set, so the row states the filter instead of hiding it
 * behind a click. */
ocg_rectf ocg_draw_drop_btn(ocg_gfx *rt, float right, float y, const char *label,
                            int active);
void ocg_draw_avatar_want(uint64_t aid);
/* One user avatar, wherever one is drawn: the photo when we have it, otherwise the
 * coloured initial that has always been there. `fmt` is the format the letter is
 * drawn in. Every avatar in the app goes through here — see the avatar cache note on what happens
 * when some of them do not. */
void ocg_draw_user_avatar(ocg_gfx *rt, const oca_model *m, uint64_t uid,
                             const char *name, ocg_rectf box, ocg_fmtw *fmt);
/* A group conversation's marker: how many people are in it, not one of their
 * faces. Picking a participant's avatar to stand for a group is a claim about
 * the wrong person, which is why the sidebar has drawn it this way since
 * REQ-056; this is that idiom lifted out so the DMs index draws the same thing
 * instead of inventing a second answer. The count includes you, so it
 * matches the names in the title and the rows in the member pane. */
void ocg_draw_group_avatar(ocg_gfx *rt, const oca_model *m,
                              const oca_channel *c, ocg_rectf box);
/* The second column's surface: its background AND the 1px edge against the
 * middle column.
 *
 * One call, because the edge is not decoration — the members pane on the right
 * has always drawn its own (ocg_members_draw_members), so the window was symmetrical in
 * layout and asymmetrical in weight: a rule on one side of the transcript and
 * nothing on the other. And it is one call rather than four lines because there
 * are FOUR painters for this column (channels, DMs, activity, files) and a fifth
 * will be added; a border every tenant has to remember is a border some tenant
 * will forget, which is the same failure as ocg_dispatch_sidebar_kind()'s default. */
void ocg_draw_sidebar_surface(ocg_gfx *rt, float h);
/* Only what the platform decoder will actually decode, and only from the
 * server's declared mime — guessing from the filename would mean fetching
 * whatever someone chose to call a .png. */
int ocg_draw_mime_is_image(const char *mime);
/* A PDF: shown by its first page, and opened a page at a time (REQ-415, REQ-416). */
int ocg_draw_mime_is_pdf(const char *mime);
/* An image that was asked for and there is none of: not asked for again. */
void ocg_draw_thumb_missed(uint64_t key);
int ocg_draw_mime_previewed(const char *mime);
/* The cache key an attachment of type `mime` is shown under at `rung`. */
uint64_t ocg_draw_img_key(uint64_t id, const char *mime, uint8_t rung);
/* Ask for attachment `id` at `rung`, as its cache key says. */
void ocg_draw_img_fetch(uint64_t id, const char *mime, uint8_t rung);
ocg_gfx_tex *ocg_draw_thumb_get(ocg_gfx *rt, uint64_t id, unsigned *w, unsigned *h);
int ocg_draw_thumb_failed(uint64_t id);
void ocg_draw_thumbs_drop(void);
/* A user's avatar id, or 0. Roster-carried, so no round trip per author. */
uint64_t ocg_draw_avatar_of(const oca_model *m, uint64_t uid);
/* Draw a user's avatar in `box`: their photo when we have the bytes, the coloured
 * initial otherwise.
 *
 * The image is CIRCLE-CLIPPED by drawing the texture in the shape itself
 * (ocg_gfx_tex_draw_shaped) rather than pushing a clip per avatar, and a transcript
 * can hold dozens. The mapping rect scales the shorter edge to the box and
 * centres the overflow, so a non-square photo is cropped rather than squashed.
 *
 * It shares the thumbnail cache and its single-fetch-in-flight rule, so avatars and
 * inline images cannot fight each other for the one transfer slot.
 * `square` draws a rounded square instead (the sidebar's DM rows and the rail). */
int ocg_draw_avatar_image(ocg_gfx *rt, uint64_t aid, ocg_rectf box,
                             float radius, int square);
void ocg_draw_ovl_use(int kind);
/* Clip to `body`, clamp the offset for `content_h`, and return the first row's
 * y. Pair with ocg_draw_ovl_end(). */
float ocg_draw_ovl_begin(ocg_gfx *rt, ocg_rectf body, float content_h);
void ocg_draw_ovl_end(ocg_gfx *rt, ocg_rectf body);
ocg_rectf ocg_draw_pane_header(ocg_gfx *rt, ocg_rectf reg, const char *title);
/* The rect a wrapped paragraph actually needs, never less than `floor`.
 *
 * A fixed height is the shape of this defect: the Activity empty state was given
 * 72 DIP, which is three lines at 100% and not even two at the largest text size
 * with a scaled display -- so its last word was cut off inside a box that every
 * rect-based check called correct. The height of wrapped text is a function of
 * the text, the width and the scale, and the only honest way to have it is to
 * measure it. */
ocg_rectf ocg_draw_text_rect(float l, float t, float r, const char *s, ocg_fmtw *fmt, float min_h);
void ocg_draw_overlay_empty(ocg_gfx *rt, ocg_rectf body, const char *text);

#endif /* OCG_DRAW_H */
