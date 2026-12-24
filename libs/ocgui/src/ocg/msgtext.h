/* A message as text: its layout and cache, rich text, inline boxes, spoilers,
 * collapsing, tables, snippets, cards, call events and the day separator,
 * measured and drawn for every view that shows messages. */
#ifndef OCG_MSGTEXT_H
#define OCG_MSGTEXT_H

#include "ocg/ui.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/reactions.h"

#define OCG_AVA         OCG_UIS(36.0f)     /* transcript avatar diameter */

#define OCG_LINE_H      OCG_UIS(19.0f)     /* an extra (reaction/attach) line */

/* Calls home and the call page (CALLS.md §1): a row opens the call's page, its
 * Join joins and its Decline declines; Show older calls; a recording's Play;
 * the transcript's next lines. */
#define OCG_CH_ROWS_MAX 64

#define OCG_CC_MAX_PICK  64

#define OCG_REC_RED 0xE5484D

#define OCG_TAB_GAP   OCG_UIS(6.0f)     /* above and below the grid */

/* Click-to-expand: the thumbnails on screen, and the one being viewed full
 * size. The bitmap is already decoded at native resolution — the transcript
 * merely draws it small — so expanding costs nothing but a bigger destination
 * rect. */
/* `alt`: an image's description, in the model, for this frame; NULL for none. */
typedef struct { ocg_rectf r; uint64_t id; uint64_t mid; int ix; const char *alt; } ocg_thumb_hits;

/* Forward quote cards (REQ-057): clicking one goes to the original, which is
 * the whole point of a reference — the card names the source's files, and this
 * is how a reader reaches them without a download button that would fail for
 * anyone who cannot read that channel. */
typedef struct { ocg_rectf r; uint64_t chan, mid; } ocg_fwd_hits;

typedef struct { ocg_rectf r; int attach_ix; uint64_t mid; } ocg_thumb_dl;

typedef struct { ocg_rectf r; uint64_t ms; } ocg_sephits;

/* The "N replies" row under each thread parent on screen: a click opens the thread. */
typedef struct { ocg_rectf r; uint64_t mid; } ocg_rephits;

/* A poll's option rows on screen, each pressed to vote, and its "See who
 * voted" link (REQ-225); rebuilt every frame like the chips. */
typedef struct { ocg_rectf r; uint64_t mid; uint8_t idx; } ocg_pollhits;

typedef struct { ocg_rectf r; uint64_t mid; } ocg_pollwho;

/* And its "Edit", for the poll's author: opens the poll composer on it. */
typedef struct { ocg_rectf r; uint64_t mid; } ocg_polledit;

/* The strip that appears on the message under the pointer: the quick reactions,
 * one press each (REQ-070). Its cells are hit-tested like a chip and toggle the
 * same way; only the row under the pointer has one, so there is at most one
 * strip on screen. */
typedef struct { ocg_rectf r; char emoji[40]; uint8_t mine; } ocg_hrx;

enum { OCG_CC_MUTE = 2100, OCG_CC_LEAVE, OCG_CC_END, OCG_CC_JOIN, OCG_CC_DECLINE, OCG_CC_INVITE, OCG_CC_NS,
       OCG_CC_MICMENU, OCG_CC_SPKMENU, OCG_CC_HDR, OCG_CC_PLUS, OCG_CC_OPEN, OCG_CC_PICK_GO, OCG_CC_PICK_CANCEL,
       /* The conversation's banner (its Join and Decline act on the conversation
        * shown, not on the call view's), the call view's settings and side panel,
        * and a missed call's Call back; a Calls row's own Join. */
       OCG_CC_BANNER_JOIN, OCG_CC_BANNER_DECLINE, OCG_CC_SETTINGS, OCG_CC_CHAT, OCG_CC_CALLBACK,
       OCG_CC_THREAD,   /* the thread pane's call button (REQ-304) */
       OCG_CC_ROWJOIN0 = 2190,
       OCG_CC_MIC0 = 2200, OCG_CC_SPK0 = 2220, OCG_CC_CONV0 = 2240, OCG_CC_VOLDN0 = 2300, OCG_CC_VOLUP0 = 2340,
       OCG_CC_ROW0 = 2380, OCG_CC_PICK0 = 2420,
       OCG_CC_SHARE = 2500, OCG_CC_SHARE_STOP, OCG_CC_SHARE_FULL, OCG_CC_SHARE_ACTUAL, OCG_CC_SRC0 = 2520,
       /* Cameras (REQ-160): the button, its picker, the grid or the speaker, and
        * the cameras the picker lists. */
       OCG_CC_CAMERA = 2544, OCG_CC_CAMMENU, OCG_CC_LAYOUT, OCG_CC_CAM0 = 2484,
       /* Recording (CALLS.md §8): Record and Stop recording; the notice a
        * joiner of a recorded call is shown first, its Join and Cancel; the
        * call view's way to its page; Calls home's New call. */
       OCG_CC_RECORD = 2504, OCG_CC_REC_JOIN, OCG_CC_REC_CANCEL, OCG_CC_PAGE_OPEN, OCG_CC_HOME_NEW, OCG_CC_HOME_OPEN,
       /* The pre-join screen's microphone and camera, on or off. */
       OCG_CC_PJ_MIC, OCG_CC_PJ_CAM,
       /* Stop recording, on the recording mark; self-view full, small or hidden. */
       OCG_CC_REC_STOP, OCG_CC_SELFVIEW,
       /* The sharer's Allow drawing (CALLS.md §6.10). */
       OCG_CC_SHARE_DRAW,
       /* Several sharing (REQ-161): show one of the others' screens. */
       OCG_CC_SHAREPICK0, OCG_CC_SHAREPICK_LAST = OCG_CC_SHAREPICK0 + 3,
       /* A call's transcript (REQ-306): start or stop it; allow or refuse your own speech. */
       OCG_CC_TRANSCRIBE = 2547, OCG_CC_TRANSCRIBE_ME,
       OCG_CC_CAPTIONS,   /* its lines shown as they are heard, for this viewer */
       OCG_CC_LAST = OCG_CC_CAPTIONS,
       /* This device's camera: its background's blur, the next strength (CALLS.md §7.9). */
       OCG_CC_BLUR = 2519 };
