/* A message as text: its layout and cache, rich text, inline boxes, spoilers,
 * collapsing, tables, snippets, cards, call events and the day separator,
 * measured and drawn for every view that shows messages. */

#include "ocg/msgtext.h"
#include "ocg/blocks.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/reactions.h"
#include "ocg/ui.h"
#include "oct/mathlayout.h"
#include "oca/transcript.h"
#include "oca/complete.h"   /* what stands for an author (oca_msg_face) */

#define REPLY_ROW_H OCG_UIS(26.0f)     /* the "N replies" row under a thread's parent */

/* ---- inline image thumbnails -------------------------------------
 * Attachments rendered as text lines only. The bytes are fetched INTO MEMORY
 * (oca_client_fetch_attachment) and decoded by the platform
 * (ocg_plat_image_decode) — no temp file, because a client stores nothing
 * locally (ARCH-88) and a scratch file for rendering is exactly the cache that
 * decision removed.
 *
 * The textures belong to the renderer; ocg_draw_thumb_get re-uploads one a device reset
 * dropped, and the whole cache is dropped on a theme change and at exit. */
#define THUMB_H OCG_UIS(160.0f)

#define THUMB_W OCG_UIS(260.0f)

enum { SNIP_CACHE = 16, SNIP_PREVIEW = 5 };

#define SNIP_CARD_H (OCG_LINE_H * (SNIP_PREVIEW + 1) + OCG_UIS(14.0f))   /* title, then the first lines */
#define CLIP_CARD_H OCG_UIS(44.0f)    /* an audio clip's player (REQ-273) */
#define CLIP_CARD_W OCG_UIS(340.0f)

typedef struct { uint64_t id; char *text; size_t len; } snip;

/* The repliers' faces on those rows, each hovered for the person's name. */
typedef struct { ocg_rectf r; uint64_t uid; } replierhits;

/* An action's line as it is read, "<name> <text>" (REQ-058, ARCH-115), kept
 * per message so the pointer ocg_msgtext_body_text hands out stays put while a caller lays
 * it out, hit-tests it and copies from it. Keyed by the message, the action
 * text and the name -- by content, not by the body's address, which an edit
 * can hand straight back -- so an edit or a rename makes a new line. */
enum { ACT_LINES = 32 };

typedef struct { uint64_t mid; char *text; char name[64]; char *line; } act_line;

enum { MENT_LINES = 32 };

typedef struct { uint64_t mid; char *shown; } ment_line;

/* ---- spoilers (MARKDOWN.md §1d) ---------------------------------------------
 * Covered until this reader reveals one, by a click on it or its button for
 * assistive technology, and covered again the same way. Per reader and per
 * view: kept here, never sent, and forgotten when the client closes. */
enum { SPL_REVEALS = 1024 };

typedef struct { uint64_t mid; int k; } spl_shown;

/* ---- collapsing (CLIENT.md "Long messages") --------------------------------
 * A message this reader folded away (msg->collapsed, theirs on every device)
 * shows its first line; one longer than COLLAPSE_LINES lines or COLLAPSE_CHARS
 * characters as drawn shows its first COLLAPSE_SHOW, for everyone. Opening a
 * long one is this view's alone: kept here, never sent. */
enum { COLLAPSE_LINES = 25, COLLAPSE_CHARS = 3000, COLLAPSE_SHOW = 10, EXPANDED_MAX = 128 };

/* ---- the message layout cache --------------------------------------------
 * One entry per recently drawn message: the styled st_layout (selection,
 * links and copy hit-test against it) and its rasterized texture (the frame
 * blits it). Keyed by everything that changes the pixels; a theme/zoom/DPI
 * change bumps the generation and the transcript rebuilds lazily. This is
 * what holds the frame at "blit what changed" instead of re-shaping every
 * visible message per frame. */
enum { MLAY_CACHE = 160 };   /* the messages on screen, and the words of their blocks */

/* A piece of a layout's text to draw in a box: its bytes, and what it is. */
/* "Show emoji as text": emoji by their names, in bodies and reactions, and no
 * emoji-only message drawn large. Every laid-out body is stale when it changes. */
static int g_pref_emoji_text;

typedef struct { size_t at, len; uint64_t aid; int64_t ms; oct_math_box *math; int display; float cw; uint8_t cut; uint32_t rgb; } ibox_src;

#define TAB_PX    OCG_UIS(10.0f)    /* cell padding, across */

#define TAB_PY    OCG_UIS(5.0f)     /* ... and down */

#define TAB_MINW  OCG_UIS(40.0f)    /* a column's text width, at least */

#define TAB_MAXW  OCG_UIS(320.0f)   /* ... and at most: past it, a cell wraps */

#define TAB_SB    OCG_UIS(10.0f)    /* the horizontal scrollbar's band, when it has one */

/* The grids live in a cache of their own, which the body layouts borrow from.
 * The layout cache is smaller than a long channel -- every message is measured
 * every paint, so past MLAY_CACHE of them its entries are evicted and rebuilt
 * as a matter of course -- and a rebuilt body is cheap where a rebuilt table is
 * not. A grid is a function of the same things the body's layout is (message,
 * signature, width, generation), so the band and every cell it holds are
 * still right when the body is laid out again. */
enum { TGRID_CACHE = 24 };

typedef struct {
    uint64_t mid, sig;
    float    cw, dh;          /* dh: how much taller the body is drawn */
    unsigned gen, stamp;
    int      ntab;
    ocg_mtab    *tab;
} tgrid_ent;

#define MSG_TOP(g)   ((g) ? 4.0f * g_density : 12.0f * g_density)

#define MSG_NAME(g)  ((g) ? 0.0f  : OCG_UIS(20.0f))   /* header (name/time) line height */

/* The margin BELOW a block is chosen by whether the NEXT message continues this
 * one — not by whether this one is a continuation.
 *
 * It used to ask about this message, and the first message of a group is by
 * definition never grouped, so it always paid the wide 12px margin even when its
 * own continuation followed. Every group of three or more therefore had one wide
 * gap and then tight ones: 38px, then 32px, which is what the eye picks up.
 *
 * The space between two messages is a property of the BOUNDARY, not of either
 * message, and asking the wrong one of the pair is why it was uneven. */
#define MSG_BOT(next_grouped)   ((next_grouped) ? 6.0f * g_density : 12.0f * g_density)

#define MSG_BODY_DY(g) (MSG_TOP(g) + MSG_NAME(g))   /* block top -> body top */

/* A pinned message gets a marker line above its header (REQ-230), the way
 * Slack does — a pin you can only see by opening a list is a pin you forget.
 * It sits ABOVE the block, so it costs height on grouped continuations too. */
#define MSG_PIN_H OCG_UIS(17.0f)

/* The marker lines above a message: its pin, and the thread a reply also posted
 * to the main scroll belongs to (REQ-062). One height each. */
#define MSG_PIN(msg) (((msg)->pinned ? MSG_PIN_H : 0.0f) + ((msg)->parent_id ? MSG_PIN_H : 0.0f))

/* A link-preview card (REQ-222): accent bar, the fetched title, and — when the
 * page offered one — a description line. One height function shared by the
 * measure and draw passes, because two copies of a height are how a transcript
 * scrolls to the wrong place. */
#define UNFURL_GAP 6.0f

/* A forwarded message's quote card (REQ-057): an accent bar, "Forwarded from
 * <who>", the source excerpt, and — when the original carried files — a line
 * NAMING them. The same shared-height rule as the unfurl card above.
 *
 * The files are named, not offered. They stay on the source message, and a
 * recipient who cannot read that channel cannot open them, so a download button
 * here would be one that fails for exactly the people most likely to press it —
 * the rule REQ-215's reclaimed attachments already follow. The permalink in the
 * card reaches them for anyone who can. */
#define FWD_GAP 6.0f
#define BLOCKS_GAP 6.0f

/* A poll's card (REQ-225): a row per option -- its marker, label, count and
 * share, the share also a bar across the row -- then a line saying how many
 * voted and how the poll works, with "See who voted" when that may be asked.
 * The question is the body above it. One height for both passes. */
#define POLL_GAP     6.0f

#define POLL_ROW_H   OCG_UIS(30.0f)

#define POLL_ROW_GAP OCG_UIS(4.0f)

#define POLL_CARD_W  OCG_UIS(440.0f)

#define POLL_TOP     OCG_UIS(6.0f)     /* between the question and the first option */

/* A to-do list's card: its title (and Rename, for its author), a row per task
 * -- a box to mark it, its name and description, and who marked it done --
 * then "Add a task" and how many are done. One height for both passes. */
#define TODO_ROW_H   OCG_UIS(24.0f)

#define TODO_CARD_W  OCG_UIS(520.0f)

typedef struct { uint64_t mid; int idx; float x; } tscroll;

/* The time tokens drawn this frame, every one, where and which moment: for the
 * hover's full date and zone (ocg_msgtext_time_tip_draw) and keyboard focus's.
 * Grown as a frame needs; short of memory, a token is drawn without its tip. */
struct timehit { ocg_rectf r; uint64_t mid; int64_t ms; };

#define SEP_H OCG_UIS(30.0f)     /* a date-divider row */

/* A call event in the transcript (REQ-304): "Missed call" as a centred line of
 * history with the phone, who started it and when -- not a message bubble,
 * because nobody said it. */
#define CALL_EVENT_H OCG_UIS(34.0f)

#define CALL_CARD_H  OCG_UIS(92.0f)   /* a call's summary card (CALLS.md §2) */

static void time_box_draw(ocg_gfx *rt, const oca_msg *msg, int64_t ms, ocg_rectf box);

static float    g_scroll_max;       /* recomputed each paint, for input clamping */

static uint64_t g_hover_mid;        /* transcript message under the cursor (0 = none) */

static uint64_t g_kb_mid;

static ocg_rectf g_sbar_thumb;    /* thumb hit-box (empty when not scrollable) */

static float    g_sbar_track_top;   /* track origin + travel range, for drag mapping */

static float    g_sbar_travel;

static int g_pref_daysep    = 1;   /* date dividers in the transcript */

static int g_pref_short_links = 0;   /* Show long links shortened (msgtext.h) */

static ocg_msgrow g_thrrows[200];

static int g_n_thrrows;

static float g_thr_scroll;

static float g_thr_scroll_max;

static uint64_t        g_home_ids[OCG_CH_ROWS_MAX];   /* Calls home's rows, by call */

static int             g_n_home;

static ocg_call_btn        g_call_btns[OCG_CC_MAX_PICK + 3 * OCG_CH_ROWS_MAX + 64];

static int             g_n_call_btns;

static ocg_thumb_hits g_thumb_hits[32];

static int      g_n_thumb_hits;

static ocg_fwd_hits g_fwd_hits[32];

static int      g_n_fwd_hits;

static snip g_snip[SNIP_CACHE];

static int       g_snip_next;

static uint64_t  g_snip_pending;

static uint64_t  g_snip_failed[OCG_MSGTEXT_SNIP_FAILED_MAX];

static int       g_n_snip_failed;

static uint64_t g_thumb_hover;

static ocg_thumb_dl g_thumb_dl[32];

static int      g_n_thumb_dl;

static uint64_t g_hist_pending_chan;

static uint64_t g_hist_before;

static uint64_t g_hist_deadline;

static uint64_t g_hist_exhausted[32];

static int g_n_hist_exhausted;

static uint64_t g_unread_from;

static uint64_t g_unread_chan;

static uint64_t g_sel_a_mid;

static uint64_t g_sel_f_mid;

static uint32_t g_sel_a_pos;

static uint32_t g_sel_f_pos;

static int      g_has_sel;      /* a (possibly empty) selection exists */

static int      g_selecting;    /* left button held, dragging a selection */

static uint64_t  g_thr_jump_mid;
/* The thread's first message, lit because a jump landed on it, and until when. */
static uint64_t  g_thr_root_lit, g_thr_root_until;

static ocg_sephits g_sephits[48];

static int       g_n_sephits;

static uint64_t  g_flash_mid;           /* message to tint */

static uint64_t g_flash_until;

static uint64_t   g_listen_msg;

static ocg_rephits g_rephits[128];

static int g_n_rephits;

static replierhits g_replierhits[128];

static int g_n_replierhits;

static ocg_pollhits g_pollhits[64];

static int g_n_pollhits;

static ocg_pollwho g_pollwho[16];

static int g_n_pollwho;

static ocg_polledit g_polledit[16];

static int g_n_polledit;

static ocg_hrx g_hrx[6];

static int g_n_hrx;

static uint64_t g_hrx_mid;

static act_line g_act_line[ACT_LINES];

static unsigned g_act_next;

/* The text of a message as the transcript shows it (tombstone / empty
 * handled). An action shows as its line, an id-form mention as the person's
 * name, and everything that lays a body out,
 * hit-tests it, selects in it or copies from it reads this one function, so
 * the positions they trade are the same text's. */
/* A body with an id-form mention (<@U42>) as it is shown: each as '@' and the
 * person's name, before anything scans it, so it lays out, highlights, hit-
 * tests and copies as any @name (MARKDOWN.md §1f). Kept per message like an
 * action's line, and handed back unchanged while what it shows is the same, so
 * the pointer stays put; a rename changes what it shows, and so the layout's
 * signature, which hashes this text. */
static ment_line g_ment_line[MENT_LINES];

static unsigned g_ment_next;

static spl_shown g_spl_shown[SPL_REVEALS];

static int g_n_spl_shown;

static ocg_splhits g_splhits[OCG_SPL_HITS];

static int g_n_splhits;

static uint64_t g_expanded[EXPANDED_MAX];

static int g_n_expanded;

static ocg_morehits g_morehits[OCG_MORE_HITS];

static int g_n_morehits;

static ocg_mlay_ent g_mlay[MLAY_CACHE];

static unsigned g_mlay_stamp;

static tgrid_ent g_tgrid[TGRID_CACHE];

static unsigned  g_tgrid_stamp;

static float g_density = 1.0f;         /* 0.6 compact, 1.0 cozy */

static ocg_todohits g_todohits[4 * (OCW_TODO_MAX_TASKS + 2)];   /* task -1: Add, -2: Rename */

static int g_n_todohits;

static tscroll g_tscroll[OCG_TSCROLL_N];

static unsigned g_tscroll_next;

static ocg_tabhit g_tabhits[OCG_TABHITS];

static int    g_n_tabhits;

static ocg_rectf  g_tab_clip;     /* what the list drawing a message shows of it */

static int    g_tab_thr;      /* ... and whether that list is the thread pane */

static struct timehit *g_timehits;

static int g_n_timehits;

static int g_timehits_cap;

static ocg_snip_hits g_snip_hits[24];

static int g_n_snip_hits;

int ocg_msgtext_pos_in_link(const char *u8, size_t blen, size_t pos) {
    oct_rt_span sp[OCT_RT_MAX];
    size_t n = oct_rt_scan(u8, blen, sp, OCT_RT_MAX);
    if (n > OCT_RT_MAX) n = OCT_RT_MAX;
    for (size_t i = 0; i < n; i++)
        if ((sp[i].style & (OCT_RT_LINK | OCT_RT_LABELLED)) && pos >= sp[i].start &&
            pos < sp[i].start + sp[i].len)
            return 1;
    return 0;
}

uint64_t ocg_msgtext_chanref_resolve(const char *name) {
    const oca_model *m = ocg_ui_model();
    if (!m || !name || !name[0]) return 0;
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind == OCW_CHANNEL_KIND_DM || !c->name[0]) continue;
        if (!SDL_strcasecmp(c->name, name)) return c->channel_id;
    }
    return 0;
}

ocg_rectf ocg_msgtext_view_header(ocg_gfx *rt, ocg_rectf reg, const char *title,
                               const char *sub) {
    return ocg_msgtext_view_header_to(rt, reg, title, sub, reg.right - 20);
}

ocg_rectf ocg_msgtext_view_header_to(ocg_gfx *rt, ocg_rectf reg, const char *title, const char *sub, float text_right) {
    if (text_right > reg.right - 20) text_right = reg.right - 20;
    if (text_right < reg.left + 60) text_right = reg.left + 60;    /* never nothing at all */
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top, reg.right, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_HEADER);
    ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(reg.left + 20, reg.top, text_right,
                                   reg.top + (sub ? 34.0f : OCG_EMOJI_HEADER_H)), OCG_COL_TEXT);
    if (sub)
        ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(reg.left + 20, reg.top + 30, text_right,
                                       reg.top + OCG_EMOJI_HEADER_H - 4), OCG_COL_FAINT);
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top + OCG_EMOJI_HEADER_H - 1, reg.right, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_BORDER);
    return ocg_draw_rf(reg.left, reg.top + OCG_EMOJI_HEADER_H, reg.right, reg.bottom);
}

int ocg_msgtext_call_btn_add(ocg_rectf r, int cmd, const char *aid, const char *name) {
    if (g_n_call_btns >= (int)(sizeof g_call_btns / sizeof g_call_btns[0])) return 0;
    ocg_call_btn *b = &g_call_btns[g_n_call_btns++];
    b->r = r; b->cmd = cmd;
    snprintf(b->aid, sizeof b->aid, "%s", aid);
    snprintf(b->name, sizeof b->name, "%s", name);
    return 1;
}

void ocg_msgtext_call_duration(uint64_t started_at, char *out, size_t cap) {
    uint64_t now = ocg_ui_wall_ms(), s = started_at && now > started_at ? (now - started_at) / 1000 : 0;
    if (s >= 3600) snprintf(out, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else           snprintf(out, cap, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

void ocg_msgtext_call_button(ocg_gfx *rt, ocg_rectf b, int icon, const char *label, int on, int danger) {
    int hover = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    uint32_t bg = danger == 1 ? OCG_COL_DANGER : on ? OCG_COL_ACCENT : hover ? OCG_COL_HOVER : OCG_COL_INPUT;
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, bg);
    if (danger == 2) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_DANGER, 1.5f);
    else if (!on && !danger) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    uint32_t fg = danger == 2 ? OCG_COL_DANGER : (on || danger) ? OCG_COL_ON_ACCENT : OCG_COL_TEXT;
    float ic = OCG_UIS(18.0f), x = b.left + OCG_UIS(10);
    if (icon >= 0) {
        ocg_draw_lucide(rt, icon, ocg_draw_rf(x, (b.top + b.bottom - ic) / 2, x + ic, (b.top + b.bottom + ic) / 2), fg);
        x += ic + OCG_UIS(8);
    }
    ocg_draw_text(rt, label, ocg_draw_ui(), ocg_draw_rf(x, b.top, b.right - OCG_UIS(8), b.bottom), fg);
}

float ocg_msgtext_call_button_w(const char *label, int icon) {
    return ocg_draw_text_width(label, ocg_draw_ui()) + OCG_UIS(20) + (icon >= 0 ? OCG_UIS(26) : 0);
}

void ocg_msgtext_rec_mark_text(const oca_model *m, uint64_t by, int live, char *out, size_t cap) {
    if (!live) { snprintf(out, cap, "Recorded"); return; }
    if (by && m && by == m->user_id) { snprintf(out, cap, "You are recording"); return; }
    const char *nm = by && m ? oca_model_user_name(m, by) : NULL;
    if (nm && nm[0]) snprintf(out, cap, "%s is recording", nm);
    else snprintf(out, cap, "Recording");
}

float ocg_msgtext_rec_mark_w(const oca_model *m, uint64_t by, int live, int stop) {
    char lbl[96];
    ocg_msgtext_rec_mark_text(m, by, live, lbl, sizeof lbl);
    return OCG_UIS(28) + ocg_draw_text_width(lbl, ocg_draw_meta()) + OCG_UIS(10) + (stop ? ocg_draw_text_width("Stop", ocg_draw_meta()) + OCG_UIS(22) : 0);
}

ocg_rectf ocg_msgtext_draw_rec_mark(ocg_gfx *rt, const oca_model *m, float left, float cy, uint64_t by, int live, int stop,
                           const char *where) {
    char lbl[96];
    ocg_msgtext_rec_mark_text(m, by, live, lbl, sizeof lbl);
    float h = OCG_UIS(24), w = ocg_msgtext_rec_mark_w(m, by, live, stop);
    ocg_rectf mk = ocg_draw_rf(left, cy - h / 2, left + w, cy + h / 2);
    ocg_draw_fill_round(rt, mk, h / 2, 0x3A1418);
    ocg_draw_fill_round(rt, ocg_draw_rf(mk.left + OCG_UIS(9), cy - OCG_UIS(5), mk.left + OCG_UIS(19), cy + OCG_UIS(5)), OCG_UIS(5), OCG_REC_RED);
    float tx1 = mk.right - (stop ? ocg_draw_text_width("Stop", ocg_draw_meta()) + OCG_UIS(22) : 0) - 4;
    ocg_draw_text(rt, lbl, ocg_draw_meta(), ocg_draw_rf(mk.left + OCG_UIS(26), mk.top, tx1, mk.bottom), 0xFFB4B4);
    if (stop) {
        ocg_rectf sb = ocg_draw_rf(tx1 + 2, mk.top + 3, mk.right - 3, mk.bottom - 3);
        ocg_draw_fill_round(rt, sb, (sb.bottom - sb.top) / 2, OCG_REC_RED);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Stop", ocg_draw_meta(), sb, 0xFFFFFF);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        char aid[32];
        snprintf(aid, sizeof aid, "%s.recmark.stop", where);
        ocg_msgtext_call_btn_add(sb, OCG_CC_REC_STOP, aid, "Stop recording");
    }
    return mk;
}

float ocg_msgtext_call_faces(ocg_gfx *rt, const oca_model *m, const uint64_t *faces, int n, float x, float cy) {
    float d = OCG_UIS(26), step = OCG_UIS(18);
    for (int k = n - 1; k >= 0; k--) {
        ocg_rectf b = ocg_draw_rf(x + step * (float)k, cy - d / 2, x + step * (float)k + d, cy + d / 2);
        ocg_draw_fill_round(rt, ocg_draw_rf(b.left - 2, b.top - 2, b.right + 2, b.bottom + 2), d, OCG_COL_BASE);
        const char *nm = oca_model_user_name(m, faces[k]);
        ocg_draw_user_avatar(rt, m, faces[k], nm ? nm : "", b, ocg_draw_meta());
    }
    return n ? step * (float)(n - 1) + d : 0;
}

int ocg_msgtext_ed_is_space(ocg_wch c) { return c == u' ' || c == u'\t' || c == u'\n' || c == u'\r'; }

void ocg_msgtext_word_bounds(const ocg_wch *s, int len, int pos, int *a, int *b) {
    int i = pos < 0 ? 0 : (pos > len ? len : pos), sp;
    /* Clicking just PAST a word takes that word. It is where the caret lands
     * when you double-click the end of one, and taking the space instead is the
     * kind of nearly-right that reads as broken. */
    if ((i >= len || ocg_msgtext_ed_is_space(s[i])) && i > 0 && !ocg_msgtext_ed_is_space(s[i - 1])) i--;
    sp = (i < len) ? (ocg_msgtext_ed_is_space(s[i]) ? 1 : 0) : 1;
    *a = *b = i;
    while (*a > 0 && (ocg_msgtext_ed_is_space(s[*a - 1]) ? 1 : 0) == sp) (*a)--;
    while (*b < len && (ocg_msgtext_ed_is_space(s[*b]) ? 1 : 0) == sp) (*b)++;
}

size_t ocg_msgtext_tcell_plain(const char *b, size_t start, size_t len, const ocg_mcspl *spl, int nspl, char *out, size_t cap) {
    oct_rt_span sp[OCT_RT_MAX];
    size_t ns = oct_rt_scan_cell(b, start, len, sp, OCT_RT_MAX), o = 0;
    if (ns > OCT_RT_MAX) ns = OCT_RT_MAX;
    if (!cap) return 0;
    for (size_t i = start; i < start + len && o + 1 < cap; ) {
        size_t skip = 0;
        int br = 0;
        for (int q = 0; q < nspl && !skip; q++) {
            if (spl[q].shown || i != start + spl[q].start) continue;
            int w = snprintf(out + o, cap - o, "[spoiler]");
            if (w > 0) o += (size_t)w < cap - o ? (size_t)w : cap - o - 1;
            skip = spl[q].len;
        }
        if (skip) { i += skip; continue; }
        for (size_t k = 0; k < ns; k++) {
            if (i < sp[k].start || i >= sp[k].start + sp[k].len) continue;
            if (sp[k].style == OCT_RT_BREAK) { br = 1; skip = sp[k].start + sp[k].len - i; break; }
            if (sp[k].style & OCT_RT_DELIM)  { skip = sp[k].start + sp[k].len - i; break; }
        }
        if (br) out[o++] = '\n';
        if (skip) { i += skip; continue; }
        out[o++] = b[i++];
    }
    out[o] = '\0';
    return o;
}

void ocg_msgtext_draw_empty(ocg_gfx *rt, ocg_rectf body, int icon,
                             const char *title, const char *sub, const char *cta,
                             ocg_rectf *out_btn) {
    float cy = (body.top + body.bottom) / 2 - 40;
    if (icon >= 0) {
        float cxm = (body.left + body.right) / 2;
        ocg_draw_lucide(rt, icon, ocg_draw_rf(cxm - 22, cy - 62, cxm + 22, cy - 18), OCG_COL_BORDER);
    }
    ocg_draw_display()->align = ST_ALIGN_CENTER;
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(body.left, cy, body.right, cy + 28), OCG_COL_TEXT);
    ocg_draw_text(rt, sub, ocg_draw_ui(), ocg_draw_rf(body.left + 60, cy + 34, body.right - 60, cy + 78), OCG_COL_MUTED);
    ocg_draw_display()->align = ST_ALIGN_LEFT;
    if (cta && out_btn) {
        float w = ocg_draw_text_width(cta, ocg_draw_ui()) + 44;
        ocg_rectf b = ocg_draw_rf((body.left + body.right) / 2 - w / 2, cy + 92,
                           (body.left + body.right) / 2 + w / 2, cy + 128);
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_ACCENT);
        /* Centred by the format (centre align, OCG_PARA_MID) in BOTH axes rather
         * than by a hand-picked top inset: the inset was right for one text
         * size and dropped the label onto the button's bottom edge at every
         * other. */
        /* Save/restore, never a literal: ui is BUILT OCG_PARA_MID, and the old
         * restore-to-TOP left every later ui draw mis-seated until the next
         * ocg_draw_fonts_build — a whole-app alignment bug from one button. */
        int opara = ocg_draw_ui()->para;
        ocg_draw_ui()->para = OCG_PARA_MID;
        ocg_draw_text(rt, cta, ocg_draw_ui(), b, OCG_COL_ON_ACCENT);
        ocg_draw_ui()->para = opara;
        *out_btn = b;
    }
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
}

void ocg_msgtext_draw_msgish_row(ocg_gfx *rt, const oca_model *m, ocg_rectf row,
                            uint64_t channel_id, const char *body, const char *when,
                            int icon, uint32_t icon_col, const char *note) {
    ocg_draw_lucide(rt, icon, ocg_draw_rf(row.left + 12, row.top + 8, row.left + 32, row.top + 28), icon_col);
    const oca_channel *ch = oca_model_channel((oca_model *)m, channel_id);
    char where[128];
    if (!channel_id) {
        /* The New message pane's unaddressed draft (REQ-229). It is a draft with
         * no conversation yet, which the row used to print as the literal
         * "#channel" -- a destination nobody has. */
        const char *rc = oca_model_draft_recipients(m);
        snprintf(where, sizeof where, "%s", (rc && rc[0]) ? "New message" : "New message (no recipients yet)");
    } else if (ch && ch->kind == OCW_CHANNEL_KIND_DM) {
        const char *pn = oca_model_user_name((oca_model *)m, ch->peer_id);
        snprintf(where, sizeof where, "@%s", (pn && pn[0]) ? pn : "dm");
    } else {
        snprintf(where, sizeof where, "#%s", (ch && ch->name[0]) ? ch->name : "channel");
    }
    ocg_draw_text(rt, where, ocg_draw_ui_b(), ocg_draw_rf(row.left + 42, row.top + 6, row.right - 90, row.top + 26),
              OCG_COL_TEXT);
    if (when && when[0]) {
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, when, ocg_draw_meta(),
                  ocg_draw_baseline_align(ocg_draw_rf(row.left + 42, row.top + 6, row.right - 90, row.top + 26),
                                 ocg_draw_ui_b(), ocg_draw_meta(), row.right - 86, row.right - 10),
                  OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    }
    /* As every excerpt reads a body: a table is one line saying what it is
     * (MARKDOWN.md §1a), never its pipes. */
    char line[512];
    oca_model_line(m, 0, NULL, 0, body ? body : "", line, sizeof line);
    ocg_draw_text(rt, line, ocg_draw_meta(),
              ocg_draw_rf(row.left + 42, row.top + 26, row.right - 10, row.top + 46),
              note ? OCG_COL_AWAY : OCG_COL_MUTED);
    if (note && note[0])
        ocg_draw_text(rt, note, ocg_draw_meta(), ocg_draw_rf(row.left + 42, row.top + 42, row.right - 10, row.top + 58),
                  OCG_COL_AWAY);
}

/* ---- audio clips (REQ-273) ----------------------------------------------------
 * A compact player in the message: play and pause, a scrubber, the time. The
 * player itself is the composer's (one clip plays at a time); this draws what
 * it says and records where a press lands. */
static int is_clip(const oca_attachment *a) {
    return a && !a->reclaimed && a->media_kind == OCW_MEDIA_AUDIO_CLIP;
}

static struct { uint64_t aid; uint32_t pos_ms, dur_ms; int playing, loading; } g_clip;
static ocg_clip_hit g_clip_hits[16];
static int g_n_clip_hits;

void ocg_msgtext_clip_hits_reset(void) { g_n_clip_hits = 0; }

void ocg_msgtext_clip_state_set(uint64_t aid, uint32_t pos_ms, uint32_t dur_ms, int playing, int loading) {
    g_clip.aid = aid; g_clip.pos_ms = pos_ms; g_clip.dur_ms = dur_ms; g_clip.playing = playing; g_clip.loading = loading;
}

int ocg_msgtext_clip_hit(float x, float y, uint64_t *aid, float *seek) {
    for (int i = 0; i < g_n_clip_hits; i++) {
        if (ocg_draw_in_rect(g_clip_hits[i].play, x, y)) { *aid = g_clip_hits[i].aid; *seek = -1.0f; return 1; }
        ocg_rectf t = g_clip_hits[i].track;
        if (ocg_draw_in_rect(t, x, y) && t.right > t.left) {
            *aid = g_clip_hits[i].aid;
            float f = (x - t.left) / (t.right - t.left);
            *seek = f < 0 ? 0 : f > 1 ? 1 : f;
            return 1;
        }
    }
    return 0;
}

/* Video messages whose transcript is open under them, by the video's id. */
enum { TS_OPEN_MAX = 32, TS_LINES_MAX = 200 };
static uint64_t g_ts_open[TS_OPEN_MAX];
static int      g_n_ts_open;
static struct { ocg_rectf r; uint64_t vid; } g_ts_hits[32];
static int      g_n_ts_hits;

static int ts_is_open(uint64_t vid) {
    for (int i = 0; i < g_n_ts_open; i++) if (g_ts_open[i] == vid) return 1;
    return 0;
}

int ocg_msgtext_transcript_click(float x, float y) {
    for (int i = 0; i < g_n_ts_hits; i++) {
        if (!ocg_draw_in_rect(g_ts_hits[i].r, x, y)) continue;
        uint64_t vid = g_ts_hits[i].vid;
        int k = 0;
        while (k < g_n_ts_open && g_ts_open[k] != vid) k++;
        if (k < g_n_ts_open) g_ts_open[k] = g_ts_open[--g_n_ts_open];
        else {
            if (g_n_ts_open == TS_OPEN_MAX) { memmove(g_ts_open, g_ts_open + 1, sizeof g_ts_open[0] * (TS_OPEN_MAX - 1)); g_n_ts_open--; }
            g_ts_open[g_n_ts_open++] = vid;
        }
        ocg_ui_invalidate();
        return 1;
    }
    return 0;
}