/* The share picker's sources are numbered from OCG_CC_SRC0 up to the cameras. */
_Static_assert((int)OCG_CC_SHAREPICK_LAST < (int)OCG_CC_BLUR && (int)OCG_CC_BLUR < (int)OCG_CC_SRC0,
               "a call command has a share source's number");
/* Signals in a call (CALLS.md §5.8): Raise hand, the React menu, Be right back,
 * and the six reactions; routed to the call view as its other commands are. */
enum { OCG_CC_HAND = 2900, OCG_CC_REACT, OCG_CC_BRB, OCG_CC_REACT0, OCG_CC_SIG_LAST = OCG_CC_REACT0 + 5 };

enum { OCG_CH_MORE = 3100, OCG_CH_TMORE, OCG_CH_PAGE_JOIN, OCG_CH_FILTER0, OCG_CH_BACK = OCG_CH_FILTER0 + 3, OCG_CH_OPENFULL,
       OCG_CH_PLAY0 = 3110, OCG_CH_ROW0 = 3130,
       OCG_CH_JOIN0 = OCG_CH_ROW0 + OCG_CH_ROWS_MAX, OCG_CH_DECLINE0 = OCG_CH_JOIN0 + OCG_CH_ROWS_MAX,
       OCG_CH_CALLBACK0 = OCG_CH_DECLINE0 + OCG_CH_ROWS_MAX,
       OCG_CH_NCRES0 = OCG_CH_CALLBACK0 + OCG_CH_ROWS_MAX,          /* New Call's search results */
       OCG_CH_CARDPLAY0 = OCG_CH_NCRES0 + 32,                   /* a summary card's Play */
       OCG_CH_LAST = OCG_CH_CARDPLAY0 + OCG_CH_ROWS_MAX - 1 };

typedef struct { ocg_rectf r; int cmd; char aid[40]; char name[96]; } ocg_call_btn;

/* The spoilers drawn this frame, for a click and assistive technology.
 * Every spoiler is covered whether or not it finds room here: past the bound one
 * is revealed by the message's "Show spoilers". */
enum { OCG_SPL_HITS = 256 };

typedef struct { ocg_rectf r; uint64_t mid; int k; int shown; int lines; } ocg_splhits;

/* Each cut message's "Show more" (or "Show message") as drawn this frame. */
enum { OCG_MORE_HITS = 32 };
/* A morehit's kind past the cut kinds (1-3): a message's "(edited)", which
 * opens its earlier versions (REQ-051). */
#define OCG_MORE_EDITED 9

typedef struct { ocg_rectf r; uint64_t mid; int kind; } ocg_morehits;

/* ---- inline boxes ------------------------------------------------------------
 * Custom emoji (REQ-072), time tokens (MARKDOWN.md §1c) and colours' swatches
 * (§1g, a box over the `#` alone, drawn as the square and the `#`) are drawn into boxes
 * the layout reserves for them (ARCH-106), every one the text has: a square for
 * an emoji, and for a time a box as wide as its text in this reader's zone,
 * which the draw pass writes in. One id sequence for both, in the order they
 * come in the text. Short of memory a piece gets no box, and its text shows as
 * typed: an emoji's shortcode, a time's moment in UTC. */
typedef struct {
    st_rect  r;      /* where the layout put it */
    uint64_t aid;    /* a custom emoji's image, or 0 for a time */
    int64_t  ms;     /* a time token's moment (MARKDOWN.md §1c) */
    void    *math;   /* a formula laid out (oct_math_box, MARKDOWN.md §1f), its own; or NULL */
    uint8_t  display;/* the formula on its own line, centred in its box */
    uint8_t  cut;    /* the cut end of a long link, drawn "…" (Show long links shortened) */
    uint32_t rgb;    /* a colour's swatch (MARKDOWN.md §1g): OCG_IBOX_COLOR | 0xRRGGBB, or 0 */
} ocg_ibox;
#define OCG_IBOX_COLOR 0x1000000u

/* Show long links shortened (Preferences > Messages, the short_links
 * setting): a bare link over OCG_MSGTEXT_SHORT_LINK characters is drawn as its
 * first OCG_MSGTEXT_SHORT_LINK - 1 and "…". Display only: the message, its
 * selection, copy and the link's address are unchanged. */
#define OCG_MSGTEXT_SHORT_LINK 40
int  ocg_msgtext_pref_short_links(void);
void ocg_msgtext_pref_short_links_set(int v);

/* ---- tables in the transcript (REQ-220, ARCH-100, MARKDOWN.md §1a) --------
 * A pipe table is drawn as a grid, never as its pipes. The body keeps ONE
 * layout over the stored bytes -- selection, copy, hit-testing and the mention
 * offsets all go on addressing it -- and a table's bytes in that layout are
 * hidden, which leaves a band of empty line where the table was. The draw pass
 * blits the body in slices around each band and puts the grid in the band's
 * place, taller or shorter than the band; mtab_down and ocg_msgtext_mtab_up translate
 * between the layout's y and the y the reader sees, and are the only place
 * that difference is known.
 *
 * Each cell is a small layout of its own over a COPY of its bytes, the same
 * length, so a cell offset is the body offset less the cell's start: a `<br>`
 * keeps all its bytes, the first made a newline and the rest hidden. Cells are
 * laid out once per message signature and width and rasterized the first time
 * they are drawn, and a table is bounded (OCG_MTAB_ROWS, OCG_MTAB_CELLS, OCG_MCELL_BYTES)
 * so a 64 KiB one costs one bounded first frame and nothing after it. */
enum { OCG_MTAB_MAX = 16, OCG_MTAB_ROWS = 200, OCG_MTAB_CELLS = 2400, OCG_MCELL_BYTES = 2048 };

/* A spoiler in a cell (MARKDOWN.md §1d), its offsets from the cell's start: `k`
 * is its index among the message's spoilers, as a click, assistive technology
 * and "Show spoilers" know it. Where its lines landed is the layout's. */
typedef struct {
    int     k, shown;
    size_t  start, len, hidden, hidden_len;
    st_rect *r;
    int     nr;
} ocg_mcspl;

typedef struct {
    st_layout *lay;          /* NULL for an empty cell */
    ocg_gfx_tex   *tex;          /* rasterized on its first draw */
    int        pw, ph;
    float      dx, dy;       /* the raster's ink offset (cap_blit) */
    float      w, h;         /* laid out, DIPs */
    size_t     start, len;   /* the cell's bytes in ocg_msgtext_body_text */
    int        nbox;         /* custom emoji and time tokens, as the body boxes them */
    ocg_ibox      *box;
    int        nspl;
    ocg_mcspl     *spl;
} ocg_mcell;

typedef struct {
    oct_rt_table rt;          /* as the dialect read it; offsets into ocg_msgtext_body_text */
    float     band0, band1;  /* the lines the hidden table took, layout y */
    float     top, seg_h;    /* where its segment starts (display y) and how tall */
    float     w, h;          /* the grid at full size */
    float     colx[OCT_RT_TABLE_MAX_COLS + 1];   /* column edges, grid x */
    uint32_t  nrows;         /* rows laid out, the header row among them if drawn */
    uint32_t  more;          /* body rows past the bound, said in one line */
    float    *rowy;          /* nrows + 1 row edges, grid y */
    ocg_mcell    *cell;          /* nrows * cols */
} ocg_mtab;

typedef struct {
    uint64_t   mid;
    uint64_t   sig;       /* body + flags + keyword text, hashed */
    float      cw;
    unsigned   gen, stamp;
    st_layout *lay;
    ocg_gfx_tex   *tex;
    int        pw, ph;
    float      mh;        /* height as drawn, DIPs: the layout's, each table's band
                           * swapped for its grid */
    size_t     blen;      /* body byte length (selection clamps to it) */
    /* the inline boxes (custom emoji, time tokens): where they landed, and
     * what each draws; the entry's own, freed with it */
    int        nbox;
    ocg_ibox      *box;
    int        ntab;      /* tables drawn as grids (MARKDOWN.md §1a) */
    ocg_mtab      *tab;
    /* spoilers (MARKDOWN.md §1d), however many: each one's lines, layout-relative,
     * whether it was laid out covered, and a block's label (offset into
     * ocg_msgtext_body_text). Both are the entry's own, freed with it. */
    int        nspl;
    struct mspl { st_rect *r; int nr; int shown; size_t label, label_len; } *spl;
    /* cut short (CLIENT.md "Long messages"): 1 folded away by this reader, 2
     * long, else 0; and where its "Show ..." line landed, layout-relative */
    int        cutkind;
    st_rect    more_r;
    st_rect    edit_r;   /* its "(edited)", clicked for the versions (REQ-051) */
} ocg_mlay_ent;