static void draw_clip_card(ocg_gfx *rt, const oca_msg *msg, const oca_attachment *at, ocg_rectf box) {
    ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    int mine = g_clip.aid == at->id;
    int playing = mine && g_clip.playing, loading = mine && g_clip.loading;
    uint32_t dur = mine && g_clip.dur_ms ? g_clip.dur_ms : at->duration_ms;
    uint32_t pos = mine ? g_clip.pos_ms : 0;
    float cy = (box.top + box.bottom) / 2, r = OCG_UIS(14.0f);
    ocg_rectf play = ocg_draw_rf(box.left + OCG_UIS(8.0f), cy - r, box.left + OCG_UIS(8.0f) + 2 * r, cy + r);
    int hot = ocg_draw_in_rect(play, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    ocg_gfx_ellipse(rt, (play.left + play.right) / 2, cy, r, r, hot ? OCG_COL_ACCENT_DIM : OCG_COL_ACCENT, 1.0f);
    float g = OCG_UIS(7.0f), gx = (play.left + play.right) / 2 + (playing ? 0 : OCG_UIS(1.5f));
    ocg_draw_lucide(rt, playing ? OCP_ICON_PAUSE : OCP_ICON_PLAY, ocg_draw_rf(gx - g, cy - g, gx + g, cy + g), OCG_COL_ON_ACCENT);
    char p[16], d[16], t[40];
    oca_model_format_duration(pos, p, sizeof p);
    oca_model_format_duration(dur, d, sizeof d);
    if (loading) snprintf(t, sizeof t, "Loading\xE2\x80\xA6");
    else if (mine && (pos || playing)) snprintf(t, sizeof t, "%s / %s", p, d);
    else snprintf(t, sizeof t, "%s", d);
    float tw = ocg_draw_text_width("00:00 / 00:00", ocg_draw_meta());
    ocg_rectf tr = ocg_draw_rf(box.right - OCG_UIS(10.0f) - tw, cy - OCG_UIS(9.0f), box.right - OCG_UIS(10.0f), cy + OCG_UIS(11.0f));
    ocg_draw_meta()->align = ST_ALIGN_RIGHT;
    ocg_draw_text(rt, t, ocg_draw_meta(), tr, OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    ocg_rectf track = ocg_draw_rf(play.right + OCG_UIS(12.0f), cy - OCG_UIS(8.0f), tr.left - OCG_UIS(10.0f), cy + OCG_UIS(8.0f));
    ocg_rectf bar = ocg_draw_rf(track.left, cy - OCG_UIS(2.0f), track.right, cy + OCG_UIS(2.0f));
    ocg_draw_fill_round(rt, bar, OCG_UIS(2.0f), OCG_COL_BORDER);
    float f = dur ? (float)pos / (float)dur : 0;
    if (f > 1) f = 1;
    float kx = bar.left + (bar.right - bar.left) * f;
    if (f > 0) ocg_draw_fill_round(rt, ocg_draw_rf(bar.left, bar.top, kx, bar.bottom), OCG_UIS(2.0f), OCG_COL_ACCENT);
    if (mine) ocg_gfx_ellipse(rt, kx, cy, OCG_UIS(5.0f), OCG_UIS(5.0f), OCG_COL_ACCENT, 1.0f);
    if (g_n_clip_hits < 16) {
        g_clip_hits[g_n_clip_hits].play = play;
        g_clip_hits[g_n_clip_hits].track = track;
        g_clip_hits[g_n_clip_hits].aid = at->id;
        g_n_clip_hits++;
    }
    char id[80], nm[80];   /* as controls (REQ-290) */
    snprintf(id, sizeof id, "message.%llu.audio.%llu", (unsigned long long)msg->message_id, (unsigned long long)at->id);
    snprintf(nm, sizeof nm, "%s audio clip, %s", playing ? "Pause" : "Play", t);
    ocg_draw_control(id, nm, play);
    snprintf(id, sizeof id, "message.%llu.audio.%llu.seek", (unsigned long long)msg->message_id, (unsigned long long)at->id);
    ocg_draw_control(id, "Position", track);
}

/* How many lines an open transcript shows: its lines, or one while it comes. */
static int ts_lines_shown(const oca_attachment *a) {
    if (!a->transcript_id || !ts_is_open(a->id)) return 0;
    size_t tl = 0;
    const char *tt = ocg_msgtext_snip_text(a->transcript_id, &tl);
    if (!tt) return 1;
    oca_tline ln[TS_LINES_MAX];
    size_t n = oca_transcript_parse(tt, tl, ln, TS_LINES_MAX);
    return n ? (int)n : 1;
}

int ocg_msgtext_is_video_msg(const oca_attachment *a) {
    return a && !a->reclaimed && a->media_kind == OCW_MEDIA_VIDEO_MESSAGE;
}

/* ---- snippets (REQ-226) ------------------------------------------------------
 * A snippet's text is its attachment's bytes, fetched like a thumbnail -- one
 * at a time, only for what is on screen -- and kept here, a few at once. The
 * card shows its first lines; the viewer all of it, coloured by lexer.h. */
static int is_snippet(const oca_attachment *a) {
    return a && !a->reclaimed && a->media_kind == OCW_MEDIA_SNIPPET;
}

const char *ocg_msgtext_snip_text(uint64_t id, size_t *len) {
    for (int i = 0; i < SNIP_CACHE; i++)
        if (g_snip[i].id == id && g_snip[i].text) { if (len) *len = g_snip[i].len; return g_snip[i].text; }
    return NULL;
}

int ocg_app_snip_failed(uint64_t id) {
    for (int i = 0; i < g_n_snip_failed; i++) if (g_snip_failed[i] == id) return 1;
    return 0;
}

void ocg_msgtext_snip_missed(uint64_t id) {
    if (!id || id != g_snip_pending) return;
    g_snip_pending = 0;
    if (ocg_app_snip_failed(id)) return;
    if (g_n_snip_failed == OCG_MSGTEXT_SNIP_FAILED_MAX) memmove(g_snip_failed, g_snip_failed + 1, --g_n_snip_failed * sizeof g_snip_failed[0]);   /* oldest out */
    g_snip_failed[g_n_snip_failed++] = id;
}

void ocg_msgtext_snips_retry(void) { g_snip_pending = 0; g_n_snip_failed = 0; }

void ocg_msgtext_snip_store(uint64_t id, uint8_t *d, size_t n) {
    char *t = malloc(n + 1);
    if (t) { if (n) memcpy(t, d, n); t[n] = '\0'; }
    free(d);
    if (!t) return;
    int slot = g_snip_next;
    g_snip_next = (g_snip_next + 1) % SNIP_CACHE;
    free(g_snip[slot].text);
    g_snip[slot].id = id; g_snip[slot].text = t; g_snip[slot].len = n;
}

void ocg_msgtext_snip_want(uint64_t id) {
    if (!ocg_ui_client() || !id || ocg_msgtext_snip_text(id, NULL) || ocg_app_snip_failed(id) || g_snip_pending) return;
    g_snip_pending = id;
    oca_client_fetch_attachment(ocg_ui_client(), id);
}

/* Two messages group (Slack-style) when same author, close in time, and neither
 * is a tombstone — the follow-up drops its avatar + name/time header. */
static int groups_with(const oca_msg *prev, const oca_msg *cur) {
    if (!prev) return 0;
    /* A call event (REQ-304) is a line of history, not a message: it never
     * joins a run of its author's messages, before or after. */
    if (prev->kind != OCW_MSG_KIND_MESSAGE || cur->kind != OCW_MSG_KIND_MESSAGE) return 0;
    /* Nor does an action (REQ-058): it is a sentence about its author, and one
     * left without the header beside it would name nobody. */
    if (prev->action.present || cur->action.present) return 0;
    if (prev->author_id != cur->author_id) return 0;
    if (prev->deleted || cur->deleted) return 0;
    uint64_t dt = cur->server_time > prev->server_time
                ? cur->server_time - prev->server_time : 0;
    return dt <= 5u * 60u * 1000u;                     /* within 5 minutes */
}

static const char *msgtext_action_name(const oca_msg *msg) {
    if (msg->action.actor_name[0]) return msg->action.actor_name;
    if (msg->author_name[0]) return msg->author_name;
    const char *nm = oca_model_user_name(ocg_ui_model(), msg->author_id);
    return (nm && nm[0]) ? nm : "someone";
}

static const char *action_line(const oca_msg *msg) {
    const char *nm = msgtext_action_name(msg);
    const char *text = msg->body + msg->action.start;
    for (unsigned i = 0; i < ACT_LINES; i++)
        if (g_act_line[i].line && g_act_line[i].mid == msg->message_id &&
            strcmp(g_act_line[i].text, text) == 0 && strcmp(g_act_line[i].name, nm) == 0)
            return g_act_line[i].line;
    unsigned k = g_act_next++ % ACT_LINES;
    size_t cap = strlen(nm) + 1 + msg->action.len + 1;
    char *line = malloc(cap), *copy = strdup(text);
    if (!line || !copy) { free(line); free(copy); return "(message unavailable)"; }
    /* As written, always, as a body is: the layout covers a spoiler, which reveals
     * like any other (MARKDOWN.md §1d), and draws a time token in this reader's
     * zone and clock with its tip (§1c), laid out again when the clock, the zone
     * or the day changes, as a body's are. Text made here instead kept the clock
     * and the "today" it was made with, and a token's tip went with it. */
    snprintf(line, cap, "%s %s", nm, text);
    free(g_act_line[k].line);
    free(g_act_line[k].text);
    g_act_line[k].mid = msg->message_id;
    g_act_line[k].text = copy;
    snprintf(g_act_line[k].name, sizeof g_act_line[k].name, "%s", nm);
    g_act_line[k].line = line;
    return line;
}

static const char *mention_shown(const oca_msg *msg, const char *text) {
    if (!strstr(text, "<@U")) return text;
    char *shown = oca_model_mention_display(ocg_ui_model(), text, strlen(text));
    if (!shown) return text;
    for (unsigned i = 0; i < MENT_LINES; i++)
        if (g_ment_line[i].shown && g_ment_line[i].mid == msg->message_id &&
            strcmp(g_ment_line[i].shown, shown) == 0) {
            free(shown);
            return g_ment_line[i].shown;
        }
    unsigned k = g_ment_next++ % MENT_LINES;
    free(g_ment_line[k].shown);
    g_ment_line[k].mid = msg->message_id;
    g_ment_line[k].shown = shown;
    return shown;
}

const char *ocg_msgtext_body_text(const oca_msg *msg) {
    if (!msg->deleted && msg->action.present && msg->body) return mention_shown(msg, action_line(msg));
    return msg->deleted ? "(message deleted)"
         : (msg->body && msg->body[0]) ? mention_shown(msg, msg->body) : " ";
}

size_t ocg_msgtext_body_lead(const oca_msg *msg) {
    if (msg->deleted || !msg->action.present || !msg->body) return 0;
    return strlen(msgtext_action_name(msg)) + 1;
}

size_t ocg_msgtext_msg_spoilers(const oca_msg *msg) {
    const char *b = ocg_msgtext_body_text(msg);
    size_t blen = strlen(b), lead = ocg_msgtext_body_lead(msg);
    if (lead > blen) lead = blen;
    return oct_rt_spoilers(b + lead, blen - lead, NULL, 0);
}

/* Words of an app's blocks, laid out as a message's are (ocg_blocks_set_rich). */
float ocg_msgtext_blocks_rich(ocg_gfx *rt, uint64_t key, const char *md, float x, float y, float w) {
    static oca_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.message_id = key;
    msg.body = (char *)md;
    ocg_mlay_ent *e = ocg_msgtext_body_layout(&msg, w);
    float h = e ? e->mh : 0.0f;
    if (rt && e) ocg_msgtext_body_draw(rt, &msg, e, x, y, w, x + w);
    msg.body = NULL;
    return h;
}

/* Whether `msg` has blocks to draw, the renderer handed to them first. */
static int blocks_shown(const oca_msg *msg) {
    if (!msg->blocks || msg->deleted) return 0;
    ocg_blocks_set_rich(ocg_msgtext_blocks_rich);
    return ocg_blocks_drawable(msg->message_id, msg->blocks);
}

int ocg_msgtext_msg_has_body(const oca_msg *msg) {
    /* A to-do list is drawn as its card: the "/todo" text that made it is
     * what a client without one shows. */
    if (msg->todo && !msg->deleted) return 0;
    /* An app's blocks are the message (APPS.md §7): its text is what a
     * notification, and a client without them, says. */
    if (blocks_shown(msg)) return 0;
    return msg->deleted || (msg->body && msg->body[0]);
}

/* ---- rich text (REQ-220, ARCH-100) ----------------------------------------
 * Formatting is sdltext ranges over the unchanged body — the mechanism the
 * @mention highlighting already uses — so it composes with mentions and custom
 * emoji instead of fighting them, and the layout keeps indexing the bytes the
 * daemon stored. Selection, copy, hit-testing and the mention offsets all
 * address that same text; a rewritten string would have to re-map every one.
 *
 * BOTH callers remove the delimiters. The transcript always did; the
 * composer dimmed them at first, on the reasoning that its text is what will be
 * sent and hiding characters would strand the caret among them. That was half a
 * product — styled text with the asterisks still beside it reads as a leak — and
 * the caret objection turned out to be answerable rather than fatal: see the
 * WYSIWYG note above ed_hidden_build(), which is where the answer lives. The two
 * surfaces now render a body identically, which is the property worth having.
 *
 * Removing one collapses the run (st_range_hide) rather than only making it
 * transparent, because the layout covers the raw body: a transparent asterisk keeps its width and every
 * bold word ends up fenced by two gaps that read as typos (checked by looking —
 * they are obvious). Shrinking the run to nothing takes the width with it, and
 * costs nothing else: line height comes from the rest of the line, and copy
 * still yields the source because the characters are all still there.
 *
 * BLOCK markers are the exception and stay visible, merely faint: `- `, `1. `
 * and `> ` *are* the rendering of a list or a quote in a text-range-only
 * treatment, not scaffolding around it — in both surfaces, for the same
 * reason. */
static const char *rt_mono_family(void) { return "Consolas"; }

void ocg_msgtext_apply_richtext(st_layout *lay, const char *u8, size_t blen, int editing, size_t base) {
    oct_rt_span sp[OCT_RT_MAX];
    size_t n, i;
    if (!lay || !u8 || !blen) return;
    n = oct_rt_scan(u8, blen, sp, OCT_RT_MAX);
    if (n > OCT_RT_MAX) n = OCT_RT_MAX;
    for (i = 0; i < n; i++) {
        uint32_t st = sp[i].style;
        size_t at = base + sp[i].start, len = sp[i].len;
        if (st & OCT_RT_DELIM) {
            /* A labelled link's `](address)` stays in view while it is being
             * written -- the author sees where it goes -- and is hidden once
             * sent, where hovering shows it instead (MARKDOWN.md §4). */
            int block = (st & (OCT_RT_BULLET | OCT_RT_ORDERED | OCT_RT_QUOTE)) != 0 ||
                        (editing && (st & (OCT_RT_LABELLED | OCT_RT_SPOILER | OCT_RT_SPOILER_BLOCK)));
            if (!block) st_range_hide(lay, at, len);
            else        st_range_color(lay, at, len, OCG_COL_FAINT, 1.0f);
            continue;
        }
        /* A link is accent + underline (REQ-220): colour alone is not an
         * affordance for a reader who cannot distinguish it. */
        if (st & (OCT_RT_LINK | OCT_RT_LABELLED)) {
            st_range_color(lay, at, len, OCG_COL_ACCENT, 1.0f);
            st_range_underline(lay, at, len, true);
        }
        if (st & OCT_RT_BOLD)   st_range_weight(lay, at, len, 700);
        if (st & OCT_RT_ITALIC) st_range_italic(lay, at, len, true);
        if (st & OCT_RT_STRIKE) st_range_strike(lay, at, len, true);
        /* A formula's source too: the body layout puts the formula itself in
         * its place (ibox_place); while it is written, or outside the subset,
         * the source is what shows (MARKDOWN.md §1f). */
        if (st & (OCT_RT_CODE | OCT_RT_CODEBLOCK | OCT_RT_MATH | OCT_RT_MATHBLOCK))
            st_range_family(lay, at, len, rt_mono_family());
        /* A quote has no bar to draw in a range-only rendering, so it takes the
         * secondary text colour — the same "this is not my sentence" signal. */
        if (st & OCT_RT_QUOTE)
            st_range_color(lay, at, len, OCG_COL_FAINT, 1.0f);
    }
}

int ocg_msgtext_spoiler_shown(uint64_t mid, int k) {
    for (int i = 0; i < g_n_spl_shown; i++)
        if (g_spl_shown[i].mid == mid && g_spl_shown[i].k == k) return 1;
    return 0;
}

void ocg_msgtext_spoiler_toggle(uint64_t mid, int k) {
    for (int i = 0; i < g_n_spl_shown; i++)
        if (g_spl_shown[i].mid == mid && g_spl_shown[i].k == k) {
            g_spl_shown[i] = g_spl_shown[--g_n_spl_shown];
            return;
        }
    if (g_n_spl_shown == SPL_REVEALS) memmove(g_spl_shown, g_spl_shown + 1, sizeof g_spl_shown[0] * (SPL_REVEALS - 1)), g_n_spl_shown--;
    g_spl_shown[g_n_spl_shown].mid = mid; g_spl_shown[g_n_spl_shown].k = k; g_n_spl_shown++;
}

char *ocg_msgtext_copy_covered(uint64_t mid, const char *t, size_t lead, size_t s, size_t e) {
    size_t n = strlen(t), nsv, cap, o = 0, i;
    oct_rt_spoiler *sv = NULL;
    char *out;
    if (lead > n) lead = n;
    if (e > n) e = n;
    if (s > e) s = e;
    nsv = oct_rt_spoilers(t + lead, n - lead, NULL, 0);
    if (nsv) {
        sv = malloc(nsv * sizeof *sv);
        if (!sv) return NULL;
        nsv = oct_rt_spoilers(t + lead, n - lead, sv, nsv);
    }
    cap = (e - s) + nsv * 80 + 1;
    out = malloc(cap);
    if (!out) { free(sv); return NULL; }
    i = s;
    for (size_t k = 0; k < nsv; k++) {
        size_t a = sv[k].start + lead, z = a + sv[k].len;
        if (z <= s || a >= e || z <= i || ocg_msgtext_spoiler_shown(mid, (int)k)) continue;
        if (a > i) { memcpy(out + o, t + i, a - i); o += a - i; }
        if (sv[k].label_len)
            o += (size_t)snprintf(out + o, cap - o, "[spoiler: %.*s]",
                                  (int)(sv[k].label_len > 64 ? 64 : sv[k].label_len), t + lead + sv[k].label);
        else
            o += (size_t)snprintf(out + o, cap - o, "[spoiler]");
        i = z < e ? z : e;
    }
    if (e > i) { memcpy(out + o, t + i, e - i); o += e - i; }
    out[o] = '\0';
    free(sv);
    return out;
}

int ocg_msgtext_tables_uncovered(uint64_t mid, const oct_rt_spoiler *sv, size_t nsv, oct_rt_table *t, int nt) {
    int kept = 0;
    for (int i = 0; i < nt; i++) {
        int hid = 0;
        for (size_t k = 0; k < nsv && !hid; k++)
            hid = t[i].start >= sv[k].hidden && t[i].start < sv[k].hidden + sv[k].hidden_len &&
                  !ocg_msgtext_spoiler_shown(mid, (int)k);
        if (!hid) t[kept++] = t[i];
    }
    return kept;
}

static int msg_expanded(uint64_t mid);
/* Folded away because its author is muted, and not revealed here: what the
 * screen shows in its place is "Message from a muted person", and so is what is
 * read aloud (access.c), or a screen reader spoke what the fold hides. */
int ocg_msgtext_muted_fold(const oca_model *m, const oca_msg *msg) {
    return m && msg && !msg->deleted && ocg_msgtext_msg_has_body(msg) && !msg_expanded(msg->message_id) &&
           oca_model_is_muted_user(m, msg->author_id);
}

static int msg_expanded(uint64_t mid) {
    for (int i = 0; i < g_n_expanded; i++) if (g_expanded[i] == mid) return 1;
    return 0;
}

void ocg_msgtext_msg_expand(uint64_t mid, int on) {
    for (int i = 0; i < g_n_expanded; i++)
        if (g_expanded[i] == mid) { if (!on) g_expanded[i] = g_expanded[--g_n_expanded]; return; }
    if (!on) return;
    if (g_n_expanded == EXPANDED_MAX) memmove(g_expanded, g_expanded + 1, sizeof g_expanded[0] * (EXPANDED_MAX - 1)), g_n_expanded--;
    g_expanded[g_n_expanded++] = mid;
}

/* A colour's swatch: a little under the line's height. */
static float swatch_side(void) {
    float lh = ocg_draw_body()->line_h > 4 ? ocg_draw_body()->line_h : 22.0f;
    return (float)(int)(lh * 0.6f);
}

static int ibox_src_cmp(const void *a, const void *b) {
    size_t x = ((const ibox_src *)a)->at, y = ((const ibox_src *)b)->at;
    return x < y ? -1 : x > y;
}

/* Reserve a box in `lay` for each of the `n` pieces in `src`, which this puts
 * in text order, and where each landed: into *out, the caller's to free.
 * Returns how many it holds. Call it after every other range is applied. */
static int ibox_place(st_layout *lay, ibox_src *src, int n, ocg_ibox **out) {
    *out = NULL;
    if (!lay || !src || n <= 0) return 0;
    ocg_ibox *bx = malloc((size_t)n * sizeof *bx);
    st_rect *rs = malloc((size_t)n * sizeof *rs);
    uint32_t *ids = malloc((size_t)n * sizeof *ids);
    char *got = calloc((size_t)n, 1);
    if (!bx || !rs || !ids || !got) { free(bx); free(rs); free(ids); free(got); return 0; }
    qsort(src, (size_t)n, sizeof *src, ibox_src_cmp);
    float side = ocg_draw_body()->line_h > 4 ? ocg_draw_body()->line_h - 4 : 18.0f;
    float lh = ocg_draw_body()->line_h > 4 ? ocg_draw_body()->line_h : 22.0f;
    float base = ocg_draw_body()->baseline > 0 ? ocg_draw_body()->baseline : lh * 0.78f;
    int nb = 0;
    for (int i = 0; i < n; i++) {
        int ok;
        if (src[i].math) {
            /* A formula: as wide as it is set, or on its own line the width
             * of the text, so nothing shares the line and it can be centred. */
            const oct_math_box *mb = src[i].math;
            float w = src[i].display && src[i].cw - 2.0f > mb->w ? src[i].cw - 2.0f : mb->w;
            ok = st_range_box(lay, src[i].at, src[i].len, w, mb->ascent + mb->descent, mb->ascent, (uint32_t)nb + 1);
            if (!ok) { free(src[i].math); src[i].math = NULL; continue; }
        } else if (src[i].aid) {
            ok = st_range_box(lay, src[i].at, src[i].len, side, side, side * 0.85f, (uint32_t)nb + 1);
        } else if (src[i].cut) {
            ok = st_range_box(lay, src[i].at, src[i].len, ocg_draw_text_width("\xE2\x80\xA6", ocg_draw_body()) + 2.0f, lh, base, (uint32_t)nb + 1);
        } else if (src[i].rgb) {          /* the swatch, a gap, and the `#` it stands before */
            ok = st_range_box(lay, src[i].at, src[i].len, swatch_side() + 3.0f + ocg_draw_text_width("#", ocg_draw_body()),
                              lh, base, (uint32_t)nb + 1);
        } else {
            char tt[64];
            oca_model_time_text(ocg_ui_model(), src[i].ms, OCT_RT_TIME_SHORT, tt, sizeof tt);
            ok = st_range_box(lay, src[i].at, src[i].len, ocg_draw_text_width(tt, ocg_draw_body()) + 2.0f, lh, base, (uint32_t)nb + 1);
        }
        if (!ok) continue;
        memset(&bx[nb].r, 0, sizeof bx[nb].r);
        bx[nb].aid = src[i].aid; bx[nb].ms = src[i].ms; bx[nb].cut = src[i].cut; bx[nb].rgb = src[i].rgb;
        bx[nb].math = src[i].math; bx[nb].display = (uint8_t)src[i].display;
        src[i].math = NULL;
        nb++;
    }
    /* Each rect to the box its id names, whatever order they come back in. One
     * the layout does not report is not drawn. */
    int nr = nb ? st_layout_boxes(lay, ids, rs, nb) : 0;
    for (int k = 0; k < nr; k++)
        if (ids[k] >= 1 && (int)ids[k] <= nb) { bx[ids[k] - 1].r = rs[k]; got[ids[k] - 1] = 1; }
    int kept = 0;
    for (int i = 0; i < nb; i++) { if (got[i]) bx[kept++] = bx[i]; else free(bx[i].math); }
    for (int i = 0; i < n; i++) { free(src[i].math); src[i].math = NULL; }   /* any not placed */
    free(rs); free(ids); free(got);
    if (!kept) { free(bx); return 0; }
    *out = bx;
    return kept;
}

static void mtab_free(ocg_mtab *t) {
    for (uint32_t i = 0; t->cell && i < t->nrows * t->rt.cols; i++) {
        if (t->cell[i].lay) st_layout_destroy(t->cell[i].lay);
        if (t->cell[i].tex) ocg_gfx_tex_destroy(t->cell[i].tex);
        for (int k = 0; k < t->cell[i].nspl; k++) free(t->cell[i].spl[k].r);
        free(t->cell[i].spl);
        free(t->cell[i].box);
    }
    free(t->cell);
    free(t->rowy);
    memset(t, 0, sizeof *t);
}

/* Layout y -> the y it is drawn at, both from the body's top. Only for a y
 * outside every band: inside one is the grid, which ocg_msgtext_mtab_up answers for. */
static float mtab_down(const ocg_mlay_ent *e, float ly) {
    float d = 0;
    for (int i = 0; i < e->ntab; i++)
        if (ly >= e->tab[i].band1 - 0.01f)
            d += e->tab[i].seg_h - (e->tab[i].band1 - e->tab[i].band0);
    return ly + d;
}

float ocg_msgtext_mtab_up(const ocg_mlay_ent *e, float dy, int *tab) {
    float d = 0;
    *tab = -1;
    for (int i = 0; i < e->ntab; i++) {
        const ocg_mtab *t = &e->tab[i];
        if (dy < t->top) break;
        if (dy < t->top + t->seg_h) { *tab = i; return t->band0; }
        d += t->seg_h - (t->band1 - t->band0);
    }
    return dy - d;
}

static uint64_t mlay_sig(const oca_msg *msg) {
    uint64_t h = 1469598103934665603ull;
    const char *b = ocg_msgtext_body_text(msg);
    for (const unsigned char *p = (const unsigned char *)b; *p; p++)
        h = (h ^ *p) * 1099511628211ull;
    h = (h ^ (uint64_t)(msg->edited ? 2 : 0)) * 1099511628211ull;
    h = (h ^ (uint64_t)(msg->deleted ? 4 : 0)) * 1099511628211ull;
    {   /* Which spoilers are shown, whatever order they were revealed in. */
        uint64_t shown = 0;
        for (int i = 0; i < g_n_spl_shown; i++)
            if (g_spl_shown[i].mid == msg->message_id) shown += ((uint64_t)g_spl_shown[i].k + 1) * 0x9E3779B97F4A7C15ull;
        h = (h ^ shown) * 1099511628211ull;
    }
    h = (h ^ (uint64_t)(msg->collapsed ? 64 : 0) ^ (uint64_t)(msg_expanded(msg->message_id) ? 128 : 0)) * 1099511628211ull;
    h = (h ^ (uint64_t)(g_pref_short_links ? 256 : 0)) * 1099511628211ull;   /* links drawn whole or cut */
    const oca_model *km = ocg_ui_model();
    if (km && oca_model_is_muted_user(km, msg->author_id)) h = (h ^ 256u) * 1099511628211ull;   /* folded as muted */
    if (km) h = (h ^ ((uint64_t)km->lks_seq << 20)) * 1099511628211ull;   /* the workspace's linkifiers, as told */
    if (km)
        for (uint8_t k = 0; k < km->n_kw_terms; k++)
            for (const char *t = km->kw_terms[k]; *t; t++)
                h = (h ^ (unsigned char)*t) * 1099511628211ull;
    /* A time token's text (and so its box) follows the clock preference, the
     * zone and what "today" is: any of them changing lays the body out again. */
    if (strstr(b, "<time:")) {
        time_t now = ocg_ui_app_time();
        struct tm lt;
        int yday = ocs_localtime_r(&now, &lt) ? lt.tm_year * 400 + lt.tm_yday : 0;
        oct_rt_clock k;
        oca_model_clock(km, (int64_t)now * 1000, &k);
        h = (h ^ (uint64_t)(ocg_ui_pref_time24() ? 8 : 16)) * 1099511628211ull;
        h = (h ^ (uint64_t)(uint32_t)yday) * 1099511628211ull;
        h = (h ^ (uint64_t)(uint32_t)(k.tz_min + 100000)) * 1099511628211ull;
    }
    return h ? h : 1;
}

static void mlay_drop(ocg_mlay_ent *e) {
    if (e->lay) st_layout_destroy(e->lay);
    if (e->tex) ocg_gfx_tex_destroy(e->tex);
    for (int k = 0; k < e->nspl; k++) free(e->spl[k].r);
    free(e->spl);
    for (int k = 0; k < e->nbox; k++) free(e->box[k].math);
    free(e->box);
    memset(e, 0, sizeof *e);             /* the grids are g_tgrid's */
}

/* Free a grid. A body layout borrowing it lets go and is made stale rather
 * than dropped: the row being drawn may still hold it, and its text
 * stays good to draw until the next lookup lays it out again. */
static void tgrid_drop(tgrid_ent *g) {
    for (int i = 0; g->tab && i < MLAY_CACHE; i++)
        if (g_mlay[i].tab == g->tab) { g_mlay[i].tab = NULL; g_mlay[i].ntab = 0; g_mlay[i].sig = 0; }
    for (int i = 0; i < g->ntab; i++) mtab_free(&g->tab[i]);
    free(g->tab);
    memset(g, 0, sizeof *g);
}

/* A cell's layout at width `w`: its copy of the bytes, `<br>` a newline, and
 * the body's own treatment -- inline formatting with its delimiters and escapes
 * collapsed, links, @mentions, #channels, keywords, and boxes for custom emoji
 * and time tokens. The header row is bold throughout. A covered spoiler's text
 * takes its cover's colour and reserves no box, whose picture or time would show
 * through; the cover itself is ocg_msgtext_mtab_draw's, at the rects asked for here. */
static int tcell_covered(const ocg_mcell *c, size_t at) {
    for (int q = 0; q < c->nspl; q++)
        if (!c->spl[q].shown && at >= c->spl[q].hidden && at < c->spl[q].hidden + c->spl[q].hidden_len) return 1;
    return 0;
}

static st_layout *tcell_lay(ocg_mcell *c, const char *b, float w, int align, int header) {
    size_t n = c->len;
    char *t = malloc(n + 1);
    if (!t) return NULL;
    memcpy(t, b + c->start, n);
    t[n] = '\0';
    /* Every span, however many: past OCT_RT_MAX in memory of their own, and
     * short of that, the first OCT_RT_MAX, past which the text shows as typed. */
    oct_rt_span stack[OCT_RT_MAX], *sp = stack;
    size_t ns = oct_rt_scan_cell(b, c->start, n, stack, OCT_RT_MAX);
    if (ns > OCT_RT_MAX) {
        oct_rt_span *all = malloc(ns * sizeof *all);
        if (all) { sp = all; ns = oct_rt_scan_cell(b, c->start, n, all, ns); }
        else ns = OCT_RT_MAX;
    }
    for (size_t i = 0; i < ns; i++)
        if (sp[i].style == OCT_RT_BREAK) t[sp[i].start - c->start] = '\n';
    st_layout *lay = st_layout_create(ocg_draw_st(), ocg_draw_body()->f, t, n, w, 4000.0f, align);
    if (!lay) { if (sp != stack) free(sp); free(t); return NULL; }
    if (header) st_range_weight(lay, 0, n, 700);
    for (size_t i = 0; i < ns; i++) {
        uint32_t st = sp[i].style;
        size_t at = sp[i].start - c->start, len = sp[i].len;
        if (st == OCT_RT_BREAK) { if (len > 1) st_range_hide(lay, at + 1, len - 1); continue; }
        if (st & OCT_RT_DELIM) { st_range_hide(lay, at, len); continue; }
        if (st & (OCT_RT_LINK | OCT_RT_LABELLED)) {
            st_range_color(lay, at, len, OCG_COL_ACCENT, 1.0f);
            st_range_underline(lay, at, len, true);
        }
        if (st & OCT_RT_BOLD)   st_range_weight(lay, at, len, 700);
        if (st & OCT_RT_ITALIC) st_range_italic(lay, at, len, true);
        if (st & OCT_RT_STRIKE) st_range_strike(lay, at, len, true);
        if (st & (OCT_RT_CODE | OCT_RT_MATH)) st_range_family(lay, at, len, rt_mono_family());
    }
    oct_mention mm[OCT_MENTION_MAX];
    size_t nm = oct_mention_scan(t, n, mm, OCT_MENTION_MAX);
    if (nm > OCT_MENTION_MAX) nm = OCT_MENTION_MAX;
    for (size_t i = 0; i < nm; i++) {
        st_range_color(lay, mm[i].start, mm[i].len, OCG_COL_ACCENT, 1.0f);
        st_range_weight(lay, mm[i].start, mm[i].len, header ? 700 : 600);
    }
    oct_chanref cr[OCT_CHANREF_MAX];
    size_t ncr = oct_chanref_scan(t, n, cr, OCT_CHANREF_MAX);
    if (ncr > OCT_CHANREF_MAX) ncr = OCT_CHANREF_MAX;
    for (size_t i = 0; i < ncr; i++) {
        if (ocg_msgtext_pos_in_link(t, n, cr[i].start) || !ocg_msgtext_chanref_resolve(cr[i].name)) continue;
        st_range_color(lay, cr[i].start, cr[i].len, OCG_COL_ACCENT, 1.0f);
        st_range_weight(lay, cr[i].start, cr[i].len, header ? 700 : 600);
    }
    const oca_model *km = ocg_ui_model();
    for (uint8_t k = 0; km && k < km->n_kw_terms; k++) {
        size_t off = 0;
        while (off < n) {
            size_t hs = 0, hl = 0;
            if (!oct_keyword_match(t + off, n - off, km->kw_terms[k], &hs, &hl)) break;
            st_range_color(lay, off + hs, hl, OCG_COL_ACCENT, 1.0f);
            st_range_weight(lay, off + hs, hl, header ? 700 : 600);
            off += hs + (hl ? hl : 1);
        }
    }
    /* From the whole list rather than the spans above, which may have stopped
     * short of them, and last, over every colour above. */
    for (int q = 0; q < c->nspl; q++) {
        const ocg_mcspl *s = &c->spl[q];
        st_range_hide(lay, s->start, s->hidden - s->start);
        if (s->start + s->len > s->hidden + s->hidden_len)
            st_range_hide(lay, s->hidden + s->hidden_len, s->start + s->len - s->hidden - s->hidden_len);
        if (!s->shown && s->hidden_len) st_range_color(lay, s->hidden, s->hidden_len, OCG_COL_MUTED, 1.0f);
    }
    /* Emoji and time tokens (MARKDOWN.md §1c), every one, boxed as the body's
     * are (ibox_place); none under a covered spoiler, whose picture or time
     * would show through. */
    free(c->box);
    c->box = NULL;
    c->nbox = 0;
    int ne = ocg_emoji_runs(t, NULL, 0), nsrc = 0;
    ocg_emoji_run *runs = ne ? malloc((size_t)ne * sizeof *runs) : NULL;
    if (runs) { int got = ocg_emoji_runs(t, runs, ne); if (got < ne) ne = got; }
    else ne = 0;
    ibox_src *src = (ne || ns) ? malloc(((size_t)ne + ns) * sizeof *src) : NULL;
    for (int i = 0; src && i < ne; i++)
        if (!tcell_covered(c, runs[i].at))
            src[nsrc++] = (ibox_src){ runs[i].at, runs[i].len, runs[i].aid, 0, NULL, 0, 0, 0, 0 };
    for (size_t i = 0; src && i < ns; i++) {
        int64_t ms = 0;
        if (sp[i].style != OCT_RT_TIME || tcell_covered(c, sp[i].start - c->start) ||
            !oct_rt_time_value(b, c->start + n, &sp[i], &ms)) continue;
        src[nsrc++] = (ibox_src){ sp[i].start - c->start, sp[i].len, 0, ms, NULL, 0, 0, 0, 0 };
    }
    c->nbox = ibox_place(lay, src, nsrc, &c->box);
    free(src);
    free(runs);
    if (sp != stack) free(sp);
    st_metrics m;
    st_layout_metrics(lay, &m);
    c->w = m.w; c->h = m.h;
    for (int q = 0; q < c->nspl; q++) {
        ocg_mcspl *s = &c->spl[q];
        free(s->r);
        s->nr = 0;
        s->r = malloc(((size_t)m.lines + 1) * sizeof *s->r);
        if (s->r && s->hidden_len) {
            int got = st_hit_range(lay, s->hidden, s->hidden_len, s->r, m.lines + 1);
            s->nr = got > m.lines + 1 ? m.lines + 1 : got;
        }
    }
    free(t);
    return lay;
}

/* Is this line of the layout's text white space only -- a blank line beside a
 * table, which the grid's own margin stands in for? */
static int line_blank(const char *s, size_t slen, const st_line *ln) {
    if (ln->off >= slen) return 0;          /* the "(edited)" after the body */
    for (size_t i = ln->off; i < ln->off + ln->len && i < slen; i++)
        if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') return 0;
    return 1;
}

/* The grids for the tables `rts` (offsets into ocg_msgtext_body_text past `lead`) of the
 * body `b` (`blen` bytes), whose layout `lay` -- the tables' bytes hidden in
 * it -- is already built: each table's band, its cells laid out and measured,
 * its columns and rows, and where its segment sits. Returns how much taller
 * the body is drawn than laid out. */
static float mtab_build(ocg_mlay_ent *e, const char *b, size_t blen, size_t lead,
                        const oct_rt_table *rts, int nt, st_layout *lay, float cw) {
    enum { LINES = 4096 };
    st_line *ln = malloc(LINES * sizeof *ln);
    e->tab = calloc((size_t)nt, sizeof *e->tab);
    if (!ln || !e->tab) { free(ln); free(e->tab); e->tab = NULL; return 0; }
    int nl = st_layout_lines(lay, ln, LINES);
    int budget = OCG_MTAB_CELLS, last_line = -1;
    float d = 0;
    /* The message's spoilers, for those in the cells (MARKDOWN.md §1d): a cell
     * takes its own from this list, its index theirs across the message. */
    size_t nsv = oct_rt_spoilers(b + lead, blen - lead, NULL, 0), svi = 0;
    oct_rt_spoiler *sv = nsv ? malloc(nsv * sizeof *sv) : NULL;
    if (nsv && !sv) { free(ln); free(e->tab); e->tab = NULL; return 0; }
    if (nsv) nsv = oct_rt_spoilers(b + lead, blen - lead, sv, nsv);
    const float spl_minw = ocg_draw_text_width("Spoiler", ocg_draw_meta()) + 10;
    for (int k = 0; k < nt; k++) {
        ocg_mtab *t = &e->tab[e->ntab];
        size_t s = lead + rts[k].start, end = s + rts[k].len;
        int i0 = -1, i1 = -1;
        for (int i = last_line + 1; i < nl; i++)
            if (ln[i].off < end && ln[i].off + ln[i].len > s) { if (i0 < 0) i0 = i; i1 = i; }
        if (i0 < 0) break;            /* past the lines a layout reports: left as it is */
        /* A blank line either side is the gap a table is written with; the
         * grid's margin is that gap, and both together read as a hole. */
        if (i0 - 1 > last_line && line_blank(b, blen, &ln[i0 - 1])) i0--;
        if (i1 + 1 < nl && ln[i1 + 1].off >= end && line_blank(b, blen, &ln[i1 + 1])) i1++;
        last_line = i1;
        t->rt = rts[k];
        t->rt.start = s;
        t->band0 = ln[i0].y;
        t->band1 = ln[i1].y + ln[i1].height;
        e->ntab++;

        uint8_t cols = t->rt.cols, hdr = t->rt.header ? 1 : 0;
        uint32_t body_rows = t->rt.rows;
        if (body_rows > OCG_MTAB_ROWS) body_rows = OCG_MTAB_ROWS;
        int fit = budget / (cols ? cols : 1) - hdr;
        if (fit < 0) fit = 0;
        if (body_rows > (uint32_t)fit) body_rows = (uint32_t)fit;
        t->more = t->rt.rows - body_rows;
        t->nrows = hdr + body_rows;
        budget -= (int)(t->nrows * cols);
        t->cell = calloc((size_t)t->nrows * cols + 1, sizeof *t->cell);
        t->rowy = calloc((size_t)t->nrows + 1, sizeof *t->rowy);
        if (!t->cell || !t->rowy) {
            free(t->cell); free(t->rowy);
            t->cell = NULL; t->rowy = NULL;
            t->nrows = 0; t->more = t->rt.rows;
        }

        /* The cells, each measured unwrapped: a column is as wide as its
         * widest line, within the bounds. */
        float natw[OCT_RT_TABLE_MAX_COLS] = { 0 };
        oct_rt_rowit it;
        oct_rt_cell cells[OCT_RT_TABLE_MAX_COLS];
        uint32_t rr, r = 0;
        oct_rt_rows_begin(&it, b + lead, blen - lead, &rts[k]);
        while (r < t->nrows && oct_rt_row_next(&it, cells, &rr)) {
            if (rr == 0 && !hdr) continue;
            for (uint8_t c = 0; c < cols; c++) {
                ocg_mcell *cl = &t->cell[r * cols + c];
                cl->start = lead + cells[c].start;
                cl->len = cells[c].len;
                if (cl->len > OCG_MCELL_BYTES) {
                    cl->len = OCG_MCELL_BYTES;
                    while (cl->len && ((unsigned char)b[cl->start + cl->len] & 0xC0) == 0x80) cl->len--;
                }
                /* This cell's spoilers. The bound above may fall inside one, whose
                 * closer is then not laid out: it stays covered up to the bound. */
                while (svi < nsv && sv[svi].start < cells[c].start) svi++;
                size_t sv0 = svi;
                while (svi < nsv && sv[svi].start < cells[c].start + cells[c].len) svi++;
                if (svi > sv0 && (cl->spl = calloc(svi - sv0, sizeof *cl->spl)) == NULL) {
                    cl->len = lead + sv[sv0].start - cl->start;   /* shows less, never more */
                } else {
                    for (size_t q = sv0; q < svi && lead + sv[q].start - cl->start < cl->len; q++) {
                        ocg_mcspl *s = &cl->spl[cl->nspl++];
                        s->k = (int)q;
                        s->shown = ocg_msgtext_spoiler_shown(e->mid, (int)q);
                        s->start = lead + sv[q].start - cl->start;
                        s->len = sv[q].len;
                        s->hidden = lead + sv[q].hidden - cl->start;
                        s->hidden_len = sv[q].hidden_len;
                        if (s->start + s->len > cl->len) {
                            s->len = cl->len - s->start;
                            if (s->hidden > cl->len) s->hidden = cl->len;
                            s->hidden_len = cl->len - s->hidden;
                        }
                    }
                }
                if (!cl->len) continue;
                cl->lay = tcell_lay(cl, b, 100000.0f, ST_ALIGN_LEFT, hdr && rr == 0);
                if (cl->lay && cl->w > natw[c]) natw[c] = cl->w;
                /* Room for what its cover says, the same whether it is covered
                 * or not, so a reveal does not move the column. */
                if (cl->nspl && natw[c] < spl_minw) natw[c] = spl_minw;
            }
            r++;
        }
        float x = 0;
        for (uint8_t c = 0; c < cols; c++) {
            float iw = natw[c] < TAB_MINW ? TAB_MINW : natw[c] > TAB_MAXW ? TAB_MAXW : natw[c];
            t->colx[c] = x;
            x += iw + 2 * TAB_PX;
        }
        t->colx[cols] = x;
        /* Again at the column's width where it wraps or is aligned: the
         * layout does both, so a centred line of a wrapped cell is centred. */
        float y = 0;
        for (r = 0; r < t->nrows; r++) {
            float rh = ocg_draw_body()->line_h;
            for (uint8_t c = 0; c < cols; c++) {
                ocg_mcell *cl = &t->cell[r * cols + c];
                float iw = t->colx[c + 1] - t->colx[c] - 2 * TAB_PX;
                int al = t->rt.align[c] == OCT_RT_ALIGN_CENTER ? ST_ALIGN_CENTER
                       : t->rt.align[c] == OCT_RT_ALIGN_RIGHT  ? ST_ALIGN_RIGHT : ST_ALIGN_LEFT;
                if (cl->lay && (cl->w > iw + 0.5f || al != ST_ALIGN_LEFT)) {
                    st_layout_destroy(cl->lay);
                    cl->lay = tcell_lay(cl, b, iw, al, hdr && r == 0);
                }
                if (cl->lay && cl->h > rh) rh = cl->h;
            }
            t->rowy[r] = y;
            y += rh + 2 * TAB_PY;
        }
        if (t->rowy) t->rowy[t->nrows] = y;
        t->w = x;
        t->h = y + (t->more ? OCG_LINE_H + 2 * TAB_PY : 0);
        t->seg_h = 2 * OCG_TAB_GAP + t->h + (t->w > cw + 0.5f ? TAB_SB : 0);
        t->top = t->band0 + d;
        d += t->seg_h - (t->band1 - t->band0);
    }
    free(ln);
    free(sv);
    return d;
}

void ocg_msgtext_mlay_drop_all(void) {
    for (int i = 0; i < MLAY_CACHE; i++) mlay_drop(&g_mlay[i]);
    for (int i = 0; i < TGRID_CACHE; i++) tgrid_drop(&g_tgrid[i]);
}

/* The grids for body layout `e` (message e->mid, signature `sig`): borrowed
 * from g_tgrid when they were built for the same body at the same width, else
 * built (mtab_build) and kept there. Returns what mtab_build does. */
static float mtab_attach(ocg_mlay_ent *e, uint64_t sig, const char *b, size_t blen, size_t lead,
                         const oct_rt_table *rts, int nt, st_layout *lay, float cw) {
    tgrid_ent *best = NULL;
    for (int i = 0; i < TGRID_CACHE; i++) {
        tgrid_ent *g = &g_tgrid[i];
        if (g->tab && g->mid == e->mid && g->sig == sig && g->cw == cw && g->gen == ocg_draw_txt_gen()) {
            g->stamp = ++g_tgrid_stamp;
            e->tab = g->tab; e->ntab = g->ntab;
            return g->dh;
        }
    }
    for (int i = 0; i < TGRID_CACHE && !best; i++)
        if (!g_tgrid[i].tab || g_tgrid[i].gen != ocg_draw_txt_gen()) best = &g_tgrid[i];
    if (!best) {
        best = &g_tgrid[0];
        for (int i = 1; i < TGRID_CACHE; i++) if (g_tgrid[i].stamp < best->stamp) best = &g_tgrid[i];
    }
    tgrid_drop(best);
    float dh = mtab_build(e, b, blen, lead, rts, nt, lay, cw);
    if (!e->tab) return dh;
    best->mid = e->mid; best->sig = sig; best->cw = cw; best->dh = dh;
    best->gen = ocg_draw_txt_gen(); best->stamp = ++g_tgrid_stamp;
    best->tab = e->tab; best->ntab = e->ntab;
    return dh;
}

int ocg_msgtext_in_tables(const oct_rt_table *t, int nt, size_t pos) {
    for (int k = 0; k < nt; k++)
        if (pos >= t[k].start && pos < t[k].start + t[k].len) return 1;
    return 0;
}

/* Where a long body is cut (CLIENT.md "Long messages"): the start of its line
 * COLLAPSE_SHOW + 1 as it wraps at `cw`, when it runs past COLLAPSE_LINES lines
 * or COLLAPSE_CHARS characters, into *cut, and 1; else 0. Measured on the text
 * as written. A cut that would fall inside a table falls before it instead, so
 * no table shows as its source: a body that starts with one shows nothing
 * until it is opened (*cut 0). */
static int long_cut(const char *b, size_t blen, float cw, size_t *cut_out) {
    size_t chars = 0;
    for (size_t i = 0; i < blen; i++) if (((unsigned char)b[i] & 0xC0) != 0x80) chars++;
    size_t nl = 0;
    for (size_t i = 0; i < blen; i++) if (b[i] == '\n') nl++;
    if (chars <= COLLAPSE_CHARS && nl + 1 <= COLLAPSE_SHOW) return 0;   /* cannot be long */
    st_layout *l = st_layout_create(ocg_draw_st(), ocg_draw_body()->f, b, blen, cw, 4000.0f, ST_ALIGN_LEFT);
    if (!l) return 0;
    st_line ln[COLLAPSE_SHOW + 1];
    st_metrics mt;
    st_layout_metrics(l, &mt);
    int n = st_layout_lines(l, ln, COLLAPSE_SHOW + 1);
    st_layout_destroy(l);
    if (mt.lines <= COLLAPSE_LINES && chars <= COLLAPSE_CHARS) return 0;
    if (n <= COLLAPSE_SHOW) return 0;
    size_t cut = ln[COLLAPSE_SHOW].off;
    if (memchr(b, '|', cut)) {
        size_t nt = oct_rt_tables(b, blen, NULL, 0);
        oct_rt_table *t = nt ? malloc(nt * sizeof *t) : NULL;
        if (nt && t) {
            nt = oct_rt_tables(b, blen, t, nt);
            for (size_t k = 0; k < nt; k++)
                if (cut > t[k].start && cut < t[k].start + t[k].len) { cut = t[k].start; break; }
        }
        free(t);
    }
    while (cut > 0 && (b[cut - 1] == '\n' || b[cut - 1] == '\r')) cut--;
    *cut_out = cut;
    return 1;
}

/* The body cut at `cut`, into `out` (OCW_MAX_BODY_SIZE + 8 bytes), and its length.
 * A cut inside a spoiler would leave its fence or its `>!` unclosed, and what
 * they hide would read as text; so there the spoiler is closed where the cut
 * falls, and stays covered (MARKDOWN.md §1d). `lead` is where the author's text
 * starts, past an action's name. */
static size_t cut_body(const char *b, size_t blen, size_t lead, size_t cut, char *out) {
    size_t ns = oct_rt_spoilers(b + lead, blen - lead, NULL, 0), hit = ns;
    oct_rt_spoiler *sv = ns ? malloc(ns * sizeof *sv) : NULL;
    if (ns && !sv) return memcpy(out, b, lead), lead;   /* shows less, never more */
    if (ns) ns = oct_rt_spoilers(b + lead, blen - lead, sv, ns);
    for (size_t k = 0; k < ns; k++)
        if (cut > lead + sv[k].start && cut < lead + sv[k].start + sv[k].len) { hit = k; break; }
    if (hit >= ns) { free(sv); memcpy(out, b, cut); return cut; }
    const oct_rt_spoiler s = sv[hit];
    size_t start = lead + s.start, hid0 = lead + s.hidden, hid1 = hid0 + s.hidden_len, end = start + s.len, n;
    const char *close = s.block ? "\n```" : "!<";
    if (cut >= hid1) {                          /* in its closing delimiter: the whole of it */
        n = end <= OCW_MAX_BODY_SIZE ? end : start;
        memcpy(out, b, n);
        free(sv);
        return n;
    }
    if (cut <= hid0 && s.block) {               /* in its opening line: its first hidden line, covered */
        const char *nl = memchr(b + hid0, '\n', hid1 - hid0);
        cut = nl ? (size_t)(nl - b) : hid1;
    }
    n = cut;
    while (n > hid0 && (b[n - 1] == '\n' || b[n - 1] == '\r' || b[n - 1] == ' ' || b[n - 1] == '\t')) n--;
    if (n > hid0) {
        memcpy(out, b, n);
        memcpy(out + n, close, strlen(close));
        n += strlen(close);
        /* Closed as the scanner reads it, or not kept at all. */
        oct_rt_spoiler *again = malloc((hit + 1) * sizeof *again);
        int ok = again && oct_rt_spoilers(out + lead, n - lead, again, hit + 1) == hit + 1 &&
                 again[hit].start == s.start && again[hit].hidden == s.hidden;
        free(again);
        if (ok) { free(sv); return n; }
    }
    /* Otherwise the cut goes back to where the spoiler starts, leaving it for
     * Show more to open. */
    memcpy(out, b, start);
    free(sv);
    return start;
}

/* The time tokens in the cells of `b`'s tables that are not drawn as grids
 * (`rts`, `nt`): those past OCG_MTAB_MAX, laid out as text like the rest of the body.
 * Each is a box and a tip as a token anywhere else is (MARKDOWN.md §1c). A
 * malloc'd list in *out, offsets into `b`; returns how many, 0 on none or no
 * memory, when they show as typed. */
static size_t text_table_times(const char *b, size_t blen, const oct_rt_table *rts, int nt, oct_rt_span **out) {
    size_t ntab, n = 0, cap = 0;
    oct_rt_table *t;
    oct_rt_span *v = NULL;
    *out = NULL;
    if (!memchr(b, '|', blen) || !strstr(b, "<time:")) return 0;
    ntab = oct_rt_tables(b, blen, NULL, 0);
    if (ntab <= (size_t)nt) return 0;
    t = malloc(ntab * sizeof *t);
    if (!t) return 0;
    ntab = oct_rt_tables(b, blen, t, ntab);
    for (size_t q = 0; q < ntab; q++) {
        int grid = 0;
        for (int k = 0; k < nt && !grid; k++) grid = rts[k].start == t[q].start;
        if (grid) continue;
        oct_rt_rowit it;
        oct_rt_cell cells[OCT_RT_TABLE_MAX_COLS];
        uint32_t row;
        oct_rt_rows_begin(&it, b, blen, &t[q]);
        while (oct_rt_row_next(&it, cells, &row)) {
            for (uint8_t c = 0; c < t[q].cols; c++) {
                oct_rt_span cs[32];
                if (!cells[c].len || !memchr(b + cells[c].start, '<', cells[c].len)) continue;
                size_t m = oct_rt_scan_cell(b, cells[c].start, cells[c].len, cs, 32);
                if (m > 32) m = 32;
                for (size_t i = 0; i < m; i++) {
                    if (cs[i].style != OCT_RT_TIME) continue;
                    if (n == cap) {
                        size_t nc = cap ? cap * 2 : 16;
                        oct_rt_span *g = realloc(v, nc * sizeof *g);
                        if (!g) { free(v); free(t); return 0; }
                        v = g; cap = nc;
                    }
                    v[n++] = cs[i];
                }
            }
        }
    }
    free(t);
    *out = v;
    return n;
}

ocg_mlay_ent *ocg_msgtext_body_layout(const oca_msg *msg, float cw) {
    uint64_t sig = mlay_sig(msg);
    unsigned slot = (unsigned)(msg->message_id % MLAY_CACHE);
    ocg_mlay_ent *best = &g_mlay[slot];
    for (unsigned i = 0; i < 8; i++) {
        ocg_mlay_ent *e = &g_mlay[(slot + i) % MLAY_CACHE];
        if (e->mid == msg->message_id && e->sig == sig && e->gen == ocg_draw_txt_gen() &&
            e->cw == cw && e->lay) {
            e->stamp = ++g_mlay_stamp;
            return e;
        }
        if (!e->lay || e->gen != ocg_draw_txt_gen()) { best = e; break; }
        if (e->stamp < best->stamp) best = e;
    }
    mlay_drop(best);

    const char *b = ocg_msgtext_body_text(msg);
    size_t blen = strlen(b);
    /* Emoji as their names (the preference): the author's text, past an
     * action's name, rewritten before anything below measures it. */
    static char emobuf[3 * OCW_MAX_BODY_SIZE + 8];
    if (g_pref_emoji_text && !msg->deleted && ocg_msgtext_msg_has_body(msg)) {
        size_t l0 = ocg_msgtext_body_lead(msg);
        if (l0 > blen) l0 = blen;
        memcpy(emobuf, b, l0);
        size_t w = oca_emoji_text(b + l0, blen - l0, emobuf + l0, sizeof emobuf - l0);
        b = emobuf;
        blen = l0 + w;
    }
    /* Cut short (CLIENT.md "Long messages"): folded away, to its first line;
     * long, to its first COLLAPSE_SHOW. What is laid out is the prefix, so
     * every offset below means what it did. */
    static char cutbuf[OCW_MAX_BODY_SIZE + 8];
    int cutkind = 0;
    /* A person this reader muted: folded to one line saying so, whatever it
     * says, until revealed -- one message at a time, here alone (OCW_MSG_MUTED_USERS). */
    const oca_model *mm = ocg_ui_model();
    if (!msg->deleted && ocg_msgtext_msg_has_body(msg) && !msg_expanded(msg->message_id) &&
        mm && oca_model_is_muted_user(mm, msg->author_id)) {
        snprintf(cutbuf, sizeof cutbuf, "Message from a muted person");
        b = cutbuf;
        blen = strlen(cutbuf);
        cutkind = 3;
    }
    if (!cutkind && !msg->deleted && ocg_msgtext_msg_has_body(msg) && !msg_expanded(msg->message_id)) {
        size_t cut = 0, lead0 = ocg_msgtext_body_lead(msg);
        if (msg->collapsed) {
            const char *nl = memchr(b + lead0, '\n', blen - lead0);
            cut = nl ? (size_t)(nl - b) : blen;
            cutkind = 1;
        } else if (long_cut(b, blen, cw, &cut)) {
            cutkind = 2;
        }
        if (cutkind && cut <= OCW_MAX_BODY_SIZE) {
            blen = cut_body(b, blen, lead0, cut, cutbuf);
            cutbuf[blen] = '\0';
            b = cutbuf;
        } else cutkind = 0;
    }
    /* The tables (MARKDOWN.md §1a), found before the layout is: their bytes
     * are laid out as one run of hidden filler, the same length, so the band
     * they leave is a line or so whatever the table's size -- a hidden byte
     * still takes part in line breaking, and a table's own newlines would
     * otherwise each leave an empty line behind. */
    oct_rt_table rts[OCG_MTAB_MAX];
    int nt = 0;
    size_t tlead = cutkind == 3 ? 0 : ocg_msgtext_body_lead(msg);   /* the muted line has no lead */
    if (tlead > blen) tlead = blen;
    /* The spoilers (MARKDOWN.md §1d), every one of them, offsets past the lead. */
    oct_rt_spoiler *spv = NULL;
    size_t nspv = msg->deleted ? 0 : oct_rt_spoilers(b + tlead, blen - tlead, NULL, 0);
    if (nspv) {
        spv = malloc(nspv * sizeof *spv);
        if (!spv) return NULL;
        nspv = oct_rt_spoilers(b + tlead, blen - tlead, spv, nspv);
    }
    if (!msg->deleted && memchr(b + tlead, '|', blen - tlead)) {
        size_t k = oct_rt_tables(b + tlead, blen - tlead, rts, OCG_MTAB_MAX);
        nt = (int)(k > OCG_MTAB_MAX ? OCG_MTAB_MAX : k);
        nt = ocg_msgtext_tables_uncovered(msg->message_id, spv, nspv, rts, nt);
    }
    /* The faint inline "(edited)" flows after the last word instead of
     * colliding with a header line that grouped messages don't have. */
    char *own = NULL;
    size_t total = blen;
    const char *text = b;
    size_t edit_at = 0, edit_len = 0;
    int edited = msg->edited && !msg->deleted;
    static const char *const MORE[4] = { "", "  \xE2\x80\xA6 Show message", "\nShow more", "  \xE2\x80\xA6 Show message" };
    size_t more_at = 0, more_len = cutkind ? strlen(MORE[cutkind]) : 0;
    if (edited || nt || cutkind) {
        own = malloc(blen + 16 + 32);
        if (!own) { free(spv); return NULL; }
        memcpy(own, b, blen);
        for (int k = 0; k < nt; k++) memset(own + tlead + rts[k].start, 'x', rts[k].len);
        if (edited) {
            /* After a table that ends the body it goes on a line of its own,
             * or it would sit in the table's band and never be drawn. */
            if (nt && tlead + rts[nt - 1].start + rts[nt - 1].len >= blen) own[total++] = '\n';
            edit_at = total;
            edit_len = strlen("  (edited)");
            memcpy(own + total, "  (edited)", edit_len);
            total += edit_len;
        }
        if (cutkind) {
            if (nt && tlead + rts[nt - 1].start + rts[nt - 1].len >= blen && cutkind == 1) own[total++] = '\n';
            more_at = total;
            memcpy(own + total, MORE[cutkind], more_len);
            total += more_len;
        }
        own[total] = '\0';
        text = own;
    }
    st_layout *lay = st_layout_create(ocg_draw_st(), ocg_draw_body()->f, text, total, cw, 4000.0f,
                                      ST_ALIGN_LEFT);
    free(own);
    if (!lay) { free(spv); return NULL; }
    if (edit_len)
        st_range_color(lay, edit_at, edit_len, OCG_COL_FAINT, 1.0f);
    if (more_len) {
        st_range_color(lay, more_at, more_len, OCG_COL_ACCENT, 1.0f);
        st_range_weight(lay, more_at, more_len, 600);
    }
    for (int k = 0; k < nt; k++) st_range_hide(lay, tlead + rts[k].start, rts[k].len);
    /* Nothing but emoji, 1 to 23 of them: twice the size (the "(edited)" after
     * them stays as it is). Not an action, a cut or a muted fold. */
    if (!msg->deleted && !cutkind && !g_pref_emoji_text && ocg_msgtext_body_lead(msg) == 0 &&
        oca_emoji_only(b, blen) > 0)
        st_range_size(lay, 0, blen, ocg_draw_body()->size * 2.0f);
    if (!msg->deleted) {
        /* An action (REQ-058) reads "<name> <text>": the name is bold, and the
         * markup scanners below see only the author's text, past it -- `lead`
         * is that one offset, added wherever a span lands in the layout. */
        size_t lead = cutkind == 3 ? 0 : ocg_msgtext_body_lead(msg);
        if (lead > blen) lead = blen;
        if (lead) st_range_weight(lay, 0, lead - 1, 700);
        if (cutkind == 3) st_range_color(lay, 0, blen, OCG_COL_FAINT, 1.0f);   /* the muted line */
        const char *ab = b;
        b += lead;
        blen -= lead;
        /* Formatting first (REQ-220), so a @mention inside *bold* still ends
         * up with the accent rather than the delimiter's faint colour. */
        ocg_msgtext_apply_richtext(lay, b, blen, 0, lead);
        /* @mentions (REQ-221) — the daemon's own scanner, byte offsets. */
        oct_mention mm[OCT_MENTION_MAX];
        size_t nm = oct_mention_scan(b, blen, mm, OCT_MENTION_MAX);
        if (nm > OCT_MENTION_MAX) nm = OCT_MENTION_MAX;
        for (size_t i = 0; i < nm; i++) {
            if (ocg_msgtext_in_tables(rts, nt, mm[i].start)) continue;   /* the grid styles its own */
            st_range_color(lay, lead + mm[i].start, mm[i].len, OCG_COL_ACCENT, 1.0f);
            st_range_weight(lay, lead + mm[i].start, mm[i].len, 600);
        }
        /* #channel references (libs/octext/src/oct/mention.h). Styled like a mention, and for
         * the same reason -- it is a reference to something in the workspace,
         * not prose -- but ONLY when it resolves: an unresolvable one is left
         * plain so that what looks like a link is one. */
        oct_chanref cr[OCT_CHANREF_MAX];
        size_t ncr = oct_chanref_scan(b, blen, cr, OCT_CHANREF_MAX);
        if (ncr > OCT_CHANREF_MAX) ncr = OCT_CHANREF_MAX;
        for (size_t i = 0; i < ncr; i++) {
            if (ocg_msgtext_pos_in_link(b, blen, cr[i].start) || ocg_msgtext_in_tables(rts, nt, cr[i].start)) continue;
            if (!ocg_msgtext_chanref_resolve(cr[i].name)) continue;
            st_range_color(lay, lead + cr[i].start, cr[i].len, OCG_COL_ACCENT, 1.0f);
            st_range_weight(lay, lead + cr[i].start, cr[i].len, 600);
        }
        /* My keywords (REQ-135), through the daemon's matcher (ARCH-103). */
        const oca_model *km = ocg_ui_model();
        for (uint8_t k = 0; km && k < km->n_kw_terms && blen; k++) {
            size_t off = 0;
            while (off < blen) {
                size_t hs = 0, hl = 0;
                if (!oct_keyword_match(b + off, blen - off, km->kw_terms[k], &hs, &hl)) break;
                size_t at = off + hs;
                if (!ocg_msgtext_in_tables(rts, nt, at)) {
                    st_range_color(lay, lead + at, hl, OCG_COL_ACCENT, 1.0f);
                    st_range_weight(lay, lead + at, hl, 600);
                }
                off = at + (hl ? hl : 1);
            }
        }
        /* Spoilers (MARKDOWN.md §1d), last, over every colour above: a covered
         * one's text takes the cover's colour, so that its edges do not show
         * round the cover drawn over it -- not a mention's accent, not a
         * keyword's. Their delimiters go too, past the spans the scan above
         * keeps. */
        if (nspv) {
            best->spl = calloc(nspv, sizeof *best->spl);
            if (!best->spl) { free(spv); st_layout_destroy(lay); return NULL; }
        }
        best->nspl = 0;
        for (size_t k = 0; k < nspv; k++) {
            /* One in a cell of a grid is the grid's (mtab_build), and its bytes
             * are hidden with the table's. One in a table that is not drawn
             * as a grid, past OCG_MTAB_MAX, is text like any other, and covered. */
            if (spv[k].cell && ocg_msgtext_in_tables(rts, nt, spv[k].start)) { best->nspl++; continue; }
            st_range_hide(lay, lead + spv[k].start, spv[k].hidden - spv[k].start);
            st_range_hide(lay, lead + spv[k].hidden + spv[k].hidden_len, spv[k].start + spv[k].len - spv[k].hidden - spv[k].hidden_len);
            int shown = ocg_msgtext_spoiler_shown(msg->message_id, (int)k);
            if (!shown && spv[k].hidden_len)
                st_range_color(lay, lead + spv[k].hidden, spv[k].hidden_len, OCG_COL_MUTED, 1.0f);
            best->spl[k].shown = shown;
            best->spl[k].label = lead + spv[k].label; best->spl[k].label_len = spv[k].label_len;
            best->nspl++;
        }
        /* Custom emoji reserve REAL boxes in the flow (ARCH-106), and time
         * tokens (MARKDOWN.md §1c) boxes as wide as their text in this reader's
         * zone: every one of them (ibox_place). The draw pass composites the
         * images, and writes the times, at the rects the layout reports. */
        int ne = ocg_emoji_runs(b, NULL, 0), nsrc = 0;
        ocg_emoji_run *runs = ne ? malloc((size_t)ne * sizeof *runs) : NULL;
        if (runs) { int got = ocg_emoji_runs(b, runs, ne); if (got < ne) ne = got; }
        else ne = 0;
        oct_rt_span tstack[OCT_RT_MAX], *tsp = tstack;
        /* Only when a time, a formula, a long link or a colour may be there: a scan per body otherwise. */
        size_t nts = (strstr(b, "<time:") || strstr(b, "$$") || memchr(b, '#', blen) || (g_pref_short_links && strstr(b, "http"))) ? oct_rt_scan(b, blen, tstack, OCT_RT_MAX) : 0;
        if (nts > OCT_RT_MAX) {
            oct_rt_span *all = malloc(nts * sizeof *all);
            if (all) { tsp = all; nts = oct_rt_scan(b, blen, all, nts); }
            else nts = OCT_RT_MAX;          /* past these, a token shows as typed */
        }
        oct_rt_span *ttk = NULL;
        size_t ntt = text_table_times(b, blen, rts, nt, &ttk);
        ibox_src *src = (ne || nts || ntt) ? malloc(((size_t)ne + 2 * nts + ntt) * sizeof *src) : NULL;
        for (int i = 0; src && i < ne; i++) {
            /* Not inside a table, where a box would reserve space in its band,
             * nor in a covered spoiler, where its picture would show through. */
            int hid = ocg_msgtext_in_tables(rts, nt, runs[i].at);
            for (size_t k = 0; k < nspv && !hid; k++)
                hid = !best->spl[k].shown && runs[i].at >= spv[k].hidden && runs[i].at < spv[k].hidden + spv[k].hidden_len;
            if (!hid) src[nsrc++] = (ibox_src){ lead + runs[i].at, runs[i].len, runs[i].aid, 0, NULL, 0, 0, 0, 0 };
        }
        /* Formulas (MARKDOWN.md §1f), each laid out at the text's size; one
         * outside the subset keeps its source, in the code font. Not in a
         * table, nor in a covered spoiler, as above. */
        for (size_t i = 0; src && i < nts; i++) {
            if (tsp[i].style != OCT_RT_MATH && tsp[i].style != OCT_RT_MATHBLOCK) continue;
            int hid = ocg_msgtext_in_tables(rts, nt, tsp[i].start);
            for (size_t k = 0; k < nspv && !hid; k++)
                hid = !best->spl[k].shown && tsp[i].start >= spv[k].hidden && tsp[i].start < spv[k].hidden + spv[k].hidden_len;
            if (hid) continue;
            oct_math_box *mb = malloc(sizeof *mb);
            int display = tsp[i].style == OCT_RT_MATHBLOCK;
            if (!mb) continue;
            if (!oct_math_layout(b + tsp[i].start, tsp[i].len, ocg_draw_body()->size, display, ocg_draw_math_measure, NULL, mb)) {
                free(mb);
                continue;
            }
            src[nsrc++] = (ibox_src){ lead + tsp[i].start, tsp[i].len, 0, 0, mb, display, cw, 0, 0 };
        }
        for (size_t i = 0; src && i < nts; i++) {
            int64_t ms = 0;
            if (tsp[i].style != OCT_RT_TIME || ocg_msgtext_in_tables(rts, nt, tsp[i].start) ||
                !oct_rt_time_value(b, blen, &tsp[i], &ms)) continue;
            src[nsrc++] = (ibox_src){ lead + tsp[i].start, tsp[i].len, 0, ms, NULL, 0, 0, 0, 0 };
        }
        /* A long bare link, shortened: its end a box the draw pass writes "…"
         * in. The bytes stay where they are, so selecting, copying and
         * pressing the link read the whole address. Not in a table or under a
         * covered spoiler, as for the other boxes. */
        for (size_t i = 0; src && g_pref_short_links && i < nts; i++) {
            if (tsp[i].style != OCT_RT_LINK || tsp[i].len <= OCG_MSGTEXT_SHORT_LINK) continue;
            size_t cut = tsp[i].start + OCG_MSGTEXT_SHORT_LINK - 1;
            if (((unsigned char)b[cut] & 0xC0) == 0x80 || ocg_msgtext_in_tables(rts, nt, tsp[i].start)) continue;
            int hid = 0;
            for (size_t k = 0; k < nspv && !hid; k++)
                hid = !best->spl[k].shown && tsp[i].start >= spv[k].hidden && tsp[i].start < spv[k].hidden + spv[k].hidden_len;
            if (!hid) src[nsrc++] = (ibox_src){ lead + cut, tsp[i].start + tsp[i].len - cut, 0, 0, NULL, 0, 0, 1, 0 };
        }
        /* A colour's swatch, over its `#` (MARKDOWN.md §1g); not in a table, nor
         * in a covered spoiler, where it would show through. */
        for (size_t i = 0; src && i < nts; i++) {
            uint32_t rgb = 0;
            if (tsp[i].style != OCT_RT_COLOR || ocg_msgtext_in_tables(rts, nt, tsp[i].start) ||
                !oct_rt_color_value(b, blen, &tsp[i], &rgb)) continue;
            int hid = 0;
            for (size_t k = 0; k < nspv && !hid; k++)
                hid = !best->spl[k].shown && tsp[i].start >= spv[k].hidden && tsp[i].start < spv[k].hidden + spv[k].hidden_len;
            if (!hid) src[nsrc++] = (ibox_src){ lead + tsp[i].start, 1, 0, 0, NULL, 0, 0, 0, OCG_IBOX_COLOR | rgb };
        }
        /* In a table drawn as text, past OCG_MTAB_MAX: as in the body, unless a
         * covered spoiler hides it, where its box would show through. */
        for (size_t i = 0; src && i < ntt; i++) {
            int64_t ms = 0;
            int hid = 0;
            for (size_t k = 0; k < nspv && !hid; k++)
                hid = !best->spl[k].shown && ttk[i].start >= spv[k].hidden && ttk[i].start < spv[k].hidden + spv[k].hidden_len;
            if (hid || !oct_rt_time_value(b, blen, &ttk[i], &ms)) continue;
            src[nsrc++] = (ibox_src){ lead + ttk[i].start, ttk[i].len, 0, ms, NULL, 0, 0, 0, 0 };
        }
        free(ttk);
        best->nbox = ibox_place(lay, src, nsrc, &best->box);
        free(src);
        free(runs);
        if (tsp != tstack) free(tsp);
        b = ab;                 /* the whole line again, for what follows */
        blen += lead;
    }

    st_metrics m;
    st_layout_metrics(lay, &m);
    /* Where each spoiler's hidden lines landed, all of them: the cover is drawn
     * there. As many as the text wraps to, so the rects are asked for by lines. */
    if (best->nspl) {
        st_line *ln = malloc(((size_t)m.lines + 1) * sizeof *ln);
        int nl = ln ? st_layout_lines(lay, ln, m.lines + 1) : 0, i0 = 0;
        for (int k = 0; k < best->nspl; k++) {
            if (!spv[k].hidden_len || (spv[k].cell && ocg_msgtext_in_tables(rts, nt, spv[k].start))) continue;
            size_t at = tlead + spv[k].hidden, end = at + spv[k].hidden_len;
            int cap = 1;
            while (i0 < nl && ln[i0].off + ln[i0].len <= at) i0++;
            for (int i = i0; i < nl && ln[i].off < end; i++) cap++;
            best->spl[k].r = malloc((size_t)cap * sizeof *best->spl[k].r);
            if (!best->spl[k].r) continue;
            int c = st_hit_range(lay, at, spv[k].hidden_len, best->spl[k].r, cap);
            best->spl[k].nr = c > cap ? cap : c;
        }
        free(ln);
    }
    free(spv);
    best->cutkind = cutkind;
    memset(&best->edit_r, 0, sizeof best->edit_r);
    if (edit_len) {   /* the word alone, past the two spaces */
        st_rect er[2];
        if (st_hit_range(lay, edit_at + 2, edit_len - 2, er, 2) >= 1) best->edit_r = er[0];
    }
    if (more_len) {
        /* The words alone, past the newline or the ellipsis before them. */
        size_t skip = cutkind == 2 ? 1 : 6;   /* 1 and 3: past "  …" */
        st_rect mr[2];
        if (st_hit_range(lay, more_at + skip, more_len - skip, mr, 2) >= 1) best->more_r = mr[0];
    }

    /* Raster now, once; the texture is what frames blit. */
    st_draw(ocg_draw_st(), lay, 0, 0, msg->deleted ? OCG_COL_FAINT : OCG_COL_TEXT, 1.0f);
    best->mid = msg->message_id;
    best->sig = sig;
    best->cw = cw;
    best->gen = ocg_draw_txt_gen();
    best->stamp = ++g_mlay_stamp;
    best->lay = lay;
    best->tex = ocg_draw_cap_tex(); ocg_draw_cap_tex_set(NULL);
    best->pw = ocg_draw_cap_w(); best->ph = ocg_draw_cap_h();
    best->mh = m.h;
    best->blen = blen;
    if (nt) best->mh += mtab_attach(best, sig, b, blen, tlead, rts, nt, lay, cw);
    return best;
}

static float unfurl_card_h(const oca_msg_unfurl *u) {
    return OCG_UIS(12.0f) + OCG_LINE_H + ((u->descr && u->descr[0]) ? OCG_LINE_H : 0.0f);
}

static float forward_card_h(const oca_msg_forward *f) {
    return OCG_UIS(12.0f) + OCG_LINE_H * 2.0f + (f->n_attach ? OCG_LINE_H : 0.0f);
}

static float poll_card_h(const oca_poll_view *p) {
    return POLL_TOP + (float)p->n_options * (POLL_ROW_H + POLL_ROW_GAP) + OCG_LINE_H;
}

static float todo_card_h(const oca_todo_view *t) {
    return POLL_TOP + OCG_LINE_H + (float)t->total * TODO_ROW_H + OCG_LINE_H + OCG_UIS(4.0f);
}

static void todo_hit(ocg_rectf r, uint64_t mid, uint64_t cid, int task, const char *name) {
    {   /* As a control, named for what pressing it does: a task by its name and
         * state, Add a task, Rename. */
        char aid[64];
        if (task >= 0) snprintf(aid, sizeof aid, "todo.%llu.task.%d", (unsigned long long)mid, task);
        else snprintf(aid, sizeof aid, "todo.%llu.%s", (unsigned long long)mid, task == -1 ? "add" : "rename");
        ocg_draw_control(aid, name, r);
    }
    if (g_n_todohits >= (int)(sizeof g_todohits / sizeof g_todohits[0])) return;
    g_todohits[g_n_todohits].r = r; g_todohits[g_n_todohits].mid = mid;
    g_todohits[g_n_todohits].cid = cid; g_todohits[g_n_todohits].task = task;
    g_n_todohits++;
}

int ocg_msgtext_poll_closed(const oca_poll_view *p) {
    return p->close_at_ms && ocg_ui_wall_ms() >= p->close_at_ms;
}

int ocg_msgtext_poll_offered(const oca_model *m) {
    if (!m || !ocg_ui_sel() || !oca_model_has_capability(m, OCW_CAP_POLLS)) return 0;
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    return c && !c->e2e;
}

/* "3 votes · Multiple choice · Anonymous · Closes Tue 15:00". */
static void poll_footer(const oca_poll_view *p, char *out, size_t cap) {
    size_t n = (size_t)snprintf(out, cap, "%u vote%s", (unsigned)p->voters, p->voters == 1 ? "" : "s");
    if (n < cap && (p->flags & OCW_POLL_MULTI)) n += (size_t)snprintf(out + n, cap - n, " \xC2\xB7 Multiple choice");
    if (n < cap && (p->flags & OCW_POLL_ANONYMOUS)) n += (size_t)snprintf(out + n, cap - n, " \xC2\xB7 Anonymous");
    if (n < cap && p->close_at_ms) {
        if (ocg_msgtext_poll_closed(p)) { snprintf(out + n, cap - n, " \xC2\xB7 Closed"); return; }
        time_t t = (time_t)(p->close_at_ms / 1000);
        struct tm tv; char when[48] = "";
        if (ocs_localtime_r(&t, &tv))
            strftime(when, sizeof when, ocg_ui_pref_time24() ? "%a %d %b %H:%M" : "%a %d %b %I:%M %p", &tv);
        snprintf(out + n, cap - n, " \xC2\xB7 Closes %s", when);
    }
}

float ocg_msgtext_msg_height(const oca_msg *msg, float content_w, int grouped,
                        int next_grouped) {
    ocg_mlay_ent *layout = ocg_msgtext_body_layout(msg, content_w);
    float body_h = layout ? layout->mh : 18.0f;
    if (!ocg_msgtext_msg_has_body(msg)) body_h = 0.0f;   /* see ocg_msgtext_msg_has_body */

    int extra = 0;
    float thumbs = 0;
    if (msg->n_reactions) extra++;
    for (int i = 0; i < msg->n_attach; i++) {
        /* An image gets a thumbnail box instead of a text line — and the space
         * must be reserved whether or not the bitmap has arrived, or the
         * transcript jumps under the reader the moment one decodes. */
        if (is_snippet(&msg->attach[i]))
            thumbs += SNIP_CARD_H + 6.0f;         /* its title and first lines (REQ-226) */
        else if (is_clip(&msg->attach[i]))
            thumbs += CLIP_CARD_H + 6.0f;         /* its player (REQ-273) */
        else if (!msg->attach[i].reclaimed && (ocg_draw_mime_is_image(msg->attach[i].mime) || ocg_draw_mime_is_pdf(msg->attach[i].mime) || ocg_msgtext_is_video_msg(&msg->attach[i]))) {
            thumbs += THUMB_H + 6.0f + OCG_LINE_H;   /* + the filename's line, above or below it */
            /* A video message's transcript: its row, and its lines when open. */
            if (ocg_msgtext_is_video_msg(&msg->attach[i]) && msg->attach[i].transcript_id)
                thumbs += OCG_LINE_H * (float)(1 + ts_lines_shown(&msg->attach[i]));
        }
        else
            extra++;
    }
    if (msg->reply_count) thumbs += REPLY_ROW_H;
    for (int i = 0; i < msg->n_unfurls; i++)
        thumbs += unfurl_card_h(&msg->unfurls[i]) + UNFURL_GAP;
    if (msg->forward) thumbs += forward_card_h(msg->forward) + FWD_GAP;
    if (msg->poll) thumbs += poll_card_h(msg->poll) + POLL_GAP;
    if (msg->todo && !msg->deleted) thumbs += todo_card_h(msg->todo) + POLL_GAP;
    if (blocks_shown(msg))
        thumbs += ocg_blocks_layout(NULL, ocg_blocks_doc(msg->message_id, msg->blocks), msg->message_id, 0, 0, content_w) + BLOCKS_GAP;
    return MSG_PIN(msg) + MSG_BODY_DY(grouped) + body_h +
           (float)extra * OCG_LINE_H + thumbs + MSG_BOT(next_grouped);
}

float *ocg_msgtext_tscroll_ref(uint64_t mid, int idx, int make) {
    for (int i = 0; i < OCG_TSCROLL_N; i++)
        if (g_tscroll[i].mid == mid && g_tscroll[i].idx == idx) return &g_tscroll[i].x;
    if (!make) return NULL;
    unsigned k = g_tscroll_next++ % OCG_TSCROLL_N;
    g_tscroll[k].mid = mid; g_tscroll[k].idx = idx; g_tscroll[k].x = 0;
    return &g_tscroll[k].x;
}

static float tscroll_get(uint64_t mid, int idx) {
    float *p = ocg_msgtext_tscroll_ref(mid, idx, 0);
    return p ? *p : 0.0f;
}

/* A cell's spoilers that are shown, or that are not, its text at ox,oy in the
 * column [cx0, cx1): as the body's covers (spoiler_covers), kept to the column,
 * and a click's only where the grid's frame and the list show them. */
static void mcell_covers(ocg_gfx *rt, const oca_msg *msg, const ocg_mcell *cl, float ox, float oy,
                         float cx0, float cx1, ocg_rectf frame, ocg_rectf clip, int shown) {
    float capw = ocg_draw_text_width("Spoiler", ocg_draw_meta()) + 10;
    for (int k = 0; k < cl->nspl; k++) {
        const ocg_mcspl *s = &cl->spl[k];
        if (!s->shown != !shown) continue;
        ocg_rectf hit = ocg_draw_rf(0, 0, 0, 0);
        for (int q = 0; q < s->nr; q++) {
            ocg_rectf c = ocg_draw_rf(ox + s->r[q].x - 2, oy + s->r[q].y, ox + s->r[q].x + s->r[q].w + 2, oy + s->r[q].y + s->r[q].h);
            if (!q && !shown && c.right < c.left + capw) c.right = c.left + capw;
            /* A short one at a column's right edge grows to the left. */
            if (c.right > cx1 - 1) {
                c.left -= c.right - (cx1 - 1);
                c.right = cx1 - 1;
                if (c.left < cx0 + 1) c.left = cx0 + 1;
            }
            if (shown) ocg_draw_fill_round_a(rt, c, OCG_R_CONTROL, OCG_COL_MUTED, 0.16f);
            else       ocg_draw_fill_round(rt, c, OCG_R_CONTROL, OCG_COL_MUTED);
            if (!q && !shown) ocg_draw_text(rt, "Spoiler", ocg_draw_meta(), ocg_draw_rf(c.left + 4, c.top, c.right, c.bottom), OCG_COL_ON_ACCENT);
            if (!q) hit = c;
            else { if (c.left < hit.left) hit.left = c.left; if (c.right > hit.right) hit.right = c.right; hit.bottom = c.bottom; }
        }
        if (hit.left < frame.left) hit.left = frame.left;
        if (hit.right > frame.right) hit.right = frame.right;
        if (hit.top < clip.top) hit.top = clip.top;
        if (hit.bottom > clip.bottom) hit.bottom = clip.bottom;
        if (s->nr && hit.right > hit.left && hit.bottom > hit.top && g_n_splhits < OCG_SPL_HITS) {
            g_splhits[g_n_splhits].r = hit; g_splhits[g_n_splhits].mid = msg->message_id;
            g_splhits[g_n_splhits].k = s->k; g_splhits[g_n_splhits].shown = shown;
            g_splhits[g_n_splhits].lines = s->nr;
            g_n_splhits++;
        }
    }
}

void ocg_msgtext_mtab_draw(ocg_gfx *rt, const oca_msg *msg, ocg_mlay_ent *e, int k, float x, float y, float cw) {
    ocg_mtab *t = &e->tab[k];
    uint8_t cols = t->rt.cols;
    float vw = t->w < cw ? t->w : cw, max = t->w - vw;
    if (max < 0.5f) max = 0;
    float *sp = ocg_msgtext_tscroll_ref(msg->message_id, k, max > 0);
    float scroll = sp ? *sp : 0.0f;
    if (scroll > max) scroll = max;
    if (scroll < 0) scroll = 0;
    if (sp) *sp = scroll;
    float top = y + OCG_TAB_GAP, sc = ocg_gfx_scale(rt);
    ocg_rectf frame = ocg_draw_rf(x, top, x + vw, top + t->h);
    ocg_rectf clip = g_tab_clip.right > g_tab_clip.left ? g_tab_clip : frame;
    float gx = x - scroll, gbot = top + (t->rowy ? t->rowy[t->nrows] : 0);
    ocg_gfx_clip_push(rt, ocg_draw_gr(frame));
    if (t->rt.header && t->nrows && t->rowy) {
        /* Round at the frame's top corners only: the fill is clipped to the row. */
        ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(frame.left, top, frame.right, top + t->rowy[1])));
        ocg_draw_fill_round_a(rt, ocg_draw_rf(frame.left, top, frame.right, top + t->rowy[1] + 2 * OCG_R_CONTROL),
                     OCG_R_CONTROL, OCG_COL_TEXT, 0.06f);
        ocg_gfx_clip_pop(rt);
    }
    for (uint32_t r = 0; r < t->nrows && t->rowy; r++) {
        float ry0 = top + t->rowy[r], ry1 = top + t->rowy[r + 1];
        if (ry1 < clip.top || ry0 > clip.bottom) continue;
        for (uint8_t c = 0; c < cols; c++) {
            float cx0 = gx + t->colx[c], cx1 = gx + t->colx[c + 1];
            ocg_mcell *cl = &t->cell[r * cols + c];
            if (cx1 < frame.left || cx0 > frame.right || !cl->lay) continue;
            if (!cl->tex) {
                st_draw(ocg_draw_st(), cl->lay, 0, 0, OCG_COL_TEXT, 1.0f);
                cl->tex = ocg_draw_cap_tex(); ocg_draw_cap_tex_set(NULL);
                cl->pw = ocg_draw_cap_w(); cl->ph = ocg_draw_cap_h();
                cl->dx = ocg_draw_cap_dx(); cl->dy = ocg_draw_cap_dy();
            }
            float ox = cx0 + TAB_PX, oy = ry0 + TAB_PY;
            mcell_covers(rt, msg, cl, ox, oy, cx0, cx1, frame, clip, 1);
            if (cl->tex) {
                ocg_gfx_rect dst = { ox + cl->dx, oy + cl->dy, cl->pw / sc, cl->ph / sc };
                ocg_gfx_tex_draw(rt, cl->tex, dst, 0.0f, 1.0f);
            }
            for (int i = 0; i < cl->nbox; i++) {
                const st_rect *br = &cl->box[i].r;
                ocg_rectf box = ocg_draw_rf(ox + br->x, oy + br->y, ox + br->x + br->w, oy + br->y + br->h);
                if (!cl->box[i].aid) { time_box_draw(rt, msg, cl->box[i].ms, box); continue; }
                if (!ocg_draw_avatar_image(rt, cl->box[i].aid, box, 3.0f, 1)) {
                    ocg_draw_avatar_want(cl->box[i].aid);
                    ocg_draw_text(rt, ":…:", ocg_draw_meta(), box, OCG_COL_FAINT);
                }
            }
            mcell_covers(rt, msg, cl, ox, oy, cx0, cx1, frame, clip, 0);
        }
    }
    /* The rules: between rows, under the last when a "more" line follows, and
     * between columns down the rows that are drawn. */
    for (uint32_t r = 1; t->rowy && r <= t->nrows; r++) {
        if (r == t->nrows && !t->more) break;
        float ly = top + t->rowy[r];
        ocg_draw_fill(rt, ocg_draw_rf(frame.left, ly, frame.right, ly + 1), OCG_COL_BORDER);
    }
    for (uint8_t c = 1; c < cols; c++) {
        float lx = gx + t->colx[c];
        if (lx > frame.left && lx < frame.right) ocg_draw_fill(rt, ocg_draw_rf(lx, top, lx + 1, gbot), OCG_COL_BORDER);
    }
    if (t->more) {
        char more[64];
        snprintf(more, sizeof more, "+%u more row%s", (unsigned)t->more, t->more == 1 ? "" : "s");
        ocg_draw_text(rt, more, ocg_draw_meta(),
                  ocg_draw_rf(frame.left + TAB_PX, gbot + TAB_PY, frame.right - TAB_PX, frame.bottom - TAB_PY),
                  OCG_COL_MUTED);
    }
    ocg_gfx_clip_pop(rt);
    ocg_draw_stroke_round(rt, frame, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    if (max > 0) {
        /* The thumb is as wide as the share of the grid in view, and sits as
         * far along as the view does. */
        float sy = frame.bottom + OCG_UIS(4.0f), sh = OCG_UIS(4.0f);
        float tw = vw * vw / t->w;
        if (tw < OCG_UIS(24.0f)) tw = OCG_UIS(24.0f);
        float tx0 = frame.left + (vw - tw) * (scroll / max);
        ocg_draw_fill_round_a(rt, ocg_draw_rf(frame.left, sy, frame.right, sy + sh), OCG_R_PILL, OCG_COL_TEXT, 0.06f);
        ocg_draw_fill_round(rt, ocg_draw_rf(tx0, sy, tx0 + tw, sy + sh), OCG_R_PILL, OCG_COL_FAINT);
    }
    if (g_n_tabhits < OCG_TABHITS) {
        ocg_tabhit *h = &g_tabhits[g_n_tabhits++];
        h->mid = msg->message_id; h->idx = k; h->thr = g_tab_thr; h->cw = cw;
        h->frame = frame;
        h->vis = ocg_draw_rf(frame.left > clip.left ? frame.left : clip.left,
                    frame.top > clip.top ? frame.top : clip.top,
                    frame.right < clip.right ? frame.right : clip.right,
                    frame.bottom < clip.bottom ? frame.bottom : clip.bottom);
        if (h->vis.right <= h->vis.left || h->vis.bottom <= h->vis.top) h->vis = ocg_draw_rf(0, 0, 0, 0);
        h->scroll = scroll; h->max = max;
    }
}

/* The body of a message with tables: the text in slices between the bands,
 * each shifted down by what the grids above it added, and the grids in the
 * bands. `right` bounds the slices across. */
static void body_draw_split(ocg_gfx *rt, const oca_msg *msg, ocg_mlay_ent *e, float tx, float by,
                            float cw, float right) {
    float d = 0, sc = ocg_gfx_scale(rt);
    for (int k = 0; k <= e->ntab; k++) {
        float lo = k ? e->tab[k - 1].band1 : -1.0e5f, hi = k < e->ntab ? e->tab[k].band0 : 1.0e5f;
        if (hi > lo && e->tex) {
            ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(tx - OCG_UIS(20.0f), by + lo + d, right + OCG_UIS(20.0f), by + hi + d)));
            ocg_gfx_rect dst = { tx, by + d, e->pw / sc, e->ph / sc };
            ocg_gfx_tex_draw(rt, e->tex, dst, 0.0f, 1.0f);
            ocg_gfx_clip_pop(rt);
        }
        if (k < e->ntab) {
            ocg_msgtext_mtab_draw(rt, msg, e, k, tx, by + e->tab[k].top, cw);
            d += e->tab[k].seg_h - (e->tab[k].band1 - e->tab[k].band0);
        }
    }
}

static void time_hit_add(uint64_t mid, int64_t ms, ocg_rectf r) {
    if (g_n_timehits == g_timehits_cap) {
        int cap = g_timehits_cap ? g_timehits_cap * 2 : 64;
        struct timehit *g = realloc(g_timehits, (size_t)cap * sizeof *g);
        if (!g) return;
        g_timehits = g;
        g_timehits_cap = cap;
    }
    g_timehits[g_n_timehits].r = r; g_timehits[g_n_timehits].mid = mid;
    g_timehits[g_n_timehits].ms = ms; g_n_timehits++;
}

/* A time token (MARKDOWN.md §1c), in its box: its time in this reader's zone, in
 * the accent and dotted under, since hovering it says more (ocg_msgtext_time_tip_draw). */
static void time_box_draw(ocg_gfx *rt, const oca_msg *msg, int64_t ms, ocg_rectf box) {
    char tt[64];
    oca_model_time_text(ocg_ui_model(), ms, OCT_RT_TIME_SHORT, tt, sizeof tt);
    ocg_draw_text(rt, tt, ocg_draw_body(), box, OCG_COL_ACCENT);
    for (float dx = box.left; dx < box.right - 2; dx += 4)
        ocg_draw_fill(rt, ocg_draw_rf(dx, box.bottom - 2, dx + 2, box.bottom - 1), OCG_COL_ACCENT);
    time_hit_add(msg->message_id, ms, box);
}