/* Every task of a full list, and its Add and Rename, with room for a few lists on screen. */
typedef struct { ocg_rectf r; uint64_t mid, cid; int task; } ocg_todohits;

/* A table wider than the transcript scrolls across inside its own frame, and
 * nothing else in the message does (MARKDOWN.md §1a). The offset is the
 * reader's, kept per (message, table) across frames and clamped where it is
 * drawn, since the width it is clamped to is only known there. */
enum { OCG_TSCROLL_N = 64, OCG_TABHITS = 64 };

/* Every grid drawn this frame: its frame (grid coordinates are frame.left -
 * scroll, frame.top), the part of it on screen, and how far it scrolls -- what
 * the wheel, the context menu and assistive technology ask about. */
typedef struct {
    uint64_t mid;
    int      idx, thr;        /* the table's index in the body; drawn in the thread pane */
    float    cw;              /* the width its message was laid out at */
    ocg_rectf    frame, vis;
    float    scroll, max;
} ocg_tabhit;

typedef struct { ocg_rectf r; uint64_t aid; uint64_t mid; ocg_rectf edit; } ocg_snip_hits;   /* edit: its Edit, empty for none */

enum { OCG_MSGLIST_MAIN = 1, OCG_MSGLIST_THREAD = 2 };

float ocg_msgtext_scroll_max(void);
uint64_t ocg_msgtext_hover_mid(void);
void     ocg_msgtext_hover_mid_set(uint64_t v);
/* The message the KEYBOARD is on (0 = none), moved with Ctrl+Up/Ctrl+Down. It is
 * what Shift+F10 and the Menu key open the actions for: pin, save, forward, copy
 * link, edit, delete, mark unread and react had no route but a right-click
 * (REQ-264). Drawn lit like a hovered row, so where the keyboard is is visible. */
uint64_t ocg_msgtext_kb_mid(void);
void     ocg_msgtext_kb_mid_set(uint64_t v);
/* Custom transcript scrollbar (drawn over the scene). Geometry is captured
 * each paint so the mouse handlers can hit-test and drag the thumb. */
ocg_rectf ocg_msgtext_sbar_thumb(void);
float ocg_msgtext_sbar_track_top(void);
float ocg_msgtext_sbar_travel(void);
int   ocg_msgtext_pref_daysep(void);
int  ocg_msgtext_pref_emoji_text(void);          /* "Show emoji as text" */
void ocg_msgtext_pref_emoji_text_set(int on);
void  ocg_msgtext_pref_daysep_set(int v);
/* The same, for the thread pane — replies were read-only because the
 * pane recorded no hit-boxes at all. Its own scroll offset, so opening a thread
 * does not disturb where the transcript was. */
const ocg_msgrow *ocg_msgtext_thrrows(void);
int   ocg_msgtext_n_thrrows(void);
float ocg_msgtext_thr_scroll(void);
void  ocg_msgtext_thr_scroll_set(float y);
float ocg_msgtext_thr_scroll_max(void);
uint64_t *ocg_msgtext_home_ids(void);                /* OCG_CH_ROWS_MAX of them, ocg_msgtext_n_home() set */
int   ocg_msgtext_n_home(void);
void  ocg_msgtext_n_home_set(int v);
const ocg_call_btn *ocg_msgtext_call_btns(void);
int   ocg_msgtext_n_call_btns(void);
void  ocg_msgtext_n_call_btns_set(int v);
/* An audio clip's player in a message (REQ-273): where its play button and
 * scrubber were drawn. */
typedef struct { ocg_rectf play, track; uint64_t aid; } ocg_clip_hit;
/* What the playing clip is doing, told by its player each tick (0: none). */
void ocg_msgtext_clip_state_set(uint64_t aid, uint32_t pos_ms, uint32_t dur_ms, int playing, int loading);
/* A press at (x, y) on a clip's player: its attachment, and *seek the fraction
 * along the scrubber, or -1 for play and pause. 1 when one was hit. */
int ocg_msgtext_clip_hit(float x, float y, uint64_t *aid, float *seek);
void ocg_msgtext_clip_hits_reset(void);   /* each frame, before drawing */
const ocg_thumb_hits *ocg_msgtext_thumb_hits(void);
int   ocg_msgtext_n_thumb_hits(void);
const ocg_fwd_hits *ocg_msgtext_fwd_hits(void);
int   ocg_msgtext_n_fwd_hits(void);
uint64_t ocg_msgtext_snip_pending(void);
void     ocg_msgtext_snip_pending_set(uint64_t v);
/* The fetch of snippet `id` was answered that there is none to show; and all of it
 * forgotten, the one asked for too, as when the workspace on screen is another. */
void     ocg_msgtext_snip_missed(uint64_t id);
void     ocg_msgtext_snips_retry(void);
#define OCG_MSGTEXT_SNIP_FAILED_MAX 32
/* Slack's pattern: the image itself is the click target for a bigger view, and
 * saving it is a button that appears on hover — so the affordance is there when
 * you look for it and out of the way when you are reading. */
uint64_t ocg_msgtext_thumb_hover(void);
void     ocg_msgtext_thumb_hover_set(uint64_t v);
const ocg_thumb_dl *ocg_msgtext_thumb_dl(void);
int   ocg_msgtext_n_thumb_dl(void);
/* paging older history. One request in flight at a time, and a
 * remembered "we reached the top" so we stop asking a channel that has no more. */
uint64_t ocg_msgtext_hist_pending_chan(void);
void     ocg_msgtext_hist_pending_chan_set(uint64_t v);
/* paging older history. One request in flight at a time, and a
 * remembered "we reached the top" so we stop asking a channel that has no more. */
uint64_t ocg_msgtext_hist_before(void);
uint64_t ocg_msgtext_hist_deadline(void);
uint64_t *ocg_msgtext_hist_exhausted(void);          /* 32 of them */
int   ocg_msgtext_n_hist_exhausted(void);
void  ocg_msgtext_n_hist_exhausted_set(int v);
int      ocg_msgtext_muted_fold(const oca_model *m, const oca_msg *msg);
uint64_t ocg_msgtext_unread_from(void);
void     ocg_msgtext_unread_from_set(uint64_t v);
uint64_t ocg_msgtext_unread_chan(void);
void     ocg_msgtext_unread_chan_set(uint64_t v);
/* The conversation marked unread ("Unread from here") while on screen: it is
 * not marked read again by being on screen until it is left or written in. */
uint64_t ocg_msgtext_unread_hold(void);
void     ocg_msgtext_unread_hold_set(uint64_t v);
/* Transcript text selection (sdltext hit-testing over the custom surface).
 * Anchor/focus are (message id, UTF-16 offset); order is resolved at draw time. */
uint64_t ocg_msgtext_sel_a_mid(void);
void     ocg_msgtext_sel_a_mid_set(uint64_t v);
/* Transcript text selection (sdltext hit-testing over the custom surface).
 * Anchor/focus are (message id, UTF-16 offset); order is resolved at draw time. */
uint64_t ocg_msgtext_sel_f_mid(void);
void     ocg_msgtext_sel_f_mid_set(uint64_t v);
uint32_t ocg_msgtext_sel_a_pos(void);
void     ocg_msgtext_sel_a_pos_set(uint32_t pos);
uint32_t ocg_msgtext_sel_f_pos(void);
void     ocg_msgtext_sel_f_pos_set(uint32_t pos);
int   ocg_msgtext_has_sel(void);
void  ocg_msgtext_has_sel_set(int v);
int   ocg_msgtext_selecting(void);
void  ocg_msgtext_selecting_set(int v);
/* The reply the thread pane is to scroll to and flash, once it is drawn there;
 * given up at the deadline when the thread never shows it. */
uint64_t ocg_msgtext_thr_jump_mid(void);
void     ocg_msgtext_thr_jump_mid_set(uint64_t v);
/* The same for the thread's first message, `parent`, which the pane draws above
 * the replies rather than among them: an armed jump to it scrolls the replies
 * to their top and starts the flash. Called as the pane is drawn; the strength
 * (0 to 1) `parent` is to be lit at now. */
float ocg_msgtext_thr_root_land(uint64_t parent);
const ocg_sephits *ocg_msgtext_sephits(void);
int   ocg_msgtext_n_sephits(void);
void  ocg_msgtext_n_sephits_set(int v);
void  ocg_msgtext_listen_msg_set(uint64_t mid);
const ocg_rephits *ocg_msgtext_rephits(void);
int   ocg_msgtext_n_rephits(void);
void  ocg_msgtext_n_replierhits_set(int v);
const ocg_pollhits *ocg_msgtext_pollhits(void);
int   ocg_msgtext_n_pollhits(void);
const ocg_pollwho *ocg_msgtext_pollwho(void);
int   ocg_msgtext_n_pollwho(void);
const ocg_polledit *ocg_msgtext_polledit(void);
int   ocg_msgtext_n_polledit(void);
const ocg_hrx *ocg_msgtext_hrx(void);
int   ocg_msgtext_n_hrx(void);
void  ocg_msgtext_n_hrx_set(int v);
uint64_t ocg_msgtext_hrx_mid(void);
void     ocg_msgtext_hrx_mid_set(uint64_t v);
const ocg_splhits *ocg_msgtext_splhits(void);
int   ocg_msgtext_n_splhits(void);
void  ocg_msgtext_n_splhits_set(int v);
const ocg_morehits *ocg_msgtext_morehits(void);
int   ocg_msgtext_n_morehits(void);
void  ocg_msgtext_n_morehits_set(int v);
/* Vertical layout of a message block. An ungrouped message gets an even top
 * margin (so the avatar/name isn't jammed against the block top) matching the
 * bottom pad; grouped continuations stay tight. */