/* A colour's swatch (MARKDOWN.md §1g), in its box: the square, ringed in the
 * text colour so a colour near the background still shows, then the `#`. */
static void swatch_box_draw(ocg_gfx *rt, const oca_msg *msg, uint32_t rgb, ocg_rectf box) {
    float sd = swatch_side();
    float top = (float)(int)(box.top + (box.bottom - box.top - sd) / 2.0f + 0.5f);
    ocg_rectf sq = ocg_draw_rf(box.left + 1.0f, top, box.left + 1.0f + sd, top + sd);
    uint32_t ink = msg->deleted ? OCG_COL_FAINT : OCG_COL_TEXT;
    ocg_draw_fill(rt, sq, ink);
    ocg_draw_fill(rt, ocg_draw_rf(sq.left + 1, sq.top + 1, sq.right - 1, sq.bottom - 1), rgb & 0xFFFFFFu);
    ocg_draw_text(rt, "#", ocg_draw_body(), ocg_draw_rf(sq.right + 3.0f, box.top, box.right + 2.0f, box.bottom), ink);
}

/* Hovering a time token, or moving the keyboard onto its message, shows the
 * whole of it: the date, the time and the zone it is shown in. */
static int time_tip_index(void) {
    for (int i = 0; i < g_n_timehits; i++)
        if (ocg_draw_in_rect(g_timehits[i].r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) return i;
    for (int i = 0; i < g_n_timehits; i++)
        if (g_kb_mid && g_timehits[i].mid == g_kb_mid) return i;
    return -1;
}

void ocg_msgtext_replier_tip_draw(ocg_gfx *rt, float W) {
    for (int i = 0; i < g_n_replierhits; i++) {
        if (!ocg_draw_in_rect(g_replierhits[i].r, ocg_draw_mouse_x(), ocg_draw_mouse_y()) || ocg_ui_pointer_blocked()) continue;
        const char *nm = oca_model_user_name(ocg_ui_model(), g_replierhits[i].uid);
        ocg_draw_tip(rt, g_replierhits[i].r, (nm && nm[0]) ? nm : "Someone", "", 0, W);
        return;
    }
}

void ocg_msgtext_alt_tip_draw(ocg_gfx *rt, float W) {
    if (!g_thumb_hover) return;
    for (int i = 0; i < g_n_thumb_hits; i++) {
        if (g_thumb_hits[i].id != g_thumb_hover || !g_thumb_hits[i].alt) continue;
        /* A long one shortened, at a character's start: the tip is one line. */
        char t[160];
        size_t n = strlen(g_thumb_hits[i].alt);
        if (n < sizeof t) snprintf(t, sizeof t, "%s", g_thumb_hits[i].alt);
        else {
            size_t k = sizeof t - 4;
            while (k && ((unsigned char)g_thumb_hits[i].alt[k] & 0xC0) == 0x80) k--;
            snprintf(t, sizeof t, "%.*s\xE2\x80\xA6", (int)k, g_thumb_hits[i].alt);
        }
        ocg_draw_tip(rt, g_thumb_hits[i].r, t, "", 0, W);
        return;
    }
}

void ocg_msgtext_time_tip_draw(ocg_gfx *rt, float W) {
    int i = time_tip_index();
    if (i < 0) return;
    char full[96];
    oca_model_time_text(ocg_ui_model(), g_timehits[i].ms, OCT_RT_TIME_FULL, full, sizeof full);
    ocg_draw_tip(rt, g_timehits[i].r, full, "", 0, W);
}

/* What a covered spoiler says on its cover: "Spoiler", or its label. */
static void spoiler_caption(const oca_msg *msg, const ocg_mlay_ent *body, int k, char *out, size_t cap) {
    if (body->spl[k].label_len)
        snprintf(out, cap, "Spoiler: %.*s", (int)body->spl[k].label_len, ocg_msgtext_body_text(msg) + body->spl[k].label);
    else
        snprintf(out, cap, "Spoiler");
}

/* The covers (MARKDOWN.md §1d) of the spoilers that are shown, or that are not:
 * one rect a line, every line, each a click's and assistive technology's. */
static void spoiler_covers(ocg_gfx *rt, const oca_msg *msg, const ocg_mlay_ent *body, float tx, float by, int shown) {
    for (int k = 0; k < body->nspl; k++) {
        if (!body->spl[k].shown != !shown) continue;
        ocg_rectf hit = ocg_draw_rf(0, 0, 0, 0);
        char capt[96];
        spoiler_caption(msg, body, k, capt, sizeof capt);
        for (int q = 0; q < body->spl[k].nr; q++) {
            float ry = mtab_down(body, body->spl[k].r[q].y);
            ocg_rectf c = ocg_draw_rf(tx + body->spl[k].r[q].x - 2, by + ry,
                         tx + body->spl[k].r[q].x + body->spl[k].r[q].w + 2, by + ry + body->spl[k].r[q].h);
            /* Wide enough for what the cover says. */
            if (!q && !shown && c.right < c.left + ocg_draw_text_width(capt, ocg_draw_meta()) + 10)
                c.right = c.left + ocg_draw_text_width(capt, ocg_draw_meta()) + 10;
            if (shown) ocg_draw_fill_round_a(rt, c, OCG_R_CONTROL, OCG_COL_MUTED, 0.16f);
            else       ocg_draw_fill_round(rt, c, OCG_R_CONTROL, OCG_COL_MUTED);
            if (!q) hit = c;
            else { if (c.left < hit.left) hit.left = c.left; if (c.right > hit.right) hit.right = c.right; hit.bottom = c.bottom; }
        }
        if (body->spl[k].nr && g_n_splhits < OCG_SPL_HITS) {
            g_splhits[g_n_splhits].r = hit; g_splhits[g_n_splhits].mid = msg->message_id;
            g_splhits[g_n_splhits].k = k; g_splhits[g_n_splhits].shown = shown;
            g_splhits[g_n_splhits].lines = body->spl[k].nr;
            g_n_splhits++;
        }
    }
}

float ocg_msgtext_body_draw(ocg_gfx *rt, const oca_msg *msg, ocg_mlay_ent *body, float tx, float by,
                       float content_w, float right) {
    /* A shown spoiler's tint, under its text, so it still reads as one. */
    spoiler_covers(rt, msg, body, tx, by, 1);
    if (body->ntab) {
        body_draw_split(rt, msg, body, tx, by, content_w, right);
    } else if (body->tex) {
        float sc = ocg_gfx_scale(rt);
        ocg_gfx_rect dst = { tx, by, body->pw / sc, body->ph / sc };
        ocg_gfx_tex_draw(rt, body->tex, dst, 0.0f, 1.0f);
    }
    /* A covered spoiler's cover, solid and over its text, so nothing in the
     * layout can show through it. */
    spoiler_covers(rt, msg, body, tx, by, 0);
    /* Custom emoji (REQ-072) composited into the boxes the layout
     * reserved for them (ARCH-106) — the layout knows where it
     * wrapped, so the rects are its own; below a table, moved down
     * with the text. */
    for (int i = 0; i < body->nbox; i++) {
        const st_rect *br = &body->box[i].r;
        float bty = mtab_down(body, br->y);
        ocg_rectf box = ocg_draw_rf(tx + br->x, by + bty, tx + br->x + br->w, by + bty + br->h);
        if (body->box[i].math) {
            const oct_math_box *mb = body->box[i].math;
            float x = box.left + (body->box[i].display ? (box.right - box.left - mb->w) / 2 : 0);
            ocg_draw_math(rt, mb, x, box.top + mb->ascent, msg->deleted ? OCG_COL_FAINT : OCG_COL_TEXT);
            continue;
        }
        if (body->box[i].cut) {   /* a long link's cut end */
            ocg_draw_text(rt, "\xE2\x80\xA6", ocg_draw_body(), box, OCG_COL_ACCENT);
            continue;
        }
        if (!body->box[i].aid) {
            /* Not over a covered spoiler: the cover hides the time too. */
            int hidden = 0;
            for (int k = 0; k < body->nspl && !hidden; k++) {
                if (body->spl[k].shown) continue;
                for (int q = 0; q < body->spl[k].nr; q++) {
                    float ry = mtab_down(body, body->spl[k].r[q].y);
                    ocg_rectf c = ocg_draw_rf(tx + body->spl[k].r[q].x, by + ry,
                                 tx + body->spl[k].r[q].x + body->spl[k].r[q].w, by + ry + body->spl[k].r[q].h);
                    if (box.left < c.right && c.left < box.right && box.top < c.bottom && c.top < box.bottom) { hidden = 1; break; }
                }
            }
            if (hidden) continue;
            if (body->box[i].rgb) swatch_box_draw(rt, msg, body->box[i].rgb, box);
            else time_box_draw(rt, msg, body->box[i].ms, box);
            continue;
        }
        if (!ocg_draw_avatar_image(rt, body->box[i].aid, box, 3.0f, 1)) {
            ocg_draw_avatar_want(body->box[i].aid);
            /* Until the bytes arrive the shortcode is the honest
             * placeholder — a blank gap would look like a bug. */
            ocg_draw_text(rt, ":\u2026:", ocg_draw_meta(), box, OCG_COL_FAINT);
        }
    }
    /* A covered block says what it hides, on its cover. */
    for (int k = 0; k < body->nspl; k++) {
        if (body->spl[k].shown || !body->spl[k].nr) continue;
        char cap[96];
        spoiler_caption(msg, body, k, cap, sizeof cap);
        float ry = mtab_down(body, body->spl[k].r[0].y);
        ocg_draw_text(rt, cap, ocg_draw_meta(), ocg_draw_rf(tx + body->spl[k].r[0].x + 4, by + ry,
                                      tx + content_w, by + ry + body->spl[k].r[0].h), OCG_COL_ON_ACCENT);
    }
    return body->mh;
}

/* A snippet's colours by token kind (lexer.h): words the language keeps for
 * itself, strings, comments, numbers. */
static uint32_t snip_color(uint8_t kind) {
    return kind == OCT_LEX_KEYWORD ? OCG_COL_ACCENT : kind == OCT_LEX_STRING ? OCG_COL_ONLINE
         : kind == OCT_LEX_COMMENT ? OCG_COL_FAINT  : kind == OCT_LEX_NUMBER ? OCG_COL_AWAY : OCG_COL_TEXT;
}

int ocg_msgtext_draw_code_lines(ocg_gfx *rt, const char *s, size_t n, const oct_lex_tok *toks, size_t nt,
                           float x, float y, float right, float lh, int first, int max) {
    int line = 0;
    size_t i = 0, t = 0;
    while (i <= n) {
        size_t e = i;
        while (e < n && s[e] != '\n') e++;
        if (line >= first && line < first + max) {
            float cx = x;
            float ly = y + (float)(line - first) * lh;
            size_t p = i;
            while (p < e && cx < right) {
                while (t < nt && toks[t].start + toks[t].len <= p) t++;
                size_t q; uint8_t kind = OCT_LEX_PLAIN;
                if (t < nt && toks[t].start <= p) { q = toks[t].start + toks[t].len; kind = toks[t].kind; }
                else q = (t < nt && toks[t].start < e) ? toks[t].start : e;
                if (q > e) q = e;
                if (q <= p) q = p + 1;
                char seg[512]; size_t k = 0;
                for (size_t r = p; r < q && k + 5 < sizeof seg; r++) {
                    if (s[r] == '\t') { memcpy(seg + k, "    ", 4); k += 4; }
                    else if (s[r] != '\r') seg[k++] = s[r];
                }
                seg[k] = '\0';
                float w = ocg_draw_text_width(seg, ocg_draw_code());
                if (k) ocg_draw_text(rt, seg, ocg_draw_code(), ocg_draw_rf(cx, ly, right, ly + lh), snip_color(kind));
                cx += w;
                p = q;
            }
        } else {
            while (t < nt && toks[t].start + toks[t].len <= e) t++;
        }
        line++;
        if (e >= n) break;
        i = e + 1;
    }
    return line;
}

/* A snippet in the transcript (REQ-226): a card with its title and language,
 * then its first lines, coloured; a click opens the viewer. */
static void draw_snippet_card(ocg_gfx *rt, const oca_msg *msg, const oca_attachment *at, ocg_rectf card) {
    int hov = ocg_draw_in_rect(card, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    ocg_draw_fill_round(rt, card, OCG_R_CONTROL, hov ? OCG_COL_HOVER : OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    float x = card.left + OCG_UIS(10.0f), y = card.top + OCG_UIS(5.0f);
    int lang = oct_lex_language(at->language);
    char head[OCW_SNIPPET_TITLE_MAX + 48];
    snprintf(head, sizeof head, "%s", at->title[0] ? at->title : at->filename);
    float hw = ocg_draw_text_width(head, ocg_draw_ui_b());
    ocg_draw_text(rt, head, ocg_draw_ui_b(), ocg_draw_rf(x, y, card.right - OCG_UIS(10.0f), y + OCG_LINE_H), OCG_COL_TEXT);
    char sub[64];
    snprintf(sub, sizeof sub, "  \xC2\xB7  %s%s", oct_lex_label(lang), at->edited_at ? " (edited)" : "");
    /* Edit, at the title's right, for the person whose it is and while they may. */
    ocg_rectf edit = ocg_draw_rf(0, 0, 0, 0);
    float sr = card.right - OCG_UIS(10.0f);
    if (!ocg_draw_preview() && ocg_ui_msg_may_edit(ocg_ui_model(), msg)) {
        float ew = ocg_draw_text_width("Edit", ocg_draw_meta());
        edit = ocg_draw_rf(sr - ew - OCG_UIS(12.0f), card.top + OCG_UIS(3.0f), sr + OCG_UIS(4.0f), y + OCG_LINE_H);
        if (ocg_draw_in_rect(edit, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, edit, OCG_R_CONTROL, OCG_COL_SELECT);
        ocg_draw_text(rt, "Edit", ocg_draw_meta(), ocg_draw_rf(sr - ew - OCG_UIS(4.0f), y, sr + OCG_UIS(4.0f), y + OCG_LINE_H), OCG_COL_ACCENT);
        sr = edit.left - OCG_UIS(6.0f);
    }
    ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(x + hw, y, sr, y + OCG_LINE_H), OCG_COL_MUTED);
    y += OCG_LINE_H + OCG_UIS(4.0f);
    size_t len = 0;
    const char *text = ocg_msgtext_snip_text(at->id, &len);
    if (text) {
        /* Lexed as far as the preview goes: the end of its last line. */
        size_t end = 0; int lines = 0;
        while (end < len && lines < SNIP_PREVIEW) { if (text[end] == '\n') lines++; end++; }
        oct_lex_tok toks[256];
        size_t nt = oct_lex(lang, text, end, toks, sizeof toks / sizeof toks[0]);
        ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(card.left, y, card.right - OCG_UIS(8.0f), card.bottom - OCG_UIS(4.0f))));
        ocg_msgtext_draw_code_lines(rt, text, end, toks, nt, x, y, card.right - OCG_UIS(10.0f), OCG_LINE_H, 0, SNIP_PREVIEW);
        ocg_gfx_clip_pop(rt);
    } else {
        ocg_draw_text(rt, ocg_app_snip_failed(at->id) ? "preview unavailable" : "loading\xE2\x80\xA6", ocg_draw_meta(),
                  ocg_draw_rf(x, y, card.right, y + OCG_LINE_H), OCG_COL_FAINT);
        if (!ocg_draw_preview()) ocg_msgtext_snip_want(at->id);
    }
    {   /* The card, as a control: pressed, it opens the whole snippet. */
        char aid[64];
        snprintf(aid, sizeof aid, "snippet.%llu", (unsigned long long)at->id);
        ocg_draw_control(aid, "Open the snippet", card);
        if (edit.right > edit.left) {
            snprintf(aid, sizeof aid, "snippet.%llu.edit", (unsigned long long)at->id);
            ocg_draw_control(aid, "Edit the snippet", edit);
        }
    }
    if (g_n_snip_hits < (int)(sizeof g_snip_hits / sizeof g_snip_hits[0])) {
        g_snip_hits[g_n_snip_hits].r = card;
        g_snip_hits[g_n_snip_hits].aid = at->id;
        g_snip_hits[g_n_snip_hits].mid = msg->message_id;
        g_snip_hits[g_n_snip_hits].edit = edit;
        g_n_snip_hits++;
    }
}

void ocg_msgtext_draw_message(ocg_gfx *rt, const oca_model *m, const oca_msg *msg,
                         ocg_mlay_ent *body, float x0, float y, float content_w,
                         int grouped) {
    float ax = x0, tx = x0 + OCG_AVA + 12;

    /* The pin marker, in the body column so it lines up with the text rather
     * than floating over the avatar gutter. */
    if (msg->pinned) {
        float py = y + 3;
        ocg_draw_lucide(rt, OCP_ICON_PIN, ocg_draw_rf(tx, py, tx + 12, py + 12), OCG_COL_MUTED);
        char lbl[96];
        const char *who = oca_model_user_name((oca_model *)m, msg->pinned_by);
        if (who && who[0]) snprintf(lbl, sizeof lbl, "Pinned by %s", who);
        else               snprintf(lbl, sizeof lbl, "Pinned");
        ocg_draw_text(rt, lbl, ocg_draw_meta(), ocg_draw_rf(tx + 17, py - 2, x0 + content_w + OCG_AVA + 12, py + 14),
                  OCG_COL_MUTED);
        y += MSG_PIN_H;          /* everything below shifts down by the marker */
    }

    /* A thread reply also posted here (REQ-062): "replied to a thread", with
     * the parent's first words when the parent is in this scroll, and nothing
     * fetched to fill them in when it is not. A click opens that thread, as
     * the replies row under a parent does (rephits). */
    if (msg->parent_id) {
        float py = y + 3, right = x0 + content_w + OCG_AVA + 12;
        const oca_msg *par = ocg_ui_find_msg(oca_model_channel((oca_model *)m, ocg_ui_sel()), msg->parent_id);
        char lbl[160] = "replied to a thread";
        if (par && !par->deleted && par->body && par->body[0]) {
            char ex[96]; size_t k = 0;
            for (const char *q = par->body; *q && *q != '\n' && k + 1 < sizeof ex; q++) ex[k++] = *q;
            ex[k] = '\0';
            snprintf(lbl, sizeof lbl, "replied to a thread: %s", ex);
        }
        ocg_rectf row = ocg_draw_rf(tx, py - 2, right, py + 14);
        int hot = ocg_draw_in_rect(row, ocg_draw_mouse_x(), ocg_draw_mouse_y()) && !ocg_ui_pointer_blocked();
        ocg_draw_lucide(rt, OCP_ICON_MESSAGE, ocg_draw_rf(tx, py, tx + 12, py + 12), hot ? OCG_COL_ACCENT : OCG_COL_MUTED);
        ocg_draw_text(rt, lbl, ocg_draw_meta(), ocg_draw_rf(tx + 17, py - 2, right, py + 14), hot ? OCG_COL_ACCENT : OCG_COL_MUTED);
        if (g_n_rephits < (int)(sizeof g_rephits / sizeof g_rephits[0])) {
            g_rephits[g_n_rephits].r = row;
            g_rephits[g_n_rephits].mid = msg->parent_id;
            g_n_rephits++;
        }
        y += MSG_PIN_H;
    }

    if (!grouped) {
        float ty = y + MSG_TOP(grouped);        /* content sits below the top margin */
        /* Avatar: the author's photo, or a coloured tile with their initial. */
        const char *nm = msg->author_name[0] ? msg->author_name : oca_model_user_name(m, msg->author_id);
        if (!nm || !nm[0]) nm = "user";
        /* An app's post under an emoji (APPS.md §7.3): the emoji in the
         * avatar's place; any other, the author's own. */
        ocg_rectf ab = ocg_draw_rf(ax, ty, ax + OCG_AVA, ty + OCG_AVA);
        const char *glyph = NULL;
        uint64_t custom = 0;
        int face = oca_msg_face(m, msg, &glyph, &custom);
        if (face && glyph) ocg_draw_emoji_glyph(rt, glyph, ab);
        else if (face && !ocg_draw_avatar_image(rt, custom, ab, 3.0f, 1)) {
            ocg_draw_avatar_want(custom);
            ocg_draw_user_avatar(rt, m, msg->author_id, nm, ab, ocg_draw_avatar());
        } else if (!face) ocg_draw_user_avatar(rt, m, msg->author_id, nm, ab, ocg_draw_avatar());

        /* Author, then the time INLINE beside it — Slack's shape, and the one
         * that reads as "alice said this at 10:25" rather than as a mail client's
         * date column. Right-aligning it to the pane edge put metres of whitespace
         * between a name and its time on a wide window, and made the eye travel
         * the full width of the transcript to answer "when". */
        ocg_rectf hl = ocg_draw_rf(tx, ty, x0 + content_w + OCG_AVA + 12, ty + 20);
        ocg_draw_text(rt, nm, ocg_draw_title(), hl, OCG_COL_TEXT);
        float tagx = tx + ocg_draw_text_width(nm, ocg_draw_title()) + 8;
        float tagw = oca_model_user_is_agent(m, msg->author_id) ? ocg_draw_agent_tag(rt, tagx, hl)
                   : oca_model_user_is_bot(m, msg->author_id)   ? ocg_draw_app_tag(rt, tagx, hl) : 0;
        if (msg->via[0]) {
            /* Posted through an AI client (AUTH.md §8.13): said beside the author. */
            char via[128];
            snprintf(via, sizeof via, "via %s", msg->via);
            float vx = tx + ocg_draw_text_width(nm, ocg_draw_title()) + 8 + tagw;
            ocg_draw_text(rt, via, ocg_draw_meta(), ocg_draw_baseline_align(hl, ocg_draw_title(), ocg_draw_meta(), vx, hl.right), OCG_COL_MUTED);
            tagw += ocg_draw_text_width(via, ocg_draw_meta()) + 8;
        }
        if (msg->server_time) {
            time_t t = (time_t)(msg->server_time / 1000);
            struct tm tv; char when[24] = "";
            if (ocs_localtime_r(&t, &tv))
                strftime(when, sizeof when, ocg_ui_pref_time24() ? "%H:%M" : "%I:%M %p", &tv);
            float wx = tx + ocg_draw_text_width(nm, ocg_draw_title()) + 8 + tagw;
            if (wx < hl.right - 60)
                ocg_draw_text(rt, when, ocg_draw_meta(),
                          ocg_draw_baseline_align(hl, ocg_draw_title(), ocg_draw_meta(), wx, hl.right),
                          OCG_COL_FAINT);
        }
    }

    /* Body. */
    float by = y + MSG_BODY_DY(grouped);
    if (body) {
        /* Both halves of the pair have to agree with ocg_msgtext_msg_height: draw nothing and
         * advance nothing when there is no text, or the attachment lines below
         * would sit a line lower than the space reserved for them. */
        if (ocg_msgtext_msg_has_body(msg)) {
            float bby = by;
            by += ocg_msgtext_body_draw(rt, msg, body, tx, by, content_w, x0 + content_w + OCG_AVA + 12);
            /* A cut message's "Show more", which a click opens (on_click). */
            if (body->cutkind && g_n_morehits < OCG_MORE_HITS && body->more_r.w > 0) {
                float my = mtab_down(body, body->more_r.y);
                g_morehits[g_n_morehits].r = ocg_draw_rf(tx + body->more_r.x, bby + my,
                                                tx + body->more_r.x + body->more_r.w, bby + my + body->more_r.h);
                g_morehits[g_n_morehits].mid = msg->message_id;
                g_morehits[g_n_morehits].kind = body->cutkind;
                g_n_morehits++;
            }
            /* Its "(edited)", which opens the versions (REQ-051). */
            if (msg->edited && !msg->deleted && g_n_morehits < OCG_MORE_HITS && body->edit_r.w > 0) {
                float ey = mtab_down(body, body->edit_r.y);
                g_morehits[g_n_morehits].r = ocg_draw_rf(tx + body->edit_r.x, bby + ey,
                                                tx + body->edit_r.x + body->edit_r.w, bby + ey + body->edit_r.h);
                g_morehits[g_n_morehits].mid = msg->message_id;
                g_morehits[g_n_morehits].kind = OCG_MORE_EDITED;
                g_n_morehits++;
            }
        }
    }

    /* An app's blocks (APPS.md §7), in the place of its words. */
    if (blocks_shown(msg)) {
        ocg_blocks_set_clip(g_tab_clip.right > g_tab_clip.left ? &g_tab_clip : NULL);
        by += ocg_blocks_layout(rt, ocg_blocks_doc(msg->message_id, msg->blocks), msg->message_id, tx, by, content_w) + BLOCKS_GAP;
        ocg_blocks_set_clip(NULL);
    }
    /* What this message forwards (REQ-057), directly under the forwarder's own
     * words and above everything the message itself carries. */
    if (msg->forward) {
        const oca_msg_forward *f = msg->forward;
        float card_h = forward_card_h(f);
        float right = x0 + content_w + OCG_AVA + 12;
        float pad = OCG_UIS(6.0f);
        ocg_draw_fill_round(rt, ocg_draw_rf(tx, by + 2, tx + 3, by + card_h - 2), OCG_R_PILL, OCG_COL_ACCENT);
        float ix = tx + 12, ly = by + pad;
        char line[256];
        const char *who = oca_model_user_name((oca_model *)m, f->src_author);
        snprintf(line, sizeof line, "Forwarded from %s", (who && who[0]) ? who : "someone");
        ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(ix, ly, right, ly + OCG_LINE_H), OCG_COL_MUTED);
        ly += OCG_LINE_H;
        char said[512];   /* a forwarded action reads "<author> <text>" (REQ-058) */
        oca_model_line(m, f->src_author, NULL, f->src_action, f->excerpt ? f->excerpt : "", said, sizeof said);
        ocg_draw_text(rt, said[0] ? said : "(no text)",
                  ocg_draw_meta(), ocg_draw_rf(ix, ly, right, ly + OCG_LINE_H), OCG_COL_TEXT);
        ly += OCG_LINE_H;
        if (f->n_attach) {
            /* Named, not offered: the file stays on the original, so this says
             * what it is and the card opens the place it lives. A second file
             * is a count rather than a second line — five filenames is a wall,
             * "report.txt and 4 more" is a sentence. */
            const char *nm = (f->attach_name && f->attach_name[0]) ? f->attach_name : "a file";
            if (f->n_attach > 1)
                snprintf(line, sizeof line, "\xF0\x9F\x93\x8E %s and %u more on the original",
                         nm, (unsigned)(f->n_attach - 1));
            else
                snprintf(line, sizeof line, "\xF0\x9F\x93\x8E %s on the original", nm);
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(ix, ly, right, ly + OCG_LINE_H), OCG_COL_MUTED);
        }
        if (g_n_fwd_hits < 32) {
            /* The card, as a control: it goes to the message it quotes. */
            char aid[48];
            snprintf(aid, sizeof aid, "forward.%llu", (unsigned long long)f->src_message);
            ocg_draw_control(aid, "Go to the forwarded message", ocg_draw_rf(tx, by, right, by + card_h));
            g_fwd_hits[g_n_fwd_hits].r = ocg_draw_rf(tx, by, right, by + card_h);
            g_fwd_hits[g_n_fwd_hits].chan = f->src_channel;
            g_fwd_hits[g_n_fwd_hits].mid  = f->src_message;
            g_n_fwd_hits++;
        }
        by += card_h + FWD_GAP;
    }
    /* The poll (REQ-225), under the question it asks. A row is pressed to vote
     * -- once more to take it back -- until the poll closes. */
    if (msg->poll) {
        const oca_poll_view *p = msg->poll;
        float right = x0 + content_w + OCG_AVA + 12;
        float cr = tx + POLL_CARD_W < right ? tx + POLL_CARD_W : right;
        int closed = ocg_msgtext_poll_closed(p), multi = (p->flags & OCW_POLL_MULTI) != 0;
        float ly = by + POLL_TOP;
        for (uint8_t i = 0; i < p->n_options; i++) {
            ocg_rectf row = ocg_draw_rf(tx, ly, cr, ly + POLL_ROW_H);
            int mine = (p->mine >> i) & 1;
            ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_INPUT);
            if (p->voters && p->counts[i]) {
                float frac = (float)p->counts[i] / (float)p->voters;
                if (frac > 1.0f) frac = 1.0f;
                ocg_draw_fill_round(rt, ocg_draw_rf(row.left, row.top, row.left + (row.right - row.left) * frac, row.bottom),
                           OCG_R_CONTROL, OCG_COL_SELECT);
            }
            ocg_draw_stroke_round(rt, row, OCG_R_CONTROL, mine ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
            /* A ring for one choice, a box for several; filled when yours. */
            float mk = OCG_UIS(14.0f), mx = row.left + OCG_UIS(10.0f), my = row.top + (POLL_ROW_H - mk) / 2.0f;
            ocg_rectf mr = ocg_draw_rf(mx, my, mx + mk, my + mk);
            float rad = multi ? OCG_UIS(3.0f) : mk / 2.0f;
            if (mine) ocg_draw_fill_round(rt, mr, rad, OCG_COL_ACCENT);
            ocg_draw_stroke_round(rt, mr, rad, mine ? OCG_COL_ACCENT : OCG_COL_MUTED, 1.0f);
            char cnt[32];
            unsigned pct = p->voters ? (unsigned)((uint64_t)p->counts[i] * 100u / p->voters) : 0u;
            snprintf(cnt, sizeof cnt, "%u \xC2\xB7 %u%%", (unsigned)p->counts[i], pct);
            float cw = ocg_draw_text_width(cnt, ocg_draw_meta());
            ocg_draw_text(rt, p->labels[i], ocg_draw_ui(),
                      ocg_draw_rf(mx + mk + OCG_UIS(8.0f), row.top, row.right - cw - OCG_UIS(18.0f), row.bottom), OCG_COL_TEXT);
            ocg_draw_text(rt, cnt, ocg_draw_meta(), ocg_draw_rf(row.right - cw - OCG_UIS(10.0f), row.top, row.right - OCG_UIS(4.0f), row.bottom),
                      mine ? OCG_COL_TEXT : OCG_COL_MUTED);
            if (!closed && g_n_pollhits < (int)(sizeof g_pollhits / sizeof g_pollhits[0])) {
                g_pollhits[g_n_pollhits].r = row;
                g_pollhits[g_n_pollhits].mid = msg->message_id;
                g_pollhits[g_n_pollhits].idx = i;
                g_n_pollhits++;
            }
            ly += POLL_ROW_H + POLL_ROW_GAP;
        }
        char foot[160];
        poll_footer(p, foot, sizeof foot);
        float fr = cr;
        if (!(p->flags & OCW_POLL_ANONYMOUS) && p->voters) {
            const char *lnk = "See who voted";
            float lw = ocg_draw_text_width(lnk, ocg_draw_meta());
            ocg_rectf lr = ocg_draw_rf(cr - lw, ly, cr, ly + OCG_LINE_H);
            ocg_draw_text(rt, lnk, ocg_draw_meta(), lr, OCG_COL_ACCENT);
            if (g_n_pollwho < (int)(sizeof g_pollwho / sizeof g_pollwho[0])) {
                g_pollwho[g_n_pollwho].r = lr;
                g_pollwho[g_n_pollwho].mid = msg->message_id;
                g_n_pollwho++;
            }
            fr = lr.left - OCG_UIS(8.0f);
        }
        /* The author's way back into the poll (REQ-225): the composer, with
         * what may still change. */
        if (m && msg->author_id == m->user_id && !msg->deleted) {
            const char *lnk = "Edit";
            float lw = ocg_draw_text_width(lnk, ocg_draw_meta());
            if (fr < cr) {   /* beside "See who voted": a dot between the two */
                float dw = ocg_draw_text_width("\xC2\xB7", ocg_draw_meta()), dr = fr + OCG_UIS(8.0f) - OCG_UIS(6.0f);
                ocg_draw_text(rt, "\xC2\xB7", ocg_draw_meta(), ocg_draw_rf(dr - dw, ly, dr + OCG_UIS(1.0f), ly + OCG_LINE_H), OCG_COL_FAINT);
                fr = dr - dw - OCG_UIS(6.0f);
            }
            ocg_rectf lr = ocg_draw_rf(fr - lw, ly, fr, ly + OCG_LINE_H);
            ocg_draw_text(rt, lnk, ocg_draw_meta(), lr, OCG_COL_ACCENT);
            if (g_n_polledit < (int)(sizeof g_polledit / sizeof g_polledit[0])) {
                g_polledit[g_n_polledit].r = lr;
                g_polledit[g_n_polledit].mid = msg->message_id;
                g_n_polledit++;
            }
            fr = lr.left - OCG_UIS(8.0f);
        }
        ocg_draw_text(rt, foot, ocg_draw_meta(), ocg_draw_rf(tx, ly, fr, ly + OCG_LINE_H), OCG_COL_MUTED);
        by += poll_card_h(p) + POLL_GAP;
    }
    /* A to-do list: a box per task, pressed to mark it done or not; "Add a
     * task" for anyone who can read it; Rename for its author. */
    if (msg->todo && !msg->deleted) {
        const oca_todo_view *t = msg->todo;
        float right = x0 + content_w + OCG_AVA + 12;
        float cr = tx + TODO_CARD_W < right ? tx + TODO_CARD_W : right;
        float ly = by + POLL_TOP;
        uint64_t chan = ocg_ui_sel();
        int mine = m && t->author_id == m->user_id;
        float rw = mine ? ocg_draw_text_width("Rename", ocg_draw_meta()) : 0;
        ocg_draw_text(rt, t->title ? t->title : "", ocg_draw_ui_b(), ocg_draw_rf(tx, ly, cr - rw - OCG_UIS(12.0f), ly + OCG_LINE_H), OCG_COL_TEXT);
        if (mine) {
            ocg_rectf lr = ocg_draw_rf(cr - rw, ly, cr, ly + OCG_LINE_H);
            ocg_draw_text(rt, "Rename", ocg_draw_meta(), lr, OCG_COL_ACCENT);
            todo_hit(lr, msg->message_id, chan, -2, "Rename list");
        }
        ly += OCG_LINE_H;
        unsigned done = 0;
        for (uint16_t i = 0; i < t->total; i++) {
            const oca_todo_task_view *k = &t->tasks[i];
            ocg_rectf row = ocg_draw_rf(tx, ly, cr, ly + TODO_ROW_H);
            float mk = OCG_UIS(14.0f), mx = row.left + OCG_UIS(4.0f), my = row.top + (TODO_ROW_H - mk) / 2.0f;
            ocg_rectf box = ocg_draw_rf(mx, my, mx + mk, my + mk);
            if (k->done) { ocg_draw_fill_round(rt, box, OCG_UIS(3.0f), OCG_COL_ACCENT); done++; }
            ocg_draw_stroke_round(rt, box, OCG_UIS(3.0f), k->done ? OCG_COL_ACCENT : OCG_COL_MUTED, 1.0f);
            if (k->done) ocg_draw_lucide(rt, OCP_ICON_CHECK, ocg_draw_rf(box.left + 2, box.top + 2, box.right - 2, box.bottom - 2), OCG_COL_ON_ACCENT);
            char who[96] = "";
            if (k->done && k->done_by) {
                const char *nm = oca_model_user_name((oca_model *)m, k->done_by);
                snprintf(who, sizeof who, "done by %s", (nm && nm[0]) ? nm : "someone");
            }
            float ww = who[0] ? ocg_draw_text_width(who, ocg_draw_meta()) : 0;
            float nx = mx + mk + OCG_UIS(8.0f);
            float nw = ocg_draw_text_width(k->name ? k->name : "", ocg_draw_ui());
            float nr = cr - ww - OCG_UIS(12.0f);
            ocg_draw_text(rt, k->name ? k->name : "", ocg_draw_ui(), ocg_draw_rf(nx, row.top, nr, row.bottom),
                      k->done ? OCG_COL_MUTED : OCG_COL_TEXT);
            if (k->desc && k->desc[0] && nx + nw + OCG_UIS(10.0f) < nr)
                ocg_draw_text(rt, k->desc, ocg_draw_meta(), ocg_draw_rf(nx + nw + OCG_UIS(10.0f), row.top, nr, row.bottom), OCG_COL_FAINT);
            if (who[0]) ocg_draw_text(rt, who, ocg_draw_meta(), ocg_draw_rf(cr - ww, row.top, cr, row.bottom), OCG_COL_MUTED);
            {
                char tn[200];
                snprintf(tn, sizeof tn, "%s, %s", k->name ? k->name : "", k->done ? (who[0] ? who : "done") : "not done");
                todo_hit(ocg_draw_rf(box.left - 2, row.top, nr, row.bottom), msg->message_id, chan, (int)i, tn);
            }
            ly += TODO_ROW_H;
        }
        const char *add = "Add a task";
        float aw = ocg_draw_text_width(add, ocg_draw_meta());
        ocg_rectf ar = ocg_draw_rf(tx, ly, tx + aw, ly + OCG_LINE_H);
        if (t->total < OCW_TODO_MAX_TASKS) {
            ocg_draw_text(rt, add, ocg_draw_meta(), ar, OCG_COL_ACCENT);
            todo_hit(ar, msg->message_id, chan, -1, "Add a task");
        }
        char tally[48];
        snprintf(tally, sizeof tally, "%u of %u done", done, (unsigned)t->total);
        float tw = ocg_draw_text_width(tally, ocg_draw_meta());
        ocg_draw_text(rt, tally, ocg_draw_meta(), ocg_draw_rf(cr - tw, ly, cr, ly + OCG_LINE_H), OCG_COL_MUTED);
        by += todo_card_h(t) + POLL_GAP;
    }
    /* "(edited)" is drawn inline by ocg_msgtext_body_layout (faint, after the last word). */

    /* Meta lines: attachments, thread, then reactions LAST — see below. */
    for (int i = 0; i < msg->n_attach; i++) {
        const oca_attachment *at = &msg->attach[i];
        if (is_snippet(at)) {
            float right = x0 + content_w + OCG_AVA + 12;
            if (right - tx > OCG_UIS(560.0f)) right = tx + OCG_UIS(560.0f);
            draw_snippet_card(rt, msg, at, ocg_draw_rf(tx, by + 3, right, by + 3 + SNIP_CARD_H));
            by += SNIP_CARD_H + 6.0f;
            continue;
        }
        if (is_clip(at)) {
            float right = tx + CLIP_CARD_W, lim = x0 + content_w + OCG_AVA + 12;
            if (right > lim) right = lim;
            draw_clip_card(rt, msg, at, ocg_draw_rf(tx, by + 3, right, by + 3 + CLIP_CARD_H));
            by += CLIP_CARD_H + 6.0f;
            continue;
        }
        if (ocg_msgtext_is_video_msg(at)) {
            /* A video message (REQ-165): its poster in the thumbnail's place, a
             * play mark, and the length. Clicking plays it. */
            char dur[16], cap[64];
            oca_model_format_duration(at->duration_ms, dur, sizeof dur);
            snprintf(cap, sizeof cap, "Video message \xC2\xB7 %s", dur);
            ocg_draw_text(rt, cap, ocg_draw_meta(), ocg_draw_rf(tx, by, x0 + content_w + OCG_AVA + 12, by + OCG_LINE_H), OCG_COL_MUTED);
            by += OCG_LINE_H;
            float bw = THUMB_W, bh = THUMB_H;
            if (at->width && at->height) {
                float sc = THUMB_W / (float)at->width;
                if (THUMB_H / (float)at->height < sc) sc = THUMB_H / (float)at->height;
                bw = (float)at->width * sc; bh = (float)at->height * sc;
            }
            ocg_rectf area = ocg_draw_rf(tx, by + 3, tx + bw, by + 3 + bh);
            unsigned iw = 0, ih = 0;
            ocg_gfx_tex *pbmp = at->poster_id ? ocg_draw_thumb_get(rt, at->poster_id, &iw, &ih) : NULL;
            ocg_draw_fill_round(rt, area, OCG_R_CONTROL, 0x101010);
            if (pbmp) ocg_gfx_tex_draw(rt, pbmp, ocg_draw_gr(area), OCG_R_CONTROL, 1.0f);
            else if (at->poster_id && !ocg_draw_preview() && !ocg_draw_thumb_failed(at->poster_id) && !ocg_draw_thumb_pending() && ocg_ui_client()) {
                ocg_draw_thumb_pending_set(at->poster_id);
                oca_client_fetch_attachment(ocg_ui_client(), at->poster_id);
            }
            ocg_draw_stroke_round(rt, area, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            float pcx = (area.left + area.right) / 2, pcy = (area.top + area.bottom) / 2, pr = OCG_UIS(22);
            ocg_gfx_ellipse(rt, pcx, pcy, pr, pr, 0x000000, 0.55f);
            ocg_draw_lucide(rt, OCP_ICON_PLAY, ocg_draw_rf(pcx - pr * 0.5f + 2, pcy - pr * 0.5f, pcx + pr * 0.5f + 2, pcy + pr * 0.5f), 0xFFFFFF);
            float dw = OCG_UIS(44);
            ocg_rectf badge = ocg_draw_rf(area.right - dw - 6, area.bottom - OCG_UIS(22), area.right - 6, area.bottom - 6);
            ocg_draw_fill_round_a(rt, badge, OCG_R_CONTROL, 0x000000, 0.62f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, dur, ocg_draw_meta(), badge, 0xFFFFFF);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            if (g_n_thumb_hits < 32) {
                g_thumb_hits[g_n_thumb_hits].r = area;
                g_thumb_hits[g_n_thumb_hits].id = at->id;
                g_thumb_hits[g_n_thumb_hits].mid = msg->message_id;
                g_thumb_hits[g_n_thumb_hits].ix = i;
                g_thumb_hits[g_n_thumb_hits].alt = NULL;
                g_n_thumb_hits++;
                char aid[64];   /* as a control (REQ-290): pressed, it plays */
                snprintf(aid, sizeof aid, "message.%llu.video.%llu", (unsigned long long)msg->message_id, (unsigned long long)at->id);
                ocg_draw_control(aid, at->filename[0] ? at->filename : "video message", area);
            }
            if (g_thumb_hover == at->id && g_n_thumb_dl < 32) {
                float bs = 26;
                ocg_rectf db = ocg_draw_rf(area.right - 6 - bs, area.top + 6, area.right - 6, area.top + 6 + bs);
                ocg_draw_fill_round_a(rt, db, OCG_R_CONTROL, 0x000000, 0.62f);
                ocg_draw_lucide(rt, OCP_ICON_DOWNLOAD, ocg_draw_rf(db.left + 5, db.top + 5, db.right - 5, db.bottom - 5), 0xFFFFFF);
                g_thumb_dl[g_n_thumb_dl].r = db;
                g_thumb_dl[g_n_thumb_dl].attach_ix = i;
                g_thumb_dl[g_n_thumb_dl].mid = msg->message_id;
                g_n_thumb_dl++;
                char aid[72];
                snprintf(aid, sizeof aid, "message.%llu.video.%llu.download", (unsigned long long)msg->message_id, (unsigned long long)at->id);
                ocg_draw_control(aid, "Download", db);
            }
            by += THUMB_H + 6.0f;
            /* Its transcript (VIDEO-MESSAGES.md §10b): a row that opens its
             * lines, each with when it is said. */
            if (at->transcript_id) {
                int open = ts_is_open(at->id);
                const char *lbl = open ? "Hide transcript \xE2\x96\xBE" : "Transcript \xE2\x96\xB8";
                float lw = ocg_draw_text_width(lbl, ocg_draw_meta()) + OCG_UIS(8);
                ocg_rectf tr = ocg_draw_rf(tx, by, tx + lw, by + OCG_LINE_H);
                ocg_draw_text(rt, lbl, ocg_draw_meta(), tr, OCG_COL_ACCENT);
                if (g_n_ts_hits < 32) { g_ts_hits[g_n_ts_hits].r = tr; g_ts_hits[g_n_ts_hits].vid = at->id; g_n_ts_hits++; }
                char aid[64];
                snprintf(aid, sizeof aid, "message.%llu.transcript", (unsigned long long)msg->message_id);
                ocg_draw_control(aid, open ? "Hide transcript" : "Transcript", tr);
                by += OCG_LINE_H;
                if (open) {
                    size_t tl = 0;
                    const char *tt = ocg_msgtext_snip_text(at->transcript_id, &tl);
                    oca_tline ln[TS_LINES_MAX];
                    size_t n = tt ? oca_transcript_parse(tt, tl, ln, TS_LINES_MAX) : 0;
                    if (!tt) ocg_msgtext_snip_want(at->transcript_id);
                    if (!n) {
                        ocg_draw_text(rt, tt ? "Nothing was said" : "Loading the transcript\xE2\x80\xA6", ocg_draw_meta(),
                                      ocg_draw_rf(tx, by, x0 + content_w + OCG_AVA + 12, by + OCG_LINE_H), OCG_COL_MUTED);
                        by += OCG_LINE_H;
                    }
                    for (size_t k = 0; k < n; k++) {
                        char when[16], row[600];
                        oca_model_format_duration(ln[k].start_ms, when, sizeof when);
                        snprintf(row, sizeof row, "%s  %.*s", when, (int)(ln[k].len < 560 ? ln[k].len : 560), ln[k].text);
                        ocg_rectf rr = ocg_draw_rf(tx, by, x0 + content_w + OCG_AVA + 12, by + OCG_LINE_H);
                        ocg_draw_text(rt, row, ocg_draw_meta(), rr, OCG_COL_TEXT);
                        snprintf(aid, sizeof aid, "message.%llu.transcript.%zu", (unsigned long long)msg->message_id, k);
                        ocg_draw_control(aid, row, rr);
                        by += OCG_LINE_H;
                    }
                }
            }
            continue;
        }
        const int is_pdf = ocg_draw_mime_is_pdf(at->mime);
        if (!at->reclaimed && (is_pdf || ocg_draw_mime_is_image(at->mime))) {
            /* Filename above an image, as Slack does, and below a PDF's first
             * page, under its "PDF" tag: the thumbnail alone does not tell you
             * what the file is called or whether it is the one you were sent.
             * Either way the row holds one line for it. */
            const float top = by;
            if (!is_pdf) {
                ocg_draw_text(rt, at->filename, ocg_draw_meta(),
                          ocg_draw_rf(tx, by, x0 + content_w + OCG_AVA + 12, by + OCG_LINE_H), OCG_COL_MUTED);
                by += OCG_LINE_H;
            }
            unsigned iw = 0, ih = 0;
            uint64_t key = ocg_draw_img_key(at->id, at->mime, OCW_PREVIEW_RUNG_INLINE_WIRE);
            ocg_gfx_tex *bmp = ocg_draw_thumb_get(rt, key, &iw, &ih);
            float bw = THUMB_W, bh = THUMB_H;
            if (bmp) {
                /* Fit inside the box and never upscale: the box is a maximum,
                 * not a target, and a 40px icon blown up to 260 looks broken. */
                if (iw > 0 && ih > 0) {
                    float sc = THUMB_W / (float)iw;
                    if (THUMB_H / (float)ih < sc) sc = THUMB_H / (float)ih;
                    if (sc > 1.0f) sc = 1.0f;
                    bw = (float)iw * sc; bh = (float)ih * sc;
                }
                ocg_rectf dst = ocg_draw_rf(tx, by + 3, tx + bw, by + 3 + bh);
                ocg_gfx_tex_draw(rt, bmp, ocg_draw_gr(dst), OCG_R_CONTROL, 1.0f);
                ocg_draw_stroke_round(rt, dst, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                /* What it is, over a corner of its first page. */
                if (is_pdf) ocg_draw_file_badge_named(rt, ".pdf", at->mime, 0, 0, ocg_draw_rf(dst.left + 6, dst.bottom - OCG_UIS(26), dst.left + 6 + OCG_UIS(36), dst.bottom - 6));
            } else {
                ocg_rectf ph = ocg_draw_rf(tx, by + 3, tx + bw, by + 3 + bh);
                ocg_draw_fill_round(rt, ph, OCG_R_CONTROL, OCG_COL_INPUT);
                ocg_draw_stroke_round(rt, ph, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                /* The filename is on its own line; this only says why there is
                 * no picture yet. */
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                if (is_pdf && ocg_draw_thumb_failed(key)) {           /* one from before there were previews, say: it may open still */
                    float cx = (ph.left + ph.right) / 2, cy = (ph.top + ph.bottom) / 2;
                    ocg_draw_file_badge_named(rt, ".pdf", at->mime, 0, 0, ocg_draw_rf(cx - OCG_UIS(22), cy - OCG_UIS(26), cx + OCG_UIS(22), cy));
                    ocg_draw_meta()->align = ST_ALIGN_CENTER;
                    ocg_draw_text(rt, "Open to view", ocg_draw_meta(), ocg_draw_rf(ph.left, cy + OCG_UIS(8), ph.right, ph.bottom), OCG_COL_MUTED);
                } else ocg_draw_text(rt, ocg_draw_thumb_failed(key) ? "preview unavailable" : "loading\u2026",
                          ocg_draw_meta(), ph, OCG_COL_FAINT);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                /* Ask for it — one at a time, and only for what is on screen. */
                if (!ocg_draw_preview() && !ocg_draw_thumb_failed(key) && !ocg_draw_thumb_pending() && ocg_ui_client()) {
                    ocg_draw_thumb_pending_set(key);
                    ocg_draw_img_fetch(at->id, at->mime, OCW_PREVIEW_RUNG_INLINE_WIRE);
                }
            }
            /* One hit-box for the whole image area whether or not it decoded,
             * so hover (and therefore the toolbar) works while it is loading. */
            if (g_n_thumb_hits < 32) {
                g_thumb_hits[g_n_thumb_hits].r = ocg_draw_rf(tx, by + 3, tx + bw, by + 3 + bh);
                g_thumb_hits[g_n_thumb_hits].id = at->id;
                g_thumb_hits[g_n_thumb_hits].mid = msg->message_id;
                g_thumb_hits[g_n_thumb_hits].ix = -1;
                g_thumb_hits[g_n_thumb_hits].alt = at->alt[0] ? at->alt : NULL;
                g_n_thumb_hits++;
                char aid[64];   /* as a control (REQ-290): pressed, it opens larger */
                snprintf(aid, sizeof aid, "message.%llu.image.%llu", (unsigned long long)msg->message_id, (unsigned long long)at->id);
                /* Named by its description, for a reader who cannot see it. */
                char inm[OCW_ALT_TEXT_MAX + 160];
                if (at->alt[0]) snprintf(inm, sizeof inm, "%s", at->alt);
                else if (is_pdf) snprintf(inm, sizeof inm, "PDF, %s", at->filename[0] ? at->filename : "unnamed");
                else snprintf(inm, sizeof inm, "Image, %s, no description", at->filename[0] ? at->filename : "unnamed");
                ocg_draw_control(aid, inm, g_thumb_hits[g_n_thumb_hits - 1].r);
            }
            /* Hover toolbar, top-right of the image: save, and a kebab for the
             * rest. Outside the decoded-bitmap branch on purpose — it acts on
             * the ATTACHMENT, so it should work while the thumbnail is still
             * loading or failed to decode, not only once a picture exists. */
            if (g_thumb_hover == at->id && g_n_thumb_dl + 1 < 32) {
                float bs = 26, gap = 4;
                ocg_rectf area = ocg_draw_rf(tx, by + 3, tx + bw, by + 3 + bh);
                ocg_rectf kb = ocg_draw_rf(area.right - 6 - bs, area.top + 6,
                                    area.right - 6, area.top + 6 + bs);
                ocg_rectf db = ocg_draw_rf(kb.left - gap - bs, kb.top, kb.left - gap, kb.bottom);
                ocg_draw_fill_round_a(rt, db, OCG_R_CONTROL, 0x000000, 0.62f);
                ocg_draw_fill_round_a(rt, kb, OCG_R_CONTROL, 0x000000, 0.62f);
                ocg_draw_lucide(rt, OCP_ICON_DOWNLOAD, ocg_draw_rf(db.left + 5, db.top + 5,
                                                     db.right - 5, db.bottom - 5), 0xFFFFFF);
                ocg_draw_lucide(rt, OCP_ICON_ELLIPSIS, ocg_draw_rf(kb.left + 4, kb.top + 4,
                                                     kb.right - 4, kb.bottom - 4), 0xFFFFFF);
                g_thumb_dl[g_n_thumb_dl].r = db;
                g_thumb_dl[g_n_thumb_dl].attach_ix = i;
                g_thumb_dl[g_n_thumb_dl].mid = msg->message_id;
                g_n_thumb_dl++;
                g_thumb_dl[g_n_thumb_dl].r = kb;
                g_thumb_dl[g_n_thumb_dl].attach_ix = -(i + 1);   /* negative = kebab */
                g_thumb_dl[g_n_thumb_dl].mid = msg->message_id;
                g_n_thumb_dl++;
                char aid[72];
                snprintf(aid, sizeof aid, "message.%llu.image.%llu.download", (unsigned long long)msg->message_id, (unsigned long long)at->id);
                ocg_draw_control(aid, "Download", db);
                snprintf(aid, sizeof aid, "message.%llu.image.%llu.more", (unsigned long long)msg->message_id, (unsigned long long)at->id);
                ocg_draw_control(aid, "More actions", kb);
            }
            if (is_pdf) {   /* its name just below the page, in the line the row holds for it */
                float ny = by + 3 + bh + 3;
                ocg_rectf nr = ocg_draw_rf(tx, ny, x0 + content_w + OCG_AVA + 12, ny + OCG_LINE_H);
                ocg_draw_text(rt, at->filename, ocg_draw_meta(), nr, OCG_COL_MUTED);
                char nid[80];
                snprintf(nid, sizeof nid, "message.%llu.image.%llu.name", (unsigned long long)msg->message_id, (unsigned long long)at->id);
                ocg_draw_control(nid, at->filename, nr);
            }
            by = top + OCG_LINE_H + THUMB_H + 6.0f;
            continue;
        }
        char line[200];
        if (at->reclaimed)
            snprintf(line, sizeof line, "\xF0\x9F\x93\x8E %s (no longer available)", at->filename);
        else
            snprintf(line, sizeof line, "\xF0\x9F\x93\x8E %s", at->filename);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(tx, by, x0 + content_w + OCG_AVA + 12, by + OCG_LINE_H), OCG_COL_ACCENT);
        by += OCG_LINE_H;
    }

    /* Link previews (REQ-222): one card per unfurl — a border-coloured bar, the
     * fetched title, and the description when the page offered one — under the
     * body and the attachment lines, the way Slack lays them. Content, not a
     * control: no hit-box and no automation id, because the card offers no
     * action the link in the body does not already carry. */
    for (int i = 0; i < msg->n_unfurls; i++) {
        const oca_msg_unfurl *u = &msg->unfurls[i];
        float card_h = unfurl_card_h(u);
        float right = x0 + content_w + OCG_AVA + 12;
        float pad = OCG_UIS(6.0f);
        ocg_rectf bar = ocg_draw_rf(tx, by + 2, tx + 3, by + card_h - 2);
        ocg_draw_fill_round(rt, bar, OCG_R_PILL, OCG_COL_BORDER);
        float ix = tx + 12, ly = by + pad;
        ocg_draw_text(rt, u->title && u->title[0] ? u->title : u->url, ocg_draw_ui_b(),
                  ocg_draw_rf(ix, ly, right, ly + OCG_LINE_H), OCG_COL_TEXT);
        ly += OCG_LINE_H;
        if (u->descr && u->descr[0])
            ocg_draw_text(rt, u->descr, ocg_draw_meta(), ocg_draw_rf(ix, ly, right, ly + OCG_LINE_H), OCG_COL_MUTED);
        by += card_h + UNFURL_GAP;
    }

    if (msg->reply_count) {
        /* The thread's row, as Slack draws it: the faces of its most recent
         * repliers (up to three, newest first, each hovered for the name), or
         * a thread mark when there are none to show; the count in the link
         * colour; then when the last reply came -- and on hover the row lights
         * and says what a click does instead. A click opens the thread
         * (on_click); so does a double-click on the message itself (on_dblclk). */
        char line[64];
        snprintf(line, sizeof line, "%u %s", msg->reply_count, msg->reply_count == 1 ? "reply" : "replies");
        ocg_rectf row = ocg_draw_rf(tx - OCG_UIS(6.0f), by + OCG_UIS(2.0f), x0 + content_w + OCG_AVA + 12, by + REPLY_ROW_H - OCG_UIS(2.0f));
        int hov = ocg_draw_in_rect(row, ocg_draw_mouse_x(), ocg_draw_mouse_y()) && !ocg_ui_pointer_blocked();
        {   /* The row, as a control: what it says, and that it opens the thread. */
            char aid[48], an[128], when[48] = "";
            if (msg->last_reply_at) oca_model_time_text(m, (int64_t)msg->last_reply_at, OCT_RT_TIME_SHORT, when, sizeof when);
            snprintf(aid, sizeof aid, "message.%llu.thread", (unsigned long long)msg->message_id);
            snprintf(an, sizeof an, "%s%s%s, view thread", line, when[0] ? ", last reply " : "", when);
            ocg_draw_control(aid, an, row);
        }
        if (hov) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
        float ic = OCG_UIS(16.0f), iy = row.top + ((row.bottom - row.top) - ic) / 2;
        float lx = row.left + OCG_UIS(6.0f);
        uint8_t nr = msg->n_repliers > OCW_THREAD_REPLIERS_MAX ? OCW_THREAD_REPLIERS_MAX : msg->n_repliers;
        if (nr) {
            float av = OCG_UIS(18.0f), ay = row.top + ((row.bottom - row.top) - av) / 2;
            for (uint8_t k = 0; k < nr; k++) {
                const char *nm = oca_model_user_name(m, msg->repliers[k]);
                ocg_rectf box = ocg_draw_rf(lx, ay, lx + av, ay + av);
                ocg_draw_user_avatar(rt, m, msg->repliers[k], (nm && nm[0]) ? nm : "?", box, ocg_draw_meta());
                if (g_n_replierhits < (int)(sizeof g_replierhits / sizeof g_replierhits[0])) {
                    g_replierhits[g_n_replierhits].r = box;
                    g_replierhits[g_n_replierhits].uid = msg->repliers[k];
                    g_n_replierhits++;
                }
                lx += av + OCG_UIS(3.0f);
            }
            lx += OCG_UIS(3.0f);
        } else {
            ocg_draw_lucide(rt, OCP_ICON_MESSAGE, ocg_draw_rf(lx, iy, lx + ic, iy + ic), OCG_COL_ACCENT);
            lx += ic + OCG_UIS(6.0f);
        }
        ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(lx, row.top, row.right, row.bottom), OCG_COL_ACCENT);
        float lw = ocg_draw_text_width(line, ocg_draw_ui_b());
        if (hov) {
            ocg_draw_text(rt, "View thread", ocg_draw_meta(), ocg_draw_rf(lx + lw + OCG_UIS(10.0f), row.top, row.right, row.bottom), OCG_COL_MUTED);
        } else if (msg->last_reply_at) {
            char when[48], last[64];
            oca_model_time_text(m, (int64_t)msg->last_reply_at, OCT_RT_TIME_SHORT, when, sizeof when);
            snprintf(last, sizeof last, "Last reply %s", when);
            ocg_draw_text(rt, last, ocg_draw_meta(), ocg_draw_rf(lx + lw + OCG_UIS(10.0f), row.top, row.right, row.bottom), OCG_COL_MUTED);
        }
        if (g_n_rephits < (int)(sizeof g_rephits / sizeof g_rephits[0])) {
            g_rephits[g_n_rephits].r = row;
            g_rephits[g_n_rephits].mid = msg->message_id;
            g_n_rephits++;
        }
        by += REPLY_ROW_H;
    }

    /* Reactions LAST, under everything the message carries. Drawn between the
     * body and the attachments they were stranded mid-block on any message with
     * an image; they are the footer of a message, not part of its text.
     *
     * Chips rather than one grey run: the emoji needs the colour-font path
     * anyway, and a bordered count reads as the clickable thing it now is. */
    if (msg->n_reactions) {
        float cx = tx, ch = 22, top = by + 1;
        for (int i = 0; i < msg->n_reactions; i++) {
            char cnt[16];
            snprintf(cnt, sizeof cnt, "%u", msg->reactions[i].count);
            /* As text (the preference): the emoji's name in place of the picture. */
            char rname[96] = "";
            if (g_pref_emoji_text) oca_emoji_text(msg->reactions[i].emoji, strlen(msg->reactions[i].emoji), rname, sizeof rname);
            float nw = rname[0] ? ocg_draw_text_width(rname, ocg_draw_meta()) + 8 : 0;
            float cw = 34 + nw + ocg_draw_text_width(cnt, ocg_draw_meta());
            if (cx + cw > x0 + content_w + OCG_AVA + 12) break;
            ocg_rectf ocg_draw_chip = ocg_draw_rf(cx, top, cx + cw, top + ch);
            int mine = ocg_reactions_reaction_is_mine(msg, msg->reactions[i].emoji);
            ocg_draw_fill_round(rt, ocg_draw_chip, OCG_R_CONTROL, mine ? OCG_COL_SELECT : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, ocg_draw_chip, OCG_R_CONTROL, mine ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
            if (rname[0])
                ocg_draw_text(rt, rname, ocg_draw_meta(), ocg_draw_rf(cx + 6, top, cx + 6 + nw, top + ch), OCG_COL_TEXT);
            else
                ocg_draw_emoji_fmt(rt, msg->reactions[i].emoji,
                               ocg_draw_rf(cx + 4, top, cx + 22, top + ch), ocg_draw_emoji_s());
            ocg_draw_text(rt, cnt, ocg_draw_meta(), ocg_draw_rf(cx + 24 + nw, top, ocg_draw_chip.right - 4, top + ch),
                      mine ? OCG_COL_TEXT : OCG_COL_MUTED);
            {   /* The chip, as a control: the emoji, how many, and what pressing does. */
                char aid[64], an[96];
                snprintf(aid, sizeof aid, "message.%llu.reaction.%d", (unsigned long long)msg->message_id, i);
                snprintf(an, sizeof an, "%s %u, %s", msg->reactions[i].emoji, msg->reactions[i].count,
                         mine ? "yours: press to take it back" : "press to react");
                ocg_draw_control(aid, an, ocg_draw_chip);
            }
            /* Hit-box so a chip can be clicked: +1, or undo if it is already
               yours. The direction is `mine`, exactly as the message menu
               computes it — one rule, two entry points. */
            if (ocg_reactions_n_chips() < OCG_REACTIONS_CHIPS_MAX) {
                ocg_reactions_chips()[ocg_reactions_n_chips()].r = ocg_draw_chip;
                ocg_reactions_chips()[ocg_reactions_n_chips()].mid = msg->message_id;
                ocg_reactions_chips()[ocg_reactions_n_chips()].mine = (uint8_t)mine;
                snprintf(ocg_reactions_chips()[ocg_reactions_n_chips()].emoji, sizeof ocg_reactions_chips()[ocg_reactions_n_chips()].emoji,
                         "%s", msg->reactions[i].emoji);
                ocg_reactions_n_chips_set(ocg_reactions_n_chips() + 1);
            }
            cx += cw + 5;
        }
    }
}

/* A centered date label flanked by hairlines, filling a SEP_H band at `y`. */
static void draw_day_sep(ocg_gfx *rt, uint64_t ms, ocg_rectf reg, float y) {
    char lbl[64]; ocg_ui_day_label(ms, lbl, sizeof lbl);
    if (!lbl[0]) return;
    float cy = y + SEP_H / 2, cx = (reg.left + reg.right) / 2;
    float tw = ocg_draw_text_width(lbl, ocg_draw_meta());
    if (tw < 20) tw = 60;
    /* The rule runs the FULL width and the label sits on it in a pill, as
     * Slack's does — breaking the line around bare text left the date looking
     * like a stray word in the transcript rather than a marker on a divider. */
    ocg_draw_fill(rt, ocg_draw_rf(reg.left + 24, cy, reg.right - 24, cy + 1), OCG_COL_BORDER);
    ocg_rectf pill = ocg_draw_rf(cx - tw / 2 - 12, y + 2, cx + tw / 2 + 12, y + SEP_H - 2);
    ocg_draw_fill_round(rt, pill, (pill.bottom - pill.top) / 2, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, pill, (pill.bottom - pill.top) / 2, OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, lbl, ocg_draw_meta(), ocg_draw_rf(pill.left, pill.top + 2, pill.right, pill.bottom),
              OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
}

/* mode: OCG_MSGLIST_MAIN for the transcript, OCG_MSGLIST_THREAD for the thread pane.
 * The thread pane needs the same hit-boxes and scrollbar the main list has —
 * without them its replies were read-only and it could not scroll —
 * but not the date dividers, which only make sense on a day-spanning scroll. */


static void draw_call_event(ocg_gfx *rt, const oca_model *m, const oca_msg *msg, ocg_rectf row) {
    /* A call started here (CALLS.md §1): its message, which says what it is
     * about, follows the call -- Join (Open once in it) while it runs, and the
     * call's page after. */
    if (msg->call_id && m) {
        /* The summary card (CALLS.md §2): while it runs, who is in it and Join
         * (Open once in it); after, who took part and for how long, the
         * recording's Play when it has one, and Details for its page. */
        const oca_call_view *v = oca_model_call(m, msg->call_id);
        int in = (m->in_call || m->call_rejoining) && m->call.call_id == msg->call_id;
        if (in) v = &m->call;
        int live = in || (v && !v->ended);
        const oca_call_hist_view *h = NULL;
        for (size_t i = 0; i < m->n_call_hist; i++) if (m->call_hist[i].call_id == msg->call_id) h = &m->call_hist[i];
        ocg_rectf card = ocg_draw_rf(row.left + 20, row.top + 6, row.right - 20, row.bottom - 6);
        if (card.right - card.left > OCG_UIS(620)) card.right = card.left + OCG_UIS(620);
        ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, live ? OCG_COL_ONLINE : OCG_COL_BORDER, live ? 1.5f : 1.0f);
        float x = card.left + 14, cy1 = card.top + OCG_UIS(20);
        ocg_draw_lucide(rt, OCP_ICON_PHONE, ocg_draw_rf(x, cy1 - OCG_UIS(9), x + OCG_UIS(18), cy1 + OCG_UIS(9)), live ? OCG_COL_ONLINE : OCG_COL_MUTED);
        x += OCG_UIS(28);
        const char *subj = v && v->subject[0] ? v->subject : h && h->subject[0] ? h->subject : msg->body ? msg->body : "Call";
        /* The buttons, right to left. */
        float bx = card.right - 12, by0 = card.top + 10, by1 = card.top + 10 + OCG_UIS(30);
        char aid[48], an[OCW_CALL_SUBJECT_MAX + 40];
        int k = g_n_home < OCG_CH_ROWS_MAX ? g_n_home++ : -1;
        if (k >= 0) g_home_ids[k] = msg->call_id;
        if (live) {
            const char *bl = in ? "Open" : "Join";
            ocg_rectf b = ocg_draw_rf(bx - ocg_msgtext_call_button_w(bl, OCP_ICON_PHONE), by0, bx, by1);
            ocg_msgtext_call_button(rt, b, OCP_ICON_PHONE, bl, !in, 0);
            snprintf(aid, sizeof aid, "call.msg.%llu", (unsigned long long)msg->call_id);
            snprintf(an, sizeof an, "%s: %s", bl, subj);
            if (k >= 0) ocg_msgtext_call_btn_add(b, OCG_CH_JOIN0 + k, aid, an);
            bx = b.left - 8;
        } else {
            ocg_rectf b = ocg_draw_rf(bx - ocg_msgtext_call_button_w("Details", -1), by0, bx, by1);
            ocg_msgtext_call_button(rt, b, -1, "Details", 0, 0);
            snprintf(aid, sizeof aid, "call.msg.%llu", (unsigned long long)msg->call_id);
            snprintf(an, sizeof an, "Details: %s", subj);
            if (k >= 0) ocg_msgtext_call_btn_add(b, OCG_CH_ROW0 + k, aid, an);
            bx = b.left - 8;
            if (h && (h->flags & OCW_CALL_HIST_RECORDING)) {
                ocg_rectf pb = ocg_draw_rf(bx - ocg_msgtext_call_button_w("Play", OCP_ICON_PLAY), by0, bx, by1);
                ocg_msgtext_call_button(rt, pb, OCP_ICON_PLAY, "Play", 1, 0);
                snprintf(aid, sizeof aid, "call.msg.%llu.play", (unsigned long long)msg->call_id);
                snprintf(an, sizeof an, "Play the recording of %s", subj);
                if (k >= 0) ocg_msgtext_call_btn_add(pb, OCG_CH_CARDPLAY0 + k, aid, an);
                bx = pb.left - 8;
            }
        }
        ocg_draw_text(rt, subj, ocg_draw_ui_b(), ocg_draw_rf(x, card.top + 8, bx, card.top + 32), OCG_COL_TEXT);
        /* Who, and how long. */
        char line[200] = "";
        const uint64_t *faces = NULL; int nf = 0;
        if (live && v) {
            char dur[16];
            ocg_msgtext_call_duration(v->started_at, dur, sizeof dur);
            snprintf(line, sizeof line, "%u in it \u00B7 %s", (unsigned)v->n_parts, dur);
            faces = v->parts; nf = v->n_parts < 3 ? v->n_parts : 3;
        } else if (h) {
            unsigned mins = h->ended_at > h->started_at ? (unsigned)((h->ended_at - h->started_at + 59999) / 60000) : 0;
            if (h->n_people <= 1) snprintf(line, sizeof line, "Nobody joined");
            else snprintf(line, sizeof line, "%u took part \u00B7 %u min", (unsigned)h->n_people, mins);
            faces = h->faces; nf = h->n_faces;
        } else {
            char when[24];
            ocg_ui_rel_time(msg->server_time, when, sizeof when);
            snprintf(line, sizeof line, "%s", when);
            /* Over, and not in the history this app holds: it is asked for,
             * once per call, so the card can say who took part and for how long. */
            static uint64_t hist_asked;
            if (!live && msg->call_id && hist_asked != msg->call_id && ocg_ui_client()) {
                hist_asked = msg->call_id;
                oca_client_call_history(ocg_ui_client(), 0);
            }
        }
        float lx = x, ly = card.bottom - OCG_UIS(22);
        if (nf) lx += ocg_msgtext_call_faces(rt, m, faces, nf, lx, ly) + OCG_UIS(8);
        {   /* Recorded, or being recorded: the mark. */
            int rlive = live && v && v->recording;
            int rpast = !live && h && (h->flags & OCW_CALL_HIST_RECORDING);
            if (rlive || rpast) {
                uint64_t rby = in ? m->call.rec_by : v ? v->rec_by : 0;
                float w = ocg_msgtext_rec_mark_w(m, rby, rlive, rlive && in);
                ocg_msgtext_draw_rec_mark(rt, m, card.right - 12 - w, ly, rby, rlive, rlive && in, "card");
            }
        }
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(lx, ly - OCG_UIS(10), bx, ly + OCG_UIS(10)), OCG_COL_MUTED);
        return;
    }
    /* A missed call stored before calls had their own records: said from the
     * reader's side, who missed whom. */
    const char *who = oca_model_user_name(m, msg->author_id);
    int mine = m && msg->author_id == m->user_id;
    char when[24] = "", what[160], line[220];
    ocg_ui_rel_time(msg->server_time, when, sizeof when);
    if (mine) snprintf(what, sizeof what, "Nobody joined your call");
    else      snprintf(what, sizeof what, "You missed a call from %s", (who && who[0]) ? who : "someone");
    snprintf(line, sizeof line, "%s  \u00B7  %s", what, when);
    const char *cb = "Call back";
    float tw = ocg_draw_text_width(line, ocg_draw_meta()), ic = OCG_UIS(16.0f), bw = ocg_draw_text_width(cb, ocg_draw_meta()) + OCG_UIS(18);
    float total = ic + OCG_UIS(8) + tw + OCG_UIS(12) + bw;
    float cx = (row.left + row.right) / 2, x = cx - total / 2;
    if (x < row.left + 20) x = row.left + 20;
    float cy = (row.top + row.bottom) / 2;
    ocg_draw_lucide(rt, OCP_ICON_PHONE_OFF, ocg_draw_rf(x, cy - ic / 2, x + ic, cy + ic / 2), OCG_COL_MUTED);
    ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x + ic + OCG_UIS(8), row.top, x + ic + OCG_UIS(8) + tw, row.bottom), OCG_COL_MUTED);
    /* Call back: a call in this conversation, from here. */
    ocg_rectf b = ocg_draw_rf(x + ic + OCG_UIS(8) + tw + OCG_UIS(12), cy - OCG_UIS(12), x + ic + OCG_UIS(8) + tw + OCG_UIS(12) + bw, cy + OCG_UIS(12));
    if (b.right > row.right - 8) return;
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y()) ? OCG_COL_HOVER : OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    int oa = ocg_draw_meta()->align;
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, cb, ocg_draw_meta(), b, OCG_COL_TEXT);
    ocg_draw_meta()->align = oa;
    char aid[48];
    snprintf(aid, sizeof aid, "call.event.%llu.callback", (unsigned long long)msg->message_id);
    ocg_msgtext_call_btn_add(b, OCG_CC_CALLBACK, aid, "Call back");
}