/* Message density. It scales the BLOCK MARGINS only — never the line
 * height or the font — because "compact" means fitting more messages on screen,
 * and shrinking the text to do that is a text-size preference wearing the wrong
 * name. The two are separate settings for that reason. */
void  ocg_msgtext_density_set(float scale);
const ocg_todohits *ocg_msgtext_todohits(void);     /* ocg_msgtext_n_todohits() of them */
int   ocg_msgtext_n_todohits(void);
void  ocg_msgtext_n_todohits_set(int v);
const ocg_tabhit *ocg_msgtext_tabhits(void);
int   ocg_msgtext_n_tabhits(void);
void  ocg_msgtext_n_tabhits_set(int v);
ocg_rectf ocg_msgtext_tab_clip(void);
void      ocg_msgtext_tab_clip_set(ocg_rectf r);
void  ocg_msgtext_tab_thr_set(int v);
void  ocg_msgtext_n_timehits_set(int v);
const ocg_snip_hits *ocg_msgtext_snip_hits(void);
/* Message `mid`'s attachment `aid`, wherever the message is loaded, and the
 * message itself in `*msg` (may be NULL). NULL when it is not. */
const oca_attachment *ocg_msgtext_snip_find(uint64_t mid, uint64_t aid, const oca_msg **msg);
int   ocg_msgtext_n_snip_hits(void);
void  ocg_msgtext_n_snip_hits_set(int v);

/* The channel a `#name` reference points at, or 0.
 *
 * Only one the user can actually reach: a reference resolves against the
 * channels this client HAS, which is the set they are in plus the public ones
 * the directory gave them. A name that matches nothing -- a channel on another
 * workspace, a private one they are not in, or a word that was never a channel
 * -- stays ordinary text, because a link that goes nowhere is worse than no
 * link. DMs are excluded: they have no name to write. */
/* Is byte `pos` inside a URL? A fragment is spelled exactly like a reference --
 * `https://example.com/#general` -- and the '@' rule's word boundary does not
 * catch it, because the byte before the '#' is a '/'. The URL owns those bytes:
 * it is one address, it opens a browser, and a bold segment in the middle of it
 * claiming otherwise is the link equivalent of two things sharing one name. */
int ocg_msgtext_pos_in_link(const char *u8, size_t blen, size_t pos);
uint64_t ocg_msgtext_chanref_resolve(const char *name);
/* Shared chrome for the Activity and Later views: a title bar, then rows. */
/* As ocg_msgtext_view_header, its title and subtitle ending at `text_right`
 * (shortened with an ellipsis), for a header with buttons of its own there. */
ocg_rectf ocg_msgtext_view_header_to(ocg_gfx *rt, ocg_rectf reg, const char *title, const char *sub, float text_right);
ocg_rectf ocg_msgtext_view_header(ocg_gfx *rt, ocg_rectf reg, const char *title,
                               const char *sub);
int ocg_msgtext_call_btn_add(ocg_rectf r, int cmd, const char *aid, const char *name);
void ocg_msgtext_call_duration(uint64_t started_at, char *out, size_t cap);
/* A labelled button: filled when `on`, with an optional icon. `danger` 1 is the
 * filled red of Leave; 2 an outlined red, for the rarer and wider End. */
void ocg_msgtext_call_button(ocg_gfx *rt, ocg_rectf b, int icon, const char *label, int on, int danger);
float ocg_msgtext_call_button_w(const char *label, int icon);
void ocg_msgtext_rec_mark_text(const oca_model *m, uint64_t by, int live, char *out, size_t cap);
float ocg_msgtext_rec_mark_w(const oca_model *m, uint64_t by, int live, int stop);
ocg_rectf ocg_msgtext_draw_rec_mark(ocg_gfx *rt, const oca_model *m, float left, float cy, uint64_t by, int live, int stop,
                           const char *where);
/* One row's faces: up to three of who took part, overlapping, at `x`. Returns
 * the width they take. */
float ocg_msgtext_call_faces(ocg_gfx *rt, const oca_model *m, const uint64_t *faces, int n, float x, float cy);
int ocg_msgtext_ed_is_space(ocg_wch c);
/* The run around `pos` — a word, or the whitespace between two. UTF-16 offsets,
 * which is what both callers already index in (the field's buffer, and the
 * transcript's body layout). */
void ocg_msgtext_word_bounds(const ocg_wch *s, int len, int pos, int *a, int *b);
/* A cell's text as it reads, each spoiler in `spl` that is covered as an excerpt
 * says it (MARKDOWN.md §1d). Returns its length. */
size_t ocg_msgtext_tcell_plain(const char *b, size_t start, size_t len, const ocg_mcspl *spl, int nspl, char *out, size_t cap);
/* Slack's empty states are art, a sentence and a way out. Ours are the sentence
 * and the way out — a headline, a line of explanation and the button that
 * starts the thing the pane is empty of. The illustration is the part we cannot
 * match without shipping artwork, and a grey line of text where Slack has a
 * pencil is a worse pane than one that at least tells you what goes here. */
/* `icon` is an OCP_ICON_* drawn large and faint above the title — the native
 * stand-in for the illustration Slack puts here. An empty pane with two lines of
 * grey text and nothing else reads as a pane that failed to load. */
void ocg_msgtext_draw_empty(ocg_gfx *rt, ocg_rectf body, int icon,
                             const char *title, const char *sub, const char *cta,
                             ocg_rectf *out_btn);
/* One row of any of the three lists: an icon, where it is going or went, the
 * time on the right, and the first line of what it says. Slack's Sent rows and
 * ours are the same shape because the question is the same one. */
void ocg_msgtext_draw_msgish_row(ocg_gfx *rt, const oca_model *m, ocg_rectf row,
                            uint64_t channel_id, const char *body, const char *when,
                            int icon, uint32_t icon_col, const char *note);
int ocg_msgtext_is_video_msg(const oca_attachment *a);
const char *ocg_msgtext_snip_text(uint64_t id, size_t *len);
int ocg_app_snip_failed(uint64_t id);
/* Keep fetched bytes as text: ownership of `d` passes here. */
void ocg_msgtext_snip_store(uint64_t id, uint8_t *d, size_t n);
/* Ask for a snippet's text, unless it is here, asked for, or known lost. */
void ocg_msgtext_snip_want(uint64_t id);
/* A video message's transcript under it (VIDEO-MESSAGES.md §10b): a click on
 * its "Transcript" row opens or folds its lines. 1 when the click was one. */
int  ocg_msgtext_transcript_click(float x, float y);
const char *ocg_msgtext_body_text(const oca_msg *msg);
/* Bytes of ocg_msgtext_body_text that are the actor's name and the space after it: the
 * markup in an action is the author's, not the name's, so the scanners start
 * past it (REQ-058). 0 for anything else. */
size_t ocg_msgtext_body_lead(const oca_msg *msg);
/* How many spoilers the transcript draws in `msg`, past an action's name: they
 * are numbered the same way everywhere. */
size_t ocg_msgtext_msg_spoilers(const oca_msg *msg);
/* Is there any text to show? An attachment-only message has none — ocg_msgtext_body_text()
 * hands back a single space so sdltext always has something to measure, and
 * both the height calculation and the draw pass then advanced by a full line for
 * it, leaving an empty row between the author name and the file. The layout is
 * still built (selection and hit-testing want a span); it is just neither drawn
 * nor reserved. A tombstone DOES have text — "(message deleted)" — so it keeps
 * its line. */
int ocg_msgtext_msg_has_body(const oca_msg *msg);
/* Apply the parsed spans to `lay`, built from `u8` — byte offsets end to end,
 * which is the whole reason sdltext speaks them (ARCH-106): the spans the
 * scanner returns are applied as they are, with no offset transcoding to get
 * subtly wrong. `dim_delims` asks for block markers to be dimmed; inline
 * delimiters are always collapsed (st_range_hide). */
/* `base`: where u8 starts in the layout's text -- past an action's name
 * (REQ-058), else 0. */
void ocg_msgtext_apply_richtext(st_layout *lay, const char *u8, size_t blen, int editing, size_t base);
int ocg_msgtext_spoiler_shown(uint64_t mid, int k);
void ocg_msgtext_spoiler_toggle(uint64_t mid, int k);
/* `t` from byte `s` to byte `e`, for the clipboard (MARKDOWN.md §1d): each spoiler
 * of message `mid` this reader has not revealed is its covered form, "[spoiler]"
 * or "[spoiler: Label]" as oct_rt_plain_excerpt writes it, however little of it
 * the range takes in; one revealed is copied as written. The spoilers are those
 * of `t` past `lead` bytes (an action's name), numbered as the transcript numbers
 * them (ocg_msgtext_msg_spoilers). A malloc'd string, or NULL on no memory. Every copy of a
 * message's text goes through here. */
char *ocg_msgtext_copy_covered(uint64_t mid, const char *t, size_t lead, size_t s, size_t e);
/* `t` (`nt` tables of a body whose spoilers are `sv`) less those in a covered
 * spoiler, which stay text under its cover: a grid would be drawn over it, for
 * all to read. Returns how many are left. */
int ocg_msgtext_tables_uncovered(uint64_t mid, const oct_rt_spoiler *sv, size_t nsv, oct_rt_table *t, int nt);
void ocg_msgtext_msg_expand(uint64_t mid, int on);
/* Drawn y -> layout y, or the table there: *tab is its index, or -1 when the
 * point is on the text, whose layout y is returned. */