void ocg_msgtext_draw_msglist(ocg_gfx *rt, const oca_model *m,
                         const oca_msg *msgs, size_t nmsgs, ocg_rectf reg, int mode) {
    int capture = (mode == OCG_MSGLIST_MAIN);
    int thr     = (mode == OCG_MSGLIST_THREAD);
    int hits    = (mode != 0);
    float *scroll     = capture ? ocg_history_scroll_ref()     : &g_thr_scroll;
    float *scroll_max = capture ? &g_scroll_max : &g_thr_scroll_max;
    float pad = 20.0f;
    float x0 = reg.left + pad;
    float content_w = (reg.right - pad) - (x0 + OCG_AVA + 12);
    if (content_w < 80) content_w = 80;

    size_t n = nmsgs, first = 0;
    /* The render window, not a history limit: with paging a channel can
     * hold far more than this, and only the newest CAP are laid out. Raised from
     * 600 so several pages stay reachable by scrolling without re-requesting. */
    enum { CAP = 2000 };
    static float heights[CAP];
    static uint8_t grouped[CAP];
    static uint8_t sep[CAP];       /* a date divider precedes this message */
    if (n > CAP) { first = n - CAP; n = CAP; }

    float total = 0;
    long jump_i = -1; float jump_off = 0;
    for (size_t i = 0; i < n; i++) {
        /* Date dividers only in the main transcript, not the thread/search panes. */
        sep[i] = (uint8_t)(capture && g_pref_daysep && (i == 0 ||
                 !ocg_ui_same_day(msgs[first + i - 1].server_time, msgs[first + i].server_time)));
        grouped[i] = (uint8_t)(!sep[i] && i > 0 &&
                     groups_with(&msgs[first + i - 1], &msgs[first + i]));
        /* Look ahead one: does the message after this one continue it? A date
         * divider between them breaks the group, exactly as sep[] does above. */
        int next_grouped = (i + 1 < n) &&
                           ocg_ui_same_day(msgs[first + i].server_time, msgs[first + i + 1].server_time) &&
                           groups_with(&msgs[first + i], &msgs[first + i + 1]);
        if (msgs[first + i].kind == OCW_MSG_KIND_CALL) {
            heights[i] = msgs[first + i].call_id ? CALL_CARD_H : CALL_EVENT_H;   /* a card; or one centred line */
        } else {
            heights[i] = ocg_msgtext_msg_height(&msgs[first + i], content_w, grouped[i], next_grouped);
        }
        total += (sep[i] ? SEP_H : 0);
        if (capture && g_unread_from && g_unread_chan == ocg_ui_sel() &&
            msgs[first + i].message_id > g_unread_from &&
            (i == 0 || msgs[first + i - 1].message_id <= g_unread_from))
            total += SEP_H;
        if (capture && ocg_history_jump_mid() && msgs[first + i].message_id == ocg_history_jump_mid()) {
            jump_i = (long)i; jump_off = total;      /* distance from content top */
        }
        /* A jump to a date inside the thread lands on its reply here. */
        if (thr && g_thr_jump_mid && msgs[first + i].message_id == g_thr_jump_mid) {
            jump_i = (long)i; jump_off = total;
        }
        total += heights[i];
    }

    float visible = reg.bottom - reg.top;
    *scroll_max = total > visible ? total - visible : 0;

    /* Resolve an armed jump. A message's top sits at
     *   screen_y = (reg.bottom - total) + scroll + jump_off,
     * so placing it a third of the way down the pane solves for scroll. The
     * clamp is what keeps a hit in the newest or oldest screenful sensible
     * rather than scrolling past the end. */
    if (capture && jump_i >= 0) {
        if (ocg_history_jump_quiet()) {
            *scroll = total - jump_off - visible;     /* its top at the pane's top */
        } else {
            *scroll = total - jump_off - visible * 0.66f;
            g_flash_mid = ocg_history_jump_mid();
            g_flash_until = ocg_ui_now_ms() + OCG_MOTION_FLASH_MS;
        }
        ocg_history_jump_mid_set(0);
        ocg_history_jump_quiet_set(0);
    }
    if (thr && jump_i >= 0) {
        *scroll = total - jump_off - visible * 0.66f;
        g_flash_mid = g_thr_jump_mid;
        g_flash_until = ocg_ui_now_ms() + OCG_MOTION_FLASH_MS;
        g_thr_jump_mid = 0;
        g_thr_root_lit = 0;                  /* one thing lit: where the last jump landed */
    }

    if (*scroll > *scroll_max) *scroll = *scroll_max;
    if (*scroll < 0) *scroll = 0;

    /* Resolve the selection into an ordered index range within this list. */
    long sel_lo = -1, sel_hi = -1; uint32_t sel_lo_pos = 0, sel_hi_pos = 0;
    if (capture && g_has_sel) {
        long ai = -1, fi = -1;
        for (size_t i = 0; i < n; i++) {
            if (msgs[first + i].message_id == g_sel_a_mid) ai = (long)i;
            if (msgs[first + i].message_id == g_sel_f_mid) fi = (long)i;
        }
        if (ai >= 0 && fi >= 0) {
            if (ai < fi || (ai == fi && g_sel_a_pos <= g_sel_f_pos)) {
                sel_lo = ai; sel_lo_pos = g_sel_a_pos; sel_hi = fi; sel_hi_pos = g_sel_f_pos;
            } else {
                sel_lo = fi; sel_lo_pos = g_sel_f_pos; sel_hi = ai; sel_hi_pos = g_sel_a_pos;
            }
        }
    }

    float y = (reg.bottom - total) + *scroll;     /* scroll 0 => newest pinned to bottom */
    /* A short thread reads top-down under its parent — pinning one reply to the
     * bottom of the pane leaves a void between it and the "N replies" rule. Only
     * the main transcript keeps the pinned-to-bottom reading for short content. */
    if (mode == OCG_MSGLIST_THREAD && total <= visible) y = reg.top;

    ocg_gfx_clip_push(rt, ocg_draw_gr(reg));
    /* Chip hit-boxes reset unconditionally: the thread pane draws chips too, and
     * only one of the two lists is drawn per frame — resetting only on `capture`
     * would leave the thread's chips pointing at stale rectangles. */
    ocg_reactions_n_chips_set(0);
    g_n_rephits = 0;
    g_n_pollhits = 0;
    ocg_blocks_hits_reset();
    g_n_pollwho = 0;
    g_n_polledit = 0;
    g_n_hrx = 0;
    g_hrx_mid = 0;
    if (capture) {
        ocg_history_n_msgrows_set(0); g_n_thumb_hits = 0; g_n_ts_hits = 0; g_n_thumb_dl = 0; g_n_fwd_hits = 0;
        /* The surface these rows belong to. A row's own rect may start above it
         * or end below it -- that is what scrolling IS -- so the tree publishes
         * the part that lands on the transcript (ocg_access_a11y_publish_scene). */
        ocg_history_msglist_reg_set(reg);
        ocg_history_msglist_drawn_set(1);
        ocg_history_msglist_cid_set(ocg_ui_sel());
    }
    else if (hits) g_n_thrrows = 0;
    for (size_t i = 0; i < n; i++) {
        int divided = 0;   /* a day or "New" divider sits right above this row */
        if (sep[i]) {
            if (y + SEP_H >= reg.top && y <= reg.bottom) {
                draw_day_sep(rt, msgs[first + i].server_time, reg, y);
                if (capture && g_n_sephits < (int)(sizeof g_sephits / sizeof g_sephits[0])) {
                    g_sephits[g_n_sephits].r = ocg_draw_rf(reg.left, y, reg.right, y + SEP_H);
                    /* The divider, as a control: it opens Jump to date, as a click on it does. */
                    char aid[32], lbl[64], nm[96];
                    ocg_ui_day_label(msgs[first + i].server_time, lbl, sizeof lbl);
                    snprintf(aid, sizeof aid, "datesep.%d", g_n_sephits);
                    snprintf(nm, sizeof nm, "%s, jump to a date", lbl);
                    ocg_draw_control(aid, nm, g_sephits[g_n_sephits].r);
                    g_sephits[g_n_sephits++].ms = msgs[first + i].server_time;
                }
            }
            y += SEP_H;
            divided = 1;
        }
        /* The "New" divider sits above the first message past the marker. */
        if (capture && g_unread_from && g_unread_chan == ocg_ui_sel() &&
            msgs[first + i].message_id > g_unread_from &&
            (i == 0 || msgs[first + i - 1].message_id <= g_unread_from)) {
            if (y + SEP_H >= reg.top && y <= reg.bottom) {
                float my = y + SEP_H / 2;
                ocg_draw_fill(rt, ocg_draw_rf(reg.left + 20, my, reg.right - 70, my + 1), OCG_COL_DANGER);
                ocg_draw_meta()->align = ST_ALIGN_RIGHT;
                ocg_draw_text(rt, "New", ocg_draw_meta(),
                          ocg_draw_rf(reg.left + 20, y, reg.right - 20, y + SEP_H), OCG_COL_DANGER);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            y += SEP_H;
            divided = 1;
        }
        if (msgs[first + i].kind == OCW_MSG_KIND_CALL) {
            if (y + heights[i] >= reg.top && y <= reg.bottom)
                draw_call_event(rt, m, &msgs[first + i], ocg_draw_rf(reg.left, y, reg.right, y + heights[i]));
            y += heights[i];
            continue;
        }
        if (y + heights[i] >= reg.top && y <= reg.bottom) {
            float bx = x0 + OCG_AVA + 12;
            float by = y + MSG_PIN(&msgs[first + i]) + MSG_BODY_DY(grouped[i]);
            /* Looked up as the row is drawn, never kept from the measuring
             * above: a long conversation has more messages than the cache
             * holds, and by now an entry may be a later message's. */
            ocg_mlay_ent *lay = ocg_msgtext_body_layout(&msgs[first + i], content_w);
            /* Hover highlight behind the whole row (main transcript only). */
            int row_hot = capture && !g_selecting && g_hover_mid == msgs[first + i].message_id;
            /* Where the keyboard is, lit the same way: the pointer is not the
             * only thing that can be on a row. */
            int row_kb = capture && g_kb_mid && g_kb_mid == msgs[first + i].message_id;
            if (row_hot || row_kb || ocg_menu_about(OCG_MENU_MSG, msgs[first + i].message_id))
                ocg_draw_fill(rt, ocg_draw_rf(reg.left, y, reg.right, y + heights[i]), OCG_COL_HOVER);
            /* The quick reactions, on the row under the pointer: the most frequent
             * action in a chat product, at one press rather than two. The same six
             * the message menu offers and the same toggle, so a strip and a menu
             * cannot disagree about what a press does. Not on a deleted message,
             * which has nothing to react to. */
            if (row_hot && !msgs[first + i].deleted && ocg_menu_n_quick() > 0 && !ocg_ui_pointer_blocked() && !ocg_ui_conv_e2e_locked()) {
                float cell = OCG_UIS(26.0f), pad = OCG_UIS(3.0f);
                float sw = (cell + pad) * (float)ocg_menu_n_quick() + pad;
                /* Straddling the row's top edge, as every chat client places
                 * it; inside the row when a divider is above, or the strip sat
                 * on the day's label. */
                float sx = reg.right - OCG_UIS(16) - sw, sy = y - OCG_UIS(10);
                if (divided || sy < reg.top + OCG_UIS(4)) sy = y + OCG_UIS(4);
                if (sx < reg.left + OCG_UIS(8)) sx = reg.left + OCG_UIS(8);
                ocg_rectf strip = ocg_draw_rf(sx, sy, sx + sw, sy + cell + pad * 2);
                ocg_draw_fill_round(rt, strip, OCG_R_CONTROL, OCG_COL_BASE);
                ocg_draw_stroke_round(rt, strip, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                g_n_hrx = 0;
                g_hrx_mid = msgs[first + i].message_id;
                for (int q = 0; q < ocg_menu_n_quick() && q < 6; q++) {
                    if (!ocg_menu_react_emo()[q]) continue;
                    ocg_rectf c2 = ocg_draw_rf(sx + pad + (cell + pad) * (float)q, sy + pad,
                                  sx + pad + (cell + pad) * (float)q + cell, sy + pad + cell);
                    int mine = ocg_reactions_reaction_is_mine(&msgs[first + i], ocg_menu_react_emo()[q]);
                    if (mine) ocg_draw_fill_round(rt, c2, OCG_R_CONTROL, OCG_COL_SELECT);
                    else if (ocg_draw_in_rect(c2, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y()))
                        ocg_draw_fill_round(rt, c2, OCG_R_CONTROL, OCG_COL_HOVER);
                    ocg_draw_emoji_fmt(rt, ocg_menu_react_emo()[q], ocg_draw_rf(c2.left + 3, c2.top + 1, c2.right - 3, c2.bottom - 1),
                                   ocg_draw_emoji_s());
                    /* The transcript's own hit-box array carries the press, as the
                     * who-reacted pane's chips do: one rule for the direction. */
                    if (ocg_reactions_n_chips() < OCG_REACTIONS_CHIPS_MAX) {
                        ocg_reactions_chips()[ocg_reactions_n_chips()].r = c2;
                        ocg_reactions_chips()[ocg_reactions_n_chips()].mid = msgs[first + i].message_id;
                        ocg_reactions_chips()[ocg_reactions_n_chips()].mine = (uint8_t)mine;
                        snprintf(ocg_reactions_chips()[ocg_reactions_n_chips()].emoji, sizeof ocg_reactions_chips()[0].emoji, "%s", ocg_menu_react_emo()[q]);
                        ocg_reactions_n_chips_set(ocg_reactions_n_chips() + 1);
                    }
                    g_hrx[g_n_hrx].r = c2;
                    g_hrx[g_n_hrx].mine = (uint8_t)mine;
                    snprintf(g_hrx[g_n_hrx].emoji, sizeof g_hrx[0].emoji, "%s", ocg_menu_react_emo()[q]);
                    g_n_hrx++;
                }
            }
            /* A message that names YOU gets the row tinted, which is the
             * "highlighted for the mentioned party" half of REQ-221 — a
             * coloured word alone is easy to scroll past. Same scanner as the
             * notification, so the two always agree about what counted. */
            if (capture && !msgs[first + i].deleted && msgs[first + i].body) {
                /* By name, or by a group this user is in (REQ-308), or by a
                 * broadcast the daemon let notify (REQ-221). */
                if (msgs[first + i].author_id != m->user_id &&
                    oca_model_mentions_me_in(m, msgs[first + i].broadcast_stored, msgs[first + i].body,
                                            strlen(msgs[first + i].body))) {
                    ocg_rectf mr = ocg_draw_rf(reg.left, y, reg.right, y + heights[i]);
                    ocg_gfx_fill(rt, ocg_draw_gr(mr), OCG_COL_ACCENT, 0.10f);
                    ocg_draw_fill(rt, ocg_draw_rf(reg.left, y, reg.left + 3, y + heights[i]), OCG_COL_ACCENT);
                }
            }
            /* Saved for later (REQ-231): a bookmark in the right margin and
             * a faint inverse band. Deliberately NOT the accent used for a mention
             * two blocks up — a message can be both, and if the two tints matched
             * you could not tell which one you were looking at. OCG_COL_SELECT is the
             * theme's "this row is marked" colour, so it inverts correctly in light
             * and dark without a second palette entry.
             *
             * Costs no height: the band reuses the row's rect and the glyph sits in
             * the right margin, outside the body's wrap width. A marker that added a
             * line would shift the transcript under the reader the moment a save
             * landed. */
            if (capture && msgs[first + i].saved) {
                ocg_rectf sr = ocg_draw_rf(reg.left, y, reg.right, y + heights[i]);
                ocg_gfx_fill(rt, ocg_draw_gr(sr), OCG_COL_SELECT, 0.55f);
                ocg_draw_lucide(rt, OCP_ICON_BOOKMARK,
                            ocg_draw_rf(reg.right - 27, by + 1, reg.right - 11, by + 17),
                            OCG_COL_ACCENT);
            }
            /* Being read aloud right now (REQ-291): a band on the row the voice is
             * speaking, so the transcript and what you hear agree. It is state
             * rather than an event, so it does not fade like the jump flash. */
            if (capture && g_listen_msg && msgs[first + i].message_id == g_listen_msg) {
                ocg_rectf lr = ocg_draw_rf(reg.left, y, reg.right, y + heights[i]);
                ocg_gfx_fill(rt, ocg_draw_gr(lr), OCG_COL_ACCENT, 0.14f);
                ocg_draw_fill(rt, ocg_draw_rf(reg.left, y, reg.left + 3, y + heights[i]), OCG_COL_ACCENT);
            }
            /* Jump flash — fades out so it reads as "here it is", not as state.
             * With motion reduced it is held at full strength for its time and
             * then removed, with no fade. */
            if ((capture || thr) && g_flash_mid == msgs[first + i].message_id) {
                uint64_t now = ocg_ui_now_ms();
                if (now < g_flash_until) {
                    float a = ocg_motion_flash_alpha(now, g_flash_until, ocg_ui_motion_reduced());
                    ocg_rectf fr = ocg_draw_rf(reg.left, y, reg.right, y + heights[i]);
                    ocg_gfx_fill(rt, ocg_draw_gr(fr), OCG_COL_NOTICE, a * 0.30f);
                } else {
                    g_flash_mid = 0;
                }
            }
            /* Selection highlight — drawn under the text so it stays readable. */
            if (sel_lo >= 0 && (long)i >= sel_lo && (long)i <= sel_hi && lay) {
                size_t sb = ((long)i == sel_lo) ? sel_lo_pos : 0;
                size_t eb = ((long)i == sel_hi) ? sel_hi_pos : lay->blen;
                if (eb > sb) {
                    st_rect hm[64];
                    int got = st_hit_range(lay->lay, sb, eb - sb, hm, 64);
                    if (got > 64) got = 64;
                    for (int r = 0; r < got; r++) {
                        /* Below a table, where the text is drawn; over a
                         * table's band, nothing -- the grid is lit whole. */
                        float hy = hm[r].y, hc = hy + hm[r].h / 2;
                        int in_band = 0;
                        for (int k = 0; k < lay->ntab; k++)
                            if (hc >= lay->tab[k].band0 && hc < lay->tab[k].band1) in_band = 1;
                        if (in_band) continue;
                        hy = mtab_down(lay, hy);
                        ocg_rectf hr = ocg_draw_rf(bx + hm[r].x, by + hy,
                                      bx + hm[r].x + hm[r].w, by + hy + hm[r].h);
                        ocg_gfx_fill(rt, ocg_draw_gr(hr), OCG_COL_ACCENT, 0.32f);
                    }
                    /* A table is one unit of a selection (MARKDOWN.md §1a):
                     * covered whole, or not at all. */
                    for (int k = 0; k < lay->ntab; k++) {
                        const ocg_mtab *t = &lay->tab[k];
                        if (sb > t->rt.start || eb < t->rt.start + t->rt.len) continue;
                        float vw = t->w < content_w ? t->w : content_w;
                        ocg_rectf hr = ocg_draw_rf(bx, by + t->top + OCG_TAB_GAP, bx + vw, by + t->top + OCG_TAB_GAP + t->h);
                        ocg_draw_fill_round_a(rt, hr, OCG_R_CONTROL, OCG_COL_ACCENT, 0.32f);
                    }
                }
            }
            g_tab_clip = reg; g_tab_thr = !capture;
            ocg_msgtext_draw_message(rt, m, &msgs[first + i], lay, x0, y, content_w, grouped[i]);
            if (hits) {
                int *n = capture ? ocg_history_n_msgrows_ref() : &g_n_thrrows;
                int cap = capture ? OCG_HISTORY_MSGROWS_MAX
                                  : (int)(sizeof g_thrrows / sizeof g_thrrows[0]);
                if (*n < cap) {
                    ocg_msgrow *row = capture ? &ocg_history_msgrows()[*n] : &g_thrrows[*n];
                    row->top = y; row->bot = y + heights[i];
                    row->left = reg.left; row->right = reg.right;
                    row->bx = bx; row->by = by; row->cw = content_w;
                    row->mid = msgs[first + i].message_id;
                    (*n)++;
                }
            }
        }
        y += heights[i];
    }

    /* At the top of what we hold, pull the previous page. Guarded by a
     * single in-flight request and by a per-channel "no more" mark, so this
     * cannot turn a scroll into a request storm. */
    if (capture && *scroll_max > 0.5f && *scroll >= *scroll_max - 1.0f &&
        nmsgs > 0 && ocg_ui_sel() && !g_hist_pending_chan && !ocg_draw_preview()) {
        int done = 0;
        for (int k = 0; k < g_n_hist_exhausted; k++) if (g_hist_exhausted[k] == ocg_ui_sel()) done = 1;
        if (!done) {
            g_hist_pending_chan = ocg_ui_sel();
            g_hist_deadline = ocg_ui_now_ms() + 5000;
            g_hist_before = msgs[0].message_id;
            oca_client_history(ocg_ui_client(), ocg_ui_sel(), msgs[0].message_id);
        }
    }
    if (capture && g_hist_pending_chan == ocg_ui_sel())
        ocg_draw_text(rt, "Loading older messages\u2026", ocg_draw_meta(),
                  ocg_draw_rf(reg.left + 20, reg.top + 4, reg.right - 20, reg.top + 24), OCG_COL_FAINT);

    /* Scrollbar. scroll 0 => pinned bottom => thumb at the bottom of the track;
     * scroll_max => scrolled to top => thumb at top. */
    if (hits) {
        if (*scroll_max > 0.5f && total > 0) {
            float track_top = reg.top + 4, track_h = visible - 8;
            float thumb_h = visible / total * track_h;
            if (thumb_h < 30) thumb_h = 30;
            if (thumb_h > track_h) thumb_h = track_h;
            float travel = track_h - thumb_h;
            float thumb_top = track_top + (1.0f - *scroll / *scroll_max) * travel;
            float sx = reg.right - 10;
            ocg_rectf th = ocg_draw_rf(sx, thumb_top, sx + 6, thumb_top + thumb_h);
            /* Only the main transcript's thumb is draggable; the thread pane
             * scrolls by wheel, so it must not claim the drag hit-box. */
            if (capture) { g_sbar_track_top = track_top; g_sbar_travel = travel; g_sbar_thumb = th; }
            ocg_draw_fill_round(rt, th, OCG_R_PILL, OCG_COL_FAINT);
        } else if (capture) {
            g_sbar_thumb = ocg_draw_rf(0, 0, 0, 0);
        }
    }
    ocg_gfx_clip_pop(rt);
}

int ocg_msgtext_mtab_hit(const oca_msg *msg, const ocg_mlay_ent *e, float cw, float lx, float ly,
                    const ocg_mcell **cell, size_t *pos) {
    int k;
    *cell = NULL; *pos = SIZE_MAX;
    ocg_msgtext_mtab_up(e, ly, &k);
    if (k < 0) return -1;
    const ocg_mtab *t = &e->tab[k];
    float vw = t->w < cw ? t->w : cw;
    float gy = ly - t->top - OCG_TAB_GAP, gx = lx + tscroll_get(msg->message_id, k);
    if (lx < 0 || lx >= vw || gy < 0 || !t->rowy || gy >= t->rowy[t->nrows]) return k;
    uint32_t r = 0;
    while (r + 1 < t->nrows && gy >= t->rowy[r + 1]) r++;
    uint8_t c = 0;
    while (c + 1 < t->rt.cols && gx >= t->colx[c + 1]) c++;
    const ocg_mcell *cl = &t->cell[r * t->rt.cols + c];
    *cell = cl;
    if (!cl->lay) return k;
    bool inside = false, trailing = false;
    size_t p = st_hit_point(cl->lay, gx - t->colx[c] - TAB_PX, gy - t->rowy[r] - TAB_PY,
                            &inside, &trailing);
    if (inside && p < cl->len) *pos = cl->start + p;
    return k;
}

int ocg_msgtext_pos_covered(const oca_msg *msg, size_t pos) {
    const char *b = ocg_msgtext_body_text(msg);
    size_t blen = strlen(b), lead = ocg_msgtext_body_lead(msg);
    if (lead > blen || pos < lead) return 0;
    size_t n = oct_rt_spoilers(b + lead, blen - lead, NULL, 0);
    oct_rt_spoiler *sv = n ? malloc(n * sizeof *sv) : NULL;
    if (!n) return 0;
    if (!sv) return 1;
    n = oct_rt_spoilers(b + lead, blen - lead, sv, n);
    int hit = 0;
    for (size_t k = 0; k < n && !hit; k++)
        hit = pos - lead >= sv[k].hidden && pos - lead < sv[k].hidden + sv[k].hidden_len && !ocg_msgtext_spoiler_shown(msg->message_id, (int)k);
    free(sv);
    return hit;
}

/* This component's state, as the other components reach it. */
float ocg_msgtext_scroll_max(void) { return g_scroll_max; }
float ocg_msgtext_sbar_track_top(void) { return g_sbar_track_top; }
float ocg_msgtext_sbar_travel(void) { return g_sbar_travel; }
float ocg_msgtext_thr_scroll_max(void) { return g_thr_scroll_max; }
int   ocg_msgtext_n_thrrows(void) { return g_n_thrrows; }
int   ocg_msgtext_n_thumb_hits(void) { return g_n_thumb_hits; }
int   ocg_msgtext_n_fwd_hits(void) { return g_n_fwd_hits; }
int   ocg_msgtext_n_thumb_dl(void) { return g_n_thumb_dl; }
int   ocg_msgtext_n_rephits(void) { return g_n_rephits; }
int   ocg_msgtext_n_pollhits(void) { return g_n_pollhits; }
int   ocg_msgtext_n_pollwho(void) { return g_n_pollwho; }
int   ocg_msgtext_n_polledit(void) { return g_n_polledit; }
uint64_t ocg_msgtext_hist_before(void) { return g_hist_before; }
uint64_t ocg_msgtext_hist_deadline(void) { return g_hist_deadline; }
uint64_t ocg_msgtext_hover_mid(void) { return g_hover_mid; }
void     ocg_msgtext_hover_mid_set(uint64_t v) { g_hover_mid = v; }
uint64_t ocg_msgtext_kb_mid(void) { return g_kb_mid; }
void     ocg_msgtext_kb_mid_set(uint64_t v) { g_kb_mid = v; }
uint64_t ocg_msgtext_snip_pending(void) { return g_snip_pending; }
void     ocg_msgtext_snip_pending_set(uint64_t v) { g_snip_pending = v; }
uint64_t ocg_msgtext_thumb_hover(void) { return g_thumb_hover; }
void     ocg_msgtext_thumb_hover_set(uint64_t v) { g_thumb_hover = v; }
uint64_t ocg_msgtext_hist_pending_chan(void) { return g_hist_pending_chan; }
void     ocg_msgtext_hist_pending_chan_set(uint64_t v) { g_hist_pending_chan = v; }
uint64_t ocg_msgtext_unread_from(void) { return g_unread_from; }
void     ocg_msgtext_unread_from_set(uint64_t v) { g_unread_from = v; }
uint64_t ocg_msgtext_unread_chan(void) { return g_unread_chan; }
void     ocg_msgtext_unread_chan_set(uint64_t v) { g_unread_chan = v; }
static uint64_t g_unread_hold;
uint64_t ocg_msgtext_unread_hold(void) { return g_unread_hold; }
void     ocg_msgtext_unread_hold_set(uint64_t v) { g_unread_hold = v; }
uint64_t ocg_msgtext_sel_a_mid(void) { return g_sel_a_mid; }
void     ocg_msgtext_sel_a_mid_set(uint64_t v) { g_sel_a_mid = v; }
uint64_t ocg_msgtext_sel_f_mid(void) { return g_sel_f_mid; }
void     ocg_msgtext_sel_f_mid_set(uint64_t v) { g_sel_f_mid = v; }
uint64_t ocg_msgtext_thr_jump_mid(void) { return g_thr_jump_mid; }
void     ocg_msgtext_thr_jump_mid_set(uint64_t v) { g_thr_jump_mid = v; }

float ocg_msgtext_thr_root_land(uint64_t parent) {
    uint64_t now = ocg_ui_now_ms();
    if (parent && g_thr_jump_mid == parent) {
        g_thr_scroll = 1e9f;                 /* held to the replies' top as they are laid out */
        g_thr_jump_mid = 0;
        g_flash_mid = 0;                     /* one thing lit: where the last jump landed */
        g_thr_root_lit = parent;
        g_thr_root_until = now + OCG_MOTION_FLASH_MS;
    }
    if (!parent || g_thr_root_lit != parent || now >= g_thr_root_until) return 0;
    return ocg_motion_flash_alpha(now, g_thr_root_until, ocg_ui_motion_reduced());
}
uint64_t ocg_msgtext_hrx_mid(void) { return g_hrx_mid; }
void     ocg_msgtext_hrx_mid_set(uint64_t v) { g_hrx_mid = v; }
uint32_t ocg_msgtext_sel_a_pos(void) { return g_sel_a_pos; }
void     ocg_msgtext_sel_a_pos_set(uint32_t pos) { g_sel_a_pos = pos; }
uint32_t ocg_msgtext_sel_f_pos(void) { return g_sel_f_pos; }
void     ocg_msgtext_sel_f_pos_set(uint32_t pos) { g_sel_f_pos = pos; }
int   ocg_msgtext_pref_daysep(void) { return g_pref_daysep; }
int  ocg_msgtext_pref_emoji_text(void) { return g_pref_emoji_text; }
void ocg_msgtext_pref_emoji_text_set(int on) {
    on = on ? 1 : 0;
    if (on != g_pref_emoji_text) { g_pref_emoji_text = on; ocg_msgtext_mlay_drop_all(); }
}
void  ocg_msgtext_pref_daysep_set(int v) { g_pref_daysep = v; }
int   ocg_msgtext_n_home(void) { return g_n_home; }
void  ocg_msgtext_n_home_set(int v) { g_n_home = v; }
int   ocg_msgtext_n_call_btns(void) { return g_n_call_btns; }
void  ocg_msgtext_n_call_btns_set(int v) { g_n_call_btns = v; }
int   ocg_msgtext_n_hist_exhausted(void) { return g_n_hist_exhausted; }
void  ocg_msgtext_n_hist_exhausted_set(int v) { g_n_hist_exhausted = v; }
int   ocg_msgtext_has_sel(void) { return g_has_sel; }
void  ocg_msgtext_has_sel_set(int v) { g_has_sel = v; }
int   ocg_msgtext_selecting(void) { return g_selecting; }
void  ocg_msgtext_selecting_set(int v) { g_selecting = v; }
int   ocg_msgtext_n_sephits(void) { return g_n_sephits; }
void  ocg_msgtext_n_sephits_set(int v) { g_n_sephits = v; }
int   ocg_msgtext_n_hrx(void) { return g_n_hrx; }
void  ocg_msgtext_n_hrx_set(int v) { g_n_hrx = v; }
int   ocg_msgtext_n_splhits(void) { return g_n_splhits; }
void  ocg_msgtext_n_splhits_set(int v) { g_n_splhits = v; }
int   ocg_msgtext_n_morehits(void) { return g_n_morehits; }
void  ocg_msgtext_n_morehits_set(int v) { g_n_morehits = v; }
int   ocg_msgtext_n_todohits(void) { return g_n_todohits; }
void  ocg_msgtext_n_todohits_set(int v) { g_n_todohits = v; }
int   ocg_msgtext_n_tabhits(void) { return g_n_tabhits; }
void  ocg_msgtext_n_tabhits_set(int v) { g_n_tabhits = v; }
int   ocg_msgtext_n_snip_hits(void) { return g_n_snip_hits; }
void  ocg_msgtext_n_snip_hits_set(int v) { g_n_snip_hits = v; }
float ocg_msgtext_thr_scroll(void) { return g_thr_scroll; }
void  ocg_msgtext_thr_scroll_set(float y) { g_thr_scroll = y; }
void  ocg_msgtext_listen_msg_set(uint64_t mid) { g_listen_msg = mid; }
void  ocg_msgtext_n_replierhits_set(int v) { g_n_replierhits = v; }
void  ocg_msgtext_tab_thr_set(int v) { g_tab_thr = v; }
void  ocg_msgtext_n_timehits_set(int v) { g_n_timehits = v; }
void  ocg_msgtext_density_set(float scale) { g_density = scale; }
ocg_rectf ocg_msgtext_sbar_thumb(void) { return g_sbar_thumb; }
ocg_rectf ocg_msgtext_tab_clip(void) { return g_tab_clip; }
void      ocg_msgtext_tab_clip_set(ocg_rectf r) { g_tab_clip = r; }
const ocg_msgrow *ocg_msgtext_thrrows(void) { return g_thrrows; }
const ocg_call_btn *ocg_msgtext_call_btns(void) { return g_call_btns; }
const ocg_thumb_hits *ocg_msgtext_thumb_hits(void) { return g_thumb_hits; }
const ocg_fwd_hits *ocg_msgtext_fwd_hits(void) { return g_fwd_hits; }
const ocg_thumb_dl *ocg_msgtext_thumb_dl(void) { return g_thumb_dl; }
const ocg_sephits *ocg_msgtext_sephits(void) { return g_sephits; }
const ocg_rephits *ocg_msgtext_rephits(void) { return g_rephits; }
const ocg_pollhits *ocg_msgtext_pollhits(void) { return g_pollhits; }
const ocg_pollwho *ocg_msgtext_pollwho(void) { return g_pollwho; }
const ocg_polledit *ocg_msgtext_polledit(void) { return g_polledit; }
const ocg_hrx *ocg_msgtext_hrx(void) { return g_hrx; }
const ocg_splhits *ocg_msgtext_splhits(void) { return g_splhits; }
const ocg_morehits *ocg_msgtext_morehits(void) { return g_morehits; }
const ocg_tabhit *ocg_msgtext_tabhits(void) { return g_tabhits; }
const ocg_snip_hits *ocg_msgtext_snip_hits(void) { return g_snip_hits; }

const oca_attachment *ocg_msgtext_snip_find(uint64_t mid, uint64_t aid, const oca_msg **msg) {
    const oca_model *m = ocg_ui_model();
    const oca_msg *on = NULL;
    for (size_t ci = 0; m && !on && ci < m->n_channels; ci++)
        for (size_t k = 0; !on && k < m->channels[ci].n_msgs; k++)
            if (m->channels[ci].msgs[k].message_id == mid) on = &m->channels[ci].msgs[k];
    for (size_t k = 0; m && !on && k < m->n_thread_msgs; k++)
        if (m->thread_msgs[k].message_id == mid) on = &m->thread_msgs[k];
    if (msg) *msg = on;
    for (int q = 0; on && q < on->n_attach; q++) if (on->attach[q].id == aid) return &on->attach[q];
    return NULL;
}
uint64_t *ocg_msgtext_home_ids(void) { return g_home_ids; }
uint64_t *ocg_msgtext_hist_exhausted(void) { return g_hist_exhausted; }
const ocg_todohits *ocg_msgtext_todohits(void) { return g_todohits; }

int  ocg_msgtext_pref_short_links(void) { return g_pref_short_links; }
void ocg_msgtext_pref_short_links_set(int v) { g_pref_short_links = v ? 1 : 0; }