float ocg_msgtext_mtab_up(const ocg_mlay_ent *e, float dy, int *tab);
void ocg_msgtext_mlay_drop_all(void);
/* Whether body offset `pos` (past the lead, as the scanners report it) is in
 * one of the tables `t`. */
int ocg_msgtext_in_tables(const oct_rt_table *t, int nt, size_t pos);
/* Build (or fetch) the styled layout + raster for `msg` at content width `cw`.
 * The layout carries: markdown spans, the faint inline "(edited)", @mention
 * and keyword accents, and an inline BOX per custom emoji — the real
 * mechanism (ARCH-106) for the space the old transparent-glyph trick faked. */
ocg_mlay_ent *ocg_msgtext_body_layout(const oca_msg *msg, float cw);

/* The words of an app's blocks (in the message format, `md`), laid out and
 * drawn as a message's body is, cached under `key`: the renderer handed to
 * ocg_blocks_set_rich wherever blocks are drawn. Their height. */
float ocg_msgtext_blocks_rich(ocg_gfx *rt, uint64_t key, const char *md, float x, float y, float w);
/* Past its deadline, by this machine's clock; the daemon's is the one that
 * refuses a late vote, so a few seconds' disagreement costs only a refusal. */
int ocg_msgtext_poll_closed(const oca_poll_view *p);
/* Whether "Create a poll" is offered: the daemon stores polls, and the open
 * conversation is one that can carry one -- an encrypted DM carries text only. */
int ocg_msgtext_poll_offered(const oca_model *m);
/* A message's rendered height for a given content width. Its body's layout is
 * the cache's, and measuring another message may drop it: whoever draws the
 * message looks it up again, as it draws (ocg_msgtext_body_layout). */
float ocg_msgtext_msg_height(const oca_msg *msg, float content_w, int grouped,
                        int next_grouped);
float *ocg_msgtext_tscroll_ref(uint64_t mid, int idx, int make);
/* Table `k` of `e` as a grid, its segment's top at `y`: a rounded frame of the
 * transcript's own border colour, the header row (when there is one) bold on a
 * faint fill, rules between rows and columns, each cell padded and aligned as
 * its column says, and a thin scrollbar under the frame when the grid is wider
 * than `cw`. */
void ocg_msgtext_mtab_draw(ocg_gfx *rt, const oca_msg *msg, ocg_mlay_ent *e, int k, float x, float y, float cw);
/* Hovering a replier's face on a thread's row names them (REQ-060). */
void ocg_msgtext_replier_tip_draw(ocg_gfx *rt, float W);
void ocg_msgtext_time_tip_draw(ocg_gfx *rt, float W);
/* The hovered image's description, as a tip over it. */
void ocg_msgtext_alt_tip_draw(ocg_gfx *rt, float W);
/* A message body laid out by ocg_msgtext_body_layout, drawn with its top left at tx,by:
 * spoilers' covers, the text (split round its tables when it has any), its
 * custom emoji and time tokens, and a covered block's caption. The
 * transcript's, and the composer's Preview's. Returns the height it took. */
float ocg_msgtext_body_draw(ocg_gfx *rt, const oca_msg *msg, ocg_mlay_ent *body, float tx, float by,
                       float content_w, float right);
/* Draw lines of code from `first` (0-based), at most `max`, from `y` down, one
 * `lh` each, cut at `right`; coloured by `toks`, which the whole text was lexed
 * into. A tab is four spaces. Returns the number of lines in the text. */
int ocg_msgtext_draw_code_lines(ocg_gfx *rt, const char *s, size_t n, const oct_lex_tok *toks, size_t nt,
                           float x, float y, float right, float lh, int first, int max);
void ocg_msgtext_draw_message(ocg_gfx *rt, const oca_model *m, const oca_msg *msg,
                         ocg_mlay_ent *body, float x0, float y, float content_w,
                         int grouped);
/* Bottom-pinned, wheel-scrolled render of a message array into `reg`. When
 * `capture` is set, records per-message hit-boxes for the context menu. */
void ocg_msgtext_draw_msglist(ocg_gfx *rt, const oca_model *m,
                         const oca_msg *msgs, size_t nmsgs, ocg_rectf reg, int mode);
/* The cell of a message's table under a point, the point relative to the
 * body's top-left as drawn: returns the table's index, or -1 off every grid.
 * *cell gets the cell (NULL on a rule, the "more" line or the margin), *pos the
 * body offset of the character under the point, or SIZE_MAX off its text. */
int ocg_msgtext_mtab_hit(const oca_msg *msg, const ocg_mlay_ent *e, float cw, float lx, float ly,
                    const ocg_mcell **cell, size_t *pos);
/* Is body offset `pos` under a covered spoiler (MARKDOWN.md §1d)? What is under a
 * cover answers no hover and no click: its address or its channel would show. */
int ocg_msgtext_pos_covered(const oca_msg *msg, size_t pos);

#endif /* OCG_MSGTEXT_H */
