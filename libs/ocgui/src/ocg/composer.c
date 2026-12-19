/* The composer, our own editor (ARCH-98): the text, its formatting and rich
 * text, input and IME, autocomplete, paste, the caret, drafts, the send path
 * and the broadcast check. */

#include "ocg/composer.h"
#include "ocg/split.h"
#include "oca/pdm.h"
#include "oca/smartpunct.h"
#include "ocg/composer.priv.h"
#include "ocg/bars.h"
#include "ocg/crash.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "oct/spell.h"

/* The formatting toolbar on top, then attach, emoji, the text ocg_field
 * and send on the bottom row. The box grows downward as the message wraps, to
 * COMPOSER_MAX_LINES, with both rows staying put — so a tall composer reads as
 * the same control that grew, not a different arrangement.
 *
 *   margin-top | toolbar | pad | max(text, button) | pad | margin-bottom
 */
#define COMPOSER_MT     OCG_UIS(12.0f)    /* above the box */

#define COMPOSER_MB     OCG_UIS(16.0f)    /* below it */

#define COMPOSER_GLYPH  OCG_UIS(16.0f)    /* the icon inside one */

#define COMPOSER_LINE   OCG_UIS(20.0f)    /* one wrapped line of text */

#define COMPOSER_MAX_LINES 4

#define COMPOSER_CHROME (COMPOSER_MT + OCG_COMPOSER_TB + OCG_COMPOSER_PAD * 2 + OCG_COMPOSER_GAP + \
                         OCG_COMPOSER_ACTIONS + COMPOSER_MB)

/* Resting height: one line of text. The buttons no longer set a floor, having
 * moved out of the field's row. */
#define COMPOSER_H      (COMPOSER_CHROME + 22.0f)

#define ED_UNDO  16

/* Undo/redo: whole-text snapshots. A message is at most OCG_ED_MAX units, so a
 * snapshot is 8KB and sixteen of them is cheaper than the bookkeeping a
 * per-edit journal needs — and it cannot get out of step with the buffer. */
typedef struct { ocg_wch t[OCG_ED_MAX + 1]; int len, caret; } ed_snap;

/* One byte per UTF-16 unit of `ed`: 0 visible, ED_H_OPEN an invisible OPENING
 * delimiter, ED_H_CLOSE an invisible closing one. Rebuilt from the shared
 * parser, so "what is hidden" and "what is markup" cannot disagree — the same
 * reason the mention scanner is shared.
 *
 * Which END a delimiter is matters exactly once, in ed_caret_for_typing(), and
 * it is the difference between typing at the edge of a bold word extending it
 * and typing there falling out of it. */
#define ED_H_OPEN  1

#define ED_H_CLOSE 2

#define ED_SPOILER_DELIM(ch) ((ch) == u'>' || (ch) == u'!' || (ch) == u'<')

typedef struct { char *p; size_t n, cap; int bad; } ed_mdbuf;

/* ---- the card a table is drawn as in the ocg_field (MARKDOWN.md §6) -------------
 * Compact on purpose: the grid's look from the transcript -- the header row
 * shaded and bold, each column aligned as the table says, rules between --
 * at the size of a few lines of the field, with the first rows and a line
 * that says how much more there is. Edit and Remove sit top right, beside the
 * grid rather than over it. A cell reads as it will once sent: its delimiters
 * and escapes gone, a line break a space, cut with an ellipsis. */
#define CARD_PX     OCG_UIS(8.0f)                       /* a cell's padding across */

#define CARD_RH     (ocg_draw_ui()->line_h + OCG_UIS(6.0f))      /* a row */

#define CARD_FOOT   (ocg_draw_meta()->line_h + OCG_UIS(10.0f))   /* the line under the grid */

#define CARD_BTN    OCG_UIS(26.0f)

#define CARD_BTNCOL (2 * CARD_BTN + OCG_UIS(16.0f))     /* the buttons' column, right of the grid */

#define CARD_INSET  OCG_UIS(3.0f)                       /* above and below it, inside its lines */

#define CARD_INX    OCG_UIS(4.0f)                       /* ...and either side, inside its box: room for the caret */

#define CARD_COLMIN OCG_UIS(48.0f)

#define CARD_COLMAX OCG_UIS(170.0f)

typedef struct {
    ocg_wch   ch;                          /* the slot character */
    int      at;                          /* its index in ed */
    size_t   xb;                          /* the layout byte its box sits on */
    int      lines;                       /* ocg_field lines it takes */
    float    w, h, gw;                    /* the card, and the grid in it */
    float    colw[OCA_TABLE_MAX_COLS];
    uint8_t  ncols, nrows;                /* drawn: columns, and rows with the header */
    uint32_t first;                       /* the first row drawn: 0 the header, else 1 */
} ed_card;

/* The measure of each slot's card, kept: a table never changes in its slot,
 * so it is measured again only for a new width or a new text size. */
typedef struct { unsigned slot_gen; float avail; unsigned gen; ed_card c; } ed_cardc;

typedef struct { uint8_t *p; size_t n, cap; int bad; } png_sink_t;

/* A table as a picture of itself (MARKDOWN.md §6): laid out as a message body
 * under an id no message has, so it is the transcript's own grid -- the same
 * widths, header, alignment and cell formatting -- drawn off screen on the
 * conversation's background with a margin, and encoded as a PNG. NULL when
 * the renderer cannot, or the picture would be past what a texture holds. */
#define TABLE_PNG_MID (UINT64_MAX - 7)

static void ed_delete_range(int a, int b);
static void ed_insert_n(const ocg_wch *s, int n);
static int ed_has_tab(void);
static void ed_set(const ocg_wch *s);
static void composer_cancel_edit(void);
static void bc_held_clear(ocg_bc_held *h);

static uint32_t    g_last_typing;

static int g_pref_richtext  = 1;

static int g_pref_enter_newline = 0;

static int g_pref_emoticons = 0;

/* Spellcheck: on unless turned off; the unknown words the layout's text has,
 * by byte; the words ignored until the app closes; the word a menu is for. */
static int g_pref_spell = 1;
enum { SPELL_MISS_MAX = 64, SPELL_IGNORE_MAX = 64 };
typedef struct { size_t at, len; char word[OCT_SPELL_WORD_MAX]; } spell_miss;
typedef struct { size_t at, len; char word[OCT_SPELL_WORD_MAX];
                 char sug[OCT_SPELL_SUGGEST_MAX][OCT_SPELL_WORD_MAX]; int n_sug; } spell_menu;
static spell_miss g_spm[SPELL_MISS_MAX];
static int  g_n_spm;
static char g_sp_ignored[SPELL_IGNORE_MAX][OCT_SPELL_WORD_MAX];
static int  g_n_sp_ignored;
static spell_menu g_sp_menu;

static int g_pref_smart_punct = 0;   /* Preferences > Messages, the smart_punct setting */

static uint64_t g_draft_sent_cid;

static ocg_wch    g_draft_sent[OCG_DRAFT_TEXT_MAX];

static int       g_draft_dirty;       /* the composer has changed since the last write */

static uint64_t g_draft_touch_ms;    /* when it last changed, for the debounce */

static int g_ws_active = -1;

static ocg_rectf g_attach_btn;        /* composer attach (+) hit-box */

static ocg_rectf g_send_btn;          /* composer send-button hit-box */

static int      g_also_chan;

static ocg_rectf g_sched_btn;         /* "send later" chevron beside it (REQ-224) */

static ocg_rectf g_emoji_btn;         /* composer emoji-picker hit-box */

static ocg_rectf g_at_btn;            /* composer mention button */

static ocg_rectf g_time_btn;          /* composer Insert a time (MARKDOWN.md §1c) */

static ocg_rectf g_nm_send;

static ocg_rectf g_nm_sched;

static ocg_rectf g_nm_attach;

static ocg_rectf g_nm_emoji;

static ocg_rectf g_nm_at;

static uint64_t g_edit_msg;             /* non-zero => composer is editing this message */

uint64_t ocg_composer_preview_ch;

static ocg_rectf g_fmt_btn[OCG_FMT_COUNT];

static int         g_fmt_hover = -1;

static uint64_t   g_fmt_hover_since;   /* tick when g_fmt_hover last changed */

static int         g_act_hover = -1;

static uint64_t   g_act_hover_since;

static char  g_cmp_hint[256];

static int   g_cmp_hint_err;

ocg_rectf ocg_composer_cmp_hint_anchor;        /* the composer box it sits by, this paint */

int   ocg_composer_cmp_hint_below;         /* under the box (the New message pane), else above it */

static int g_ed_is_newmsg;

static ocg_wch g_ed[OCG_ED_MAX + 1];

static int   g_ed_len;

static int   g_ed_caret;      /* selection is [min, max) */

static int   g_ed_anchor;

static int   g_ed_dragging;

static float g_ed_scroll;                  /* DIPs, vertical */

static ocg_rectf g_ed_box;               /* where the text is drawn (DIPs) */

static st_layout *g_ed_layout;       /* cached; NULL = rebuild */

static float g_ed_layout_w;

static ocg_gfx_tex *g_ed_tex;            /* the layout's raster, rebuilt with it */

static int g_ed_tex_w;

static int g_ed_tex_h;

/* The editor's buffer is UTF-16 (the unit Win32 editing, IME and the a11y
 * publisher speak); sdltext speaks bytes. The map is built beside the one
 * UTF-8 conversion the layout build already does, so the two cannot drift.
 * g_ed_w2b[u16 index] = byte offset into the layout's text. */
static int g_ed_w2b[OCG_ED_MAX + 131];

static int g_ed_map_units;

static uint64_t g_ed_blink;               /* caret phase reference */

/* IME composition in progress: drawn inline at the caret, not yet in the text. */
static ocg_wch g_ed_comp[128];

static int   g_ed_comp_len;

static ed_snap g_ed_undo[ED_UNDO];

static ed_snap g_ed_redo[ED_UNDO];

static int g_ed_n_undo;

static int g_ed_n_redo;

static unsigned char g_ed_hidden[OCG_ED_MAX + 1];

static int g_ed_hidden_valid;

/* ---- typing intent ---------------------------------------------------------
 * Two pieces of TYPING state (never document state) that make the ocg_field behave
 * like a rich editor while the buffer stays plain dialect:
 *
 *  - PENDING: a style toggled on with nothing to wrap. Nothing is inserted
 *    until the first printable character arrives, so an empty delimiter pair
 *    can never sit visible in the field — which it did, as two characters
 *    nobody typed.
 *  - CONTINUATION: whitespace typed at the back edge of a formatted run. The
 *    dialect cannot hold a space against a closing delimiter (MARKDOWN.md §2),
 *    so the space goes OUTSIDE the run — and the next printable character
 *    pulls the closer forward over the gap, putting the caret back inside.
 *    "Turn bold on, type several words" therefore stays bold, the contract of
 *    every rich editor; before this, the space made the closer unparseable and
 *    the orphan repair deleted the whole construct — formatting that turned
 *    itself off mid-sentence, mechanised.
 *
 * Any caret move, click, undo, mode switch or buffer replacement clears both:
 * they describe what the NEXT keystroke means, and after any of those it no
 * longer means it. */
static ocg_wch g_ed_pending[4];

static int   g_ed_n_pending;

static int   g_ed_cont;

/* The buffer as it was before the current edit, and what was invisible in it.
 * Kept for one reason: see ed_repair_orphans(). */
static ocg_wch         g_ed_prev[OCG_ED_MAX + 1];

static int           g_ed_prev_len;

static unsigned char g_ed_prev_hidden[OCG_ED_MAX + 1];

static oca_table *g_ed_tab[OCG_ED_TAB_SLOTS];

static unsigned  g_ed_tab_gen[OCG_ED_TAB_SLOTS];   /* bumped as a slot takes a table: its card's measure is stale */

static ed_card g_ed_card[OCG_ED_TAB_SLOTS];   /* this layout's cards, in buffer order */

static int     g_ed_ncard;

static ed_cardc g_ed_cardc[OCG_ED_TAB_SLOTS];

static ocg_ed_cardhit g_ed_chit[OCG_ED_TAB_SLOTS];

static int        g_n_ed_chit;

static char     *g_pch_text;                 /* the clipboard's text, as it came */

static oca_table *g_pch_tsv;                  /* ...read as cells */

static uint8_t  *g_pch_pic;                  /* the picture beside it, if the clipboard has one */

static size_t    g_pch_pic_len;

static char      g_pch_ext[8];

static int       g_pch_focus;                /* the choice Enter takes */

static ocg_rectf     g_pch_btn[OCG_PCH_N];

static ocg_rectf     g_pch_panel;

ocv_rec_result ocg_composer_rec_res;               /* the take under review */

ocv_audio_device   ocg_composer_vm_mics[8];

int          ocg_composer_vm_nmics;

int          ocg_composer_vm_mic;

const char *const ocg_composer_fmt_name[OCG_FMT_COUNT] = {
    "Bold", "Italic", "Strikethrough", "Code", "Blockquote", "Bulleted list", "Numbered list",
    "Insert table"
};

static const char *const g_fmt_chord[OCG_FMT_COUNT] = {
    "Ctrl+B", "Ctrl+I", "Ctrl+Shift+X", "Ctrl+Shift+C", "Ctrl+Shift+9", "Ctrl+Shift+8", "Ctrl+Shift+7",
    ""
};

static const char *const g_act_name[OCG_ACT_COUNT] = {
    "Attach a file", "Record a video message", "Record an audio clip", "Emoji", "Mention someone", "Hold to talk",
    "Free talk", "Send", "Send later",
    "Attach a file", "Emoji", "Mention someone", "Send", "Send later",
    "Insert a time"
};

static const char *const g_act_chord[OCG_ACT_COUNT] = {
    "", "", "", "", "@", "Ctrl+Shift+Space", "Ctrl+Shift+T", "Enter", "",
    "", "", "@", "Enter", "",
    ""
};

const char *const ocg_composer_sch_months[12] = { "January", "February", "March", "April", "May",
    "June", "July", "August", "September", "October", "November", "December" };

static ocg_tfield g_tgt_q;

static int         g_nm_to_focus = 1;      /* the To: ocg_field owns the keys first */

ocg_wch       ocg_composer_nm_saved[OCG_DRAFT_TEXT_MAX];  /* the text the draft holds */

static ocg_rectf g_video_btn;                 /* composer: record a video message */
static ocg_rectf g_audio_btn;                 /* composer: record an audio clip (REQ-273) */

static ocg_rectf g_mic_btn;

static ocg_rectf g_freetalk_btn;

static ocvo_dictate *g_dict;

static char *g_snip_paste;

static int g_unread_count;

static int      g_bc_confirmed;     /* OCG_CONF_BROADCAST: the send it confirmed is under way */

static ocg_bc_held  g_bc_wait[OCG_BCS_N];

static ocg_bc_held  g_bc_conf;

static int      g_bc_conf_path;

static int      g_grp_pick_focus;   /* the picker has the keys */

static int      g_chan_pick_focus;  /* the channel's picker has the keys */

static int   g_pch_open;              /* the paste chooser: Table, Image or Text (MARKDOWN.md §6) */

static oca_completion g_ac[OCG_AC_MAX];

static int   g_n_ac;

static int   g_ac_sel;

static int   g_ac_kind;

static ocg_rectf g_ac_rows[OCG_AC_MAX];   /* hit-boxes, captured at paint */

static ocg_rectf g_ac_panel;

char     ocg_composer_ooo_note[420];

int      ocg_composer_ooo_note_dirty = 1;

float ocg_composer_tb(void) { return ocg_composer_toolbar_on() ? OCG_COMPOSER_TB : 0.0f; }

/* The upload tray: the files waiting to go with the next message, and those on
 * their way, as a row of chips at the top of the box. Its height is a question
 * for the same reason the toolbar's is. */
static float composer_chrome(void) {
    return COMPOSER_MT + ocg_composer_tray() + ocg_composer_tb() + OCG_COMPOSER_PAD * 2 + OCG_COMPOSER_GAP +
           OCG_COMPOSER_ACTIONS + COMPOSER_MB;
}

/* The box's inner height — what the text and the buttons share. */
static float composer_inner_h(void) { return ocg_emoji_composer_h() - composer_chrome(); }

int ocg_composer_toolbar_on(void) { return g_pref_richtext; }

void ocg_composer_hint(const char *text, int is_error) {
    snprintf(g_cmp_hint, sizeof g_cmp_hint, "%s", text ? text : "");
    g_cmp_hint_err = is_error;
    if (g_cmp_hint[0]) ocg_feedback_say(g_cmp_hint, is_error);
}

void ocg_composer_draft_flush(uint64_t cid) {
    /* The New message pane BORROWS this editor, so its text is not any channel's
     * draft -- writing it as one filed an unaddressed message under whatever was
     * open before, and entering the pane on an empty ocg_field deleted that channel's
     * draft outright. Every path that flushes on the way out (leaving, blur,
     * close, quit) lands here, so the redirect belongs here rather than at four
     * call sites that must each remember. */
    if (g_ed_is_newmsg) { ocg_composer_newmsg_flush(); return; }
    if (!cid || !ocg_ui_client() || g_edit_msg) return;   /* an edit-in-progress is not a draft */
    ocg_wch w[OCG_DRAFT_TEXT_MAX];
    int n = ocg_composer_ed_get(w, OCG_DRAFT_TEXT_MAX);
    if (n < 0) n = 0;
    if (cid == g_draft_sent_cid && ocg_ui_wcmp(w, g_draft_sent) == 0) return;   /* unchanged */
    if (n == 0) {
        /* Nothing typed and nothing stored: there is no draft to write or to
         * clear, so no request. Leaving every conversation used to write an
         * empty draft for it. */
        const oca_model *dm = ocg_ui_model();
        int stored = 0;
        if (dm) for (size_t i = 0; i < dm->n_drafts; i++)
            if (dm->drafts[i].channel_id == cid && dm->drafts[i].thread_root == 0 && !dm->drafts[i].name) { stored = 1; break; }
        if (!stored) { g_draft_sent_cid = cid; g_draft_sent[0] = 0; g_draft_dirty = 0; return; }
    }
    /* Compared as the ocg_field holds it, written as it would be sent: each table
     * its Markdown (MARKDOWN.md §6). A table's character changes when it is
     * edited, so the comparison above still sees the edit. */
    char *b = ocg_composer_ed_md_all();
    if (!b) return;
    oca_client_set_draft(ocg_ui_client(), cid, 0, b);
    {   /* keep our own copy in step; see the note above */
        const oca_model *m = ocg_ui_model();
        if (m) oca_model_draft_local((oca_model *)m, cid, 0, b);
    }
    free(b);
    g_draft_sent_cid = cid;
    ocg_ui_wcpyn(g_draft_sent, w, OCG_DRAFT_TEXT_MAX);
    g_draft_dirty = 0;
    /* The sidebar marker and the Drafts rail entry are drawn FROM the model this
     * just changed, and nothing else here would repaint: the write is on a
     * debounce, seconds after the keystroke that caused the last paint. Without
     * this the pencil appears whenever something unrelated redraws — which the
     * caret blink usually does within half a second, so it looked fine and was
     * simply late. */
    { ocg_window *hw = ocg_bars_main(); if (hw) ocg_ui_invalidate(); }
}

/* The pane's text for a conversation it opened (OCG_BCS_OPENED), held and then
 * not sent -- its confirmation said no to, or the workspace left -- comes back
 * to a box rather than going nowhere: that conversation's composer, or, when
 * the conversation is not here to go to, New message, as when it could not be
 * opened. Added after whatever the box holds, which is kept. */
static void bc_opened_back(const ocg_bc_held *h) {
    if (!h || !h->text || !h->text[0]) return;
    const oca_model *m = ocg_ui_model();
    if (h->ws == g_ws_active && m && oca_model_channel((oca_model *)m, h->cid)) {
        if (ocg_ui_view() != OCG_VIEW_HOME || ocg_ui_sel() != h->cid) {
            ocg_ui_view_set(OCG_VIEW_HOME);
            ocg_ui_select_channel(h->cid);
            ocg_composer_layout_composer(ocg_bars_main());
        }
    } else {
        ocg_composer_open_new_message(ocg_bars_main());
    }
    ocg_composer_ftray_nm_back(h->cid, ocg_ui_view() == OCG_VIEW_NEWMSG ? 0 : h->cid);   /* its files with it */
    char *now = ocg_composer_ed_md_all();
    if (now && now[0]) {
        size_t a = strlen(now), b = strlen(h->text);
        char *both = malloc(a + 2 + b + 1);
        if (both) {
            memcpy(both, now, a);
            memcpy(both + a, "\n\n", 2);
            memcpy(both + a + 2, h->text, b + 1);
            ocg_composer_ed_set_md(both);
            free(both);
        }
    } else {
        ocg_composer_ed_set_md(h->text);
    }
    free(now);
    ocg_composer_ed_changed(ocg_bars_main());
    ocg_feedback_confirm("Not sent: your message is back in the box.");
    ocg_ui_invalidate();
}

void ocg_composer_bc_resume(int path, ocg_bc_held h) {
    int same = h.text && h.ws == g_ws_active;
    if (path == OCG_BCS_OPENED && h.text && !same) bc_opened_back(&h);
    if (same && path == OCG_BCS_POLL) same = ocg_composer_pc_holds(h.cid, h.text);
    else if (same && path != OCG_BCS_TOAST && path != OCG_BCS_OPENED) {
        char *now = ocg_composer_ed_md_all();
        same = now && !strcmp(now, h.text);
        free(now);
    }
    if (same) switch (path) {
    case OCG_BCS_COMPOSER:
        if (!g_edit_msg && ocg_ui_view() != OCG_VIEW_NEWMSG) { g_cmp_hint[0] = '\0'; ocg_composer_send(); }
        break;
    case OCG_BCS_LATER:
        if (ocg_ui_view() != OCG_VIEW_NEWMSG) { g_cmp_hint[0] = '\0'; ocg_composer_sched_at(ocg_bars_main(), h.at); }
        break;
    case OCG_BCS_NEWMSG:
        if (ocg_ui_view() == OCG_VIEW_NEWMSG && ocg_composer_newmsg_target(h.at) == h.cid) {
            g_cmp_hint[0] = '\0';
            ocg_composer_newmsg_send_at(ocg_bars_main(), h.at);
        }
        break;
    case OCG_BCS_OPENED:
        /* Checked again now the count is in, as every other path's resend is:
         * a conversation large enough to ask about is asked about. */
        if (ocg_composer_bc_gate(OCG_BCS_OPENED, h.cid, h.at, h.text)) ocg_composer_newmsg_deliver(h.cid, h.text, h.at);
        break;
    case OCG_BCS_POLL:
        ocg_composer_poll_compose_submit();
        break;
    case OCG_BCS_TOAST:
        ocg_composer_toast_reply_send(h.cid, h.text);
        break;
    case OCG_BCS_VIDEO:
        if (ocg_ui_vm() == OCG_VM_REC && ocg_composer_rec_res.video) ocg_composer_vm_send(ocg_bars_main());
        break;
    }
    free(h.text);
}

void ocg_composer_bc_unconfirmed(void) {
    ocg_bc_held h = g_bc_conf;
    memset(&g_bc_conf, 0, sizeof g_bc_conf);
    if (g_bc_conf_path == OCG_BCS_OPENED) bc_opened_back(&h);
    free(h.text);
}

void ocg_composer_bc_tick(void) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    for (int p = 0; p < OCG_BCS_N; p++) {
        ocg_bc_held *w = &g_bc_wait[p];
        if (!w->text || m->chanmem_channel != w->cid || m->chanmem_loading) continue;
        ocg_bc_held h = *w;
        memset(w, 0, sizeof *w);
        ocg_composer_bc_resume(p, h);
    }
}

float ocg_composer_ed_line_h(void) {
    return (ocg_draw_body() && ocg_draw_body()->line_h > 0.0f) ? ocg_draw_body()->line_h : COMPOSER_LINE;
}

static size_t ed_b(int u16_off) {          /* u16 -> byte, clamped */
    if (u16_off < 0) return 0;
    if (u16_off > g_ed_map_units) u16_off = g_ed_map_units;
    return (size_t)g_ed_w2b[u16_off];
}

static int ed_u16(size_t byte_off) {       /* byte -> u16 (binary search) */
    int lo = 0, hi = g_ed_map_units;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if ((size_t)g_ed_w2b[mid] <= byte_off) lo = mid; else hi = mid - 1;
    }
    return lo;
}

void ocg_composer_ed_invalidate_layout(void) {
    if (g_ed_layout) { st_layout_destroy(g_ed_layout); g_ed_layout = NULL; }
    if (g_ed_tex) { ocg_gfx_tex_destroy(g_ed_tex); g_ed_tex = NULL; }
    g_ed_hidden_valid = 0;
}

static void ed_hidden_build(void) {
    static char u8[OCG_ED_MAX * 3 + 1];
    oct_rt_span *sp = NULL;
    size_t n, i;
    int bytes;
    g_ed_hidden_valid = 1;
    memset(g_ed_hidden, 0, sizeof g_ed_hidden);
    /* PLAIN TEXT mode is exactly this: nothing is hidden. Every rule
     * above keys off that one fact — ed_canon becomes the identity, ed_step
     * becomes plus or minus one, typed text lands where the caret is, and
     * ed_repair_orphans finds nothing to repair because nothing was invisible.
     * The mode is one `if`, not a second editor, which is the only reason it is
     * safe to ship a switch between them. */
    if (!g_pref_richtext) return;
    if (g_ed_len <= 0) return;
    bytes = ocg_ui_to_u8n(g_ed, g_ed_len, u8, (int)sizeof u8 - 1);
    if (bytes <= 0) return;
    u8[bytes] = 0;
    /* Every span, however many: read at a fixed 128, a draft's delimiters
     * past its 42nd spoiler or so stayed in view, and the caret stepped over
     * them as text (MARKDOWN.md §1d, "however many spoilers the draft holds"). */
    n = oct_rt_scan(u8, (size_t)bytes, NULL, 0);
    if (!n || !(sp = malloc(n * sizeof *sp))) return;
    n = oct_rt_scan(u8, (size_t)bytes, sp, n);
    for (i = 0; i < n; i++) {
        int at, len, k;
        /* Only INLINE delimiters vanish. A list marker or a quote's `> ` is the
         * rendering of that construct in a text field, not scaffolding around
         * it — the transcript keeps them too, and the two surfaces showing the
         * same body differently is the thing this change exists to end. */
        unsigned char kind = ED_H_CLOSE;
        if (!(sp[i].style & OCT_RT_DELIM)) continue;
        if (sp[i].style & (OCT_RT_BULLET | OCT_RT_ORDERED | OCT_RT_QUOTE)) continue;
        if (sp[i].style & OCT_RT_LABELLED) continue;   /* the address stays in view */
        /* The opener is the delimiter the parser emits immediately before the
         * content it opens — see the emit order in richtext.c's scan_inline. A
         * lone DELIM with no content after it is an escape's backslash, which
         * opens nothing and is left as a closer so typing never steps over it. */
        if (i + 1 < n && sp[i + 1].start == sp[i].start + sp[i].len &&
            (sp[i + 1].style | OCT_RT_DELIM) == sp[i].style)
            kind = ED_H_OPEN;
        at  = ocg_ui_to_w_count(u8, (int)sp[i].start);
        len = ocg_ui_to_w_count(u8 + sp[i].start, (int)sp[i].len);
        if (at < 0 || len <= 0) continue;
        for (k = at; k < at + len && k < g_ed_len; k++) g_ed_hidden[k] = kind;
    }
    free(sp);
}

void ocg_composer_ed_intent_clear(void) { g_ed_n_pending = 0; g_ed_cont = 0; }

/* Is the character at buffer index `i` invisible? */
static int ed_char_hidden(int i) {
    if (i < 0 || i >= g_ed_len) return 0;
    if (!g_ed_hidden_valid) ed_hidden_build();
    return g_ed_hidden[i];
}

/* The leftmost position that draws where `pos` draws. Every caret and every
 * selection endpoint passes through here, so no two visually identical
 * positions can ever both be reachable. */
static int ed_canon(int pos) {
    if (pos < 0) return 0;
    if (pos > g_ed_len) pos = g_ed_len;
    while (pos > 0 && ed_char_hidden(pos - 1)) pos--;
    return pos;
}

static int ed_spoiler_edit(int p, int so, int sn) {
    static char u8[OCG_ED_MAX * 3 + 1];
    static ocg_wch out[OCG_ED_MAX + 32];
    static const ocg_wch OPEN[] = { u'`', u'`', u'`', u's', u'p', u'o', u'i', u'l', u'e', u'r', u'\n' };
    int bytes = ocg_ui_to_u8n(g_ed_prev, g_ed_prev_len, u8, (int)sizeof u8 - 1);
    if (bytes <= 0) return 0;
    /* Every spoiler in the draft, however many: past a bound one used to come
     * apart in the open. */
    size_t nv = oct_rt_spoilers(u8, (size_t)bytes, NULL, 0);
    oct_rt_spoiler *sv = nv ? malloc(nv * sizeof *sv) : NULL;
    if (!sv) return 0;
    nv = oct_rt_spoilers(u8, (size_t)bytes, sv, nv);
    int dealt = 0;
    for (size_t k = 0; k < nv && !dealt; k++) {
        if (sv[k].block || sv[k].cell) continue;
        int os = ocg_ui_to_w_count(u8, (int)sv[k].start), oe = ocg_ui_to_w_count(u8, (int)(sv[k].start + sv[k].len));
        if (p < os + 2 || so > oe - 2) continue;
        int ne = oe + (sn - so), nl = 0;
        for (int i = p; i < sn; i++) if (g_ed[i] == u'\n') nl = 1;
        if (!nl) {
            /* Plain text shows the markup, which the writer edits as they like. */
            if (!g_pref_richtext) break;
            int text = 0;
            for (int i = os + 2; i < ne - 2; i++) if (!ocg_msgtext_ed_is_space(g_ed[i])) text = 1;
            if (g_ed_hidden[os] || !text) break;
            memcpy(g_ed, g_ed_prev, (size_t)(g_ed_prev_len + 1) * sizeof(ocg_wch));
            g_ed_len = g_ed_prev_len;
            g_ed_caret = g_ed_anchor = p;
            ocg_composer_ed_invalidate_layout();
            dealt = 1;
            break;
        }
        /* A line break inside one, in either mode: the spoiler stays whole, as a
         * block (MARKDOWN.md §1d), its fences on lines of their own, so what it
         * hides goes on hiding all of it. */
        int lead = os > 0 && g_ed[os - 1] != u'\n', tail = ne < g_ed_len && g_ed[ne] != u'\n';
        int body = (ne - 2) - (os + 2), o = 0, caret = -1;
        if (body < 0) body = 0;
        if (g_ed_len - (ne - os) + lead + 11 + body + 4 + tail <= OCG_ED_MAX) {
            if (lead) out[o++] = u'\n';
            memcpy(out + o, OPEN, sizeof OPEN); o += 11;
            if (g_ed_caret >= os + 2 && g_ed_caret <= ne - 2) caret = o + (g_ed_caret - (os + 2));
            memcpy(out + o, g_ed + os + 2, (size_t)body * sizeof(ocg_wch)); o += body;
            out[o++] = u'\n'; out[o++] = u'`'; out[o++] = u'`'; out[o++] = u'`';
            if (tail) out[o++] = u'\n';
            ed_delete_range(os, ne);
            g_ed_caret = g_ed_anchor = os;
            ed_insert_n(out, o);
            if (caret >= 0) g_ed_caret = g_ed_anchor = os + caret;
            if (g_pref_richtext) {
                g_ed_hidden_valid = 0;
                ed_hidden_build();
                g_ed_caret = g_ed_anchor = ed_canon(g_ed_caret);
            }
        } else {                       /* no room for the fences: the edit is not made */
            memcpy(g_ed, g_ed_prev, (size_t)(g_ed_prev_len + 1) * sizeof(ocg_wch));
            g_ed_len = g_ed_prev_len;
            g_ed_caret = g_ed_anchor = p;
            ocg_composer_ed_invalidate_layout();
        }
        dealt = 1;
    }
    free(sv);
    return dealt;
}

static void ed_repair_orphans(void) {
    int p = 0, so, sn, i, drop[64], n = 0, caret = g_ed_caret, anchor = g_ed_anchor;
    if (g_ed_prev_len <= 0) return;
    while (p < g_ed_prev_len && p < g_ed_len && g_ed_prev[p] == g_ed[p]) p++;
    so = g_ed_prev_len; sn = g_ed_len;
    while (so > p && sn > p && g_ed_prev[so - 1] == g_ed[sn - 1]) { so--; sn--; }
    if (g_pref_richtext && !g_ed_hidden_valid) ed_hidden_build();
    /* A line break inside a spoiler, in either mode: it would otherwise go out
     * as an unclosed `>!` and a stray `!<`, in the open. */
    if (ed_spoiler_edit(p, so, sn)) return;
    /* Plain text hides nothing else, so there is nothing that can stop being
     * hidden. Belt as well as braces: ocg_composer_ed_mode_changed() re-baselines the
     * snapshot, and this makes the rest inert in the mode it has no business
     * running in. */
    if (!g_pref_richtext) return;
    /* Untouched head, then untouched tail at its new offset. Anything inside the
     * edit itself is the user's own typing and is never second-guessed. */
    /* Not a spoiler's `>!` or `!<`, whatever broke it: without them what it hid
     * would go out in the open, with nothing on the screen to say so. */
    for (i = 0; i < p && n < 64; i++)
        if (g_ed_prev_hidden[i] && !g_ed_hidden[i] && !ED_SPOILER_DELIM(g_ed_prev[i])) drop[n++] = i;
    for (i = so; i < g_ed_prev_len && n < 64; i++) {
        int j = i - so + sn;
        if (j >= 0 && j < g_ed_len && g_ed_prev_hidden[i] && !g_ed_hidden[j] && !ED_SPOILER_DELIM(g_ed_prev[i])) drop[n++] = j;
    }
#undef ED_SPOILER_DELIM
    /* Right to left, so the earlier offsets stay valid, and carry the caret
     * back over everything removed before it. */
    for (i = n - 1; i >= 0; i--) {
        ed_delete_range(drop[i], drop[i] + 1);
        if (caret  > drop[i]) caret--;
        if (anchor > drop[i]) anchor--;
    }
    if (n) {
        g_ed_caret  = ed_canon(caret  < 0 ? 0 : (caret  > g_ed_len ? g_ed_len : caret));
        g_ed_anchor = ed_canon(anchor < 0 ? 0 : (anchor > g_ed_len ? g_ed_len : anchor));
    }
}

/* Remember the state every repair is measured against. */
static void ed_remember(void) {
    if (!g_ed_hidden_valid) ed_hidden_build();
    g_ed_prev_len = g_ed_len;
    memcpy(g_ed_prev, g_ed, (size_t)(g_ed_len + 1) * sizeof(ocg_wch));
    memcpy(g_ed_prev_hidden, g_ed_hidden, (size_t)g_ed_len);
}

void ocg_composer_ed_mode_changed(void) {
    /* Plain text shows the markup as written, so a table's card becomes its
     * Markdown there (MARKDOWN.md §6); one edit, which undo takes back. */
    if (!g_pref_richtext && ed_has_tab()) {
        static ocg_wch w[OCG_ED_MAX + 1];
        char *md = ocg_composer_ed_md_all();
        if (md) { ocg_ui_to_w(md, w, OCG_ED_MAX + 1); ed_set(w); free(md); }
    }
    ocg_composer_ed_intent_clear();
    ocg_composer_ed_invalidate_layout();
    ed_hidden_build();
    ed_remember();
}

int ocg_composer_ed_refuse_open_spoiler(const char *b) {
    size_t at = b ? oct_rt_open_spoiler(b, strlen(b)) : (size_t)-1;
    if (at == (size_t)-1) return 0;
    /* The offset is in the Markdown sent; it is the field's own only when no
     * table card stands for more text than its one character. */
    if (!ed_has_tab()) {
        int w = ocg_ui_to_w_count(b, (int)at);
        if (w >= 0 && w <= g_ed_len) {
            g_ed_caret = g_ed_anchor = w;
            ocg_composer_ed_invalidate_layout();
        }
    }
    ocg_composer_hint("This spoiler is never closed, so it would be sent readable. "
                  "Add !< where it ends, or write \\>! for the characters themselves.", 1);
    return 1;
}

/* One step left/right, crossing any invisible run in the same keypress —
 * otherwise an arrow key spends a press moving nowhere the eye can see. */
static int ed_step(int pos, int dir) {
    if (dir < 0) {
        if (pos <= 0) return 0;
        pos--;
        while (pos > 0 && ed_char_hidden(pos - 1)) pos--;
        return pos;
    }
    if (pos >= g_ed_len) return g_ed_len;
    while (pos < g_ed_len && ed_char_hidden(pos)) pos++;   /* over the opener */
    if (pos < g_ed_len) pos++;                             /* and one real character */
    return ed_canon(pos);
}

/* Delete the visible character at `at`, and with it the emphasis it was the
 * last of. Without that, removing the final letter of *x* leaves ** behind —
 * which no longer parses, so two asterisks nobody typed appear out of nowhere.
 * Runs on both sides at once, so deleting the b in *a*b*c* leaves *ac*: two
 * bold runs with the gap between them closed, which is what the screen showed
 * you happening. */
static void ed_delete_char_at(int at) {
    int s = at, e = at + 1;
    if (at < 0 || at >= g_ed_len) return;
    if (ed_char_hidden(at - 1) && ed_char_hidden(at + 1)) {
        while (s > 0 && ed_char_hidden(s - 1)) s--;
        while (e < g_ed_len && ed_char_hidden(e)) e++;
    }
    ed_delete_range(s, e);
}

static int ed_sel_lo(void) { return g_ed_caret < g_ed_anchor ? g_ed_caret : g_ed_anchor; }

static int ed_sel_hi(void) { return g_ed_caret > g_ed_anchor ? g_ed_caret : g_ed_anchor; }

static int ed_has_sel(void) { return g_ed_caret != g_ed_anchor; }

static void ed_snap_push(ed_snap *stack, int *n) {
    if (*n == ED_UNDO) {                        /* oldest out */
        memmove(&stack[0], &stack[1], (size_t)(ED_UNDO - 1) * sizeof stack[0]);
        (*n)--;
    }
    ed_snap *s = &stack[(*n)++];
    memcpy(s->t, g_ed, (size_t)(g_ed_len + 1) * sizeof(ocg_wch));
    s->len = g_ed_len;
    s->caret = g_ed_caret;
}

static void ed_snap_apply(const ed_snap *s) {
    memcpy(g_ed, s->t, (size_t)(s->len + 1) * sizeof(ocg_wch));
    g_ed_len = s->len;
    g_ed_caret = g_ed_anchor = s->caret > s->len ? s->len : s->caret;
    ocg_composer_ed_invalidate_layout();
}

void ocg_composer_ed_begin_edit(void) {
    ed_snap_push(g_ed_undo, &g_ed_n_undo);
    g_ed_n_redo = 0;                            /* a new edit forks the future */
}

static void ed_undo(void) {
    ocg_composer_ed_intent_clear();
    if (!g_ed_n_undo) return;
    ed_snap_push(g_ed_redo, &g_ed_n_redo);
    ed_snap_apply(&g_ed_undo[--g_ed_n_undo]);
}

static void ed_redo(void) {
    ocg_composer_ed_intent_clear();
    if (!g_ed_n_redo) return;
    ed_snap_push(g_ed_undo, &g_ed_n_undo);
    ed_snap_apply(&g_ed_redo[--g_ed_n_redo]);
}

static void ed_delete_range(int a, int b) {
    if (a > b) { int t = a; a = b; b = t; }
    if (a < 0) a = 0;
    if (b > g_ed_len) b = g_ed_len;
    if (a >= b) return;
    memmove(g_ed + a, g_ed + b, (size_t)(g_ed_len - b + 1) * sizeof(ocg_wch));
    g_ed_len -= (b - a);
    g_ed_caret = g_ed_anchor = a;
    ocg_composer_ed_invalidate_layout();
}

static void ed_insert_n(const ocg_wch *s, int n) {
    if (!s || n <= 0) return;
    if (ed_has_sel()) ed_delete_range(ed_sel_lo(), ed_sel_hi());
    if (g_ed_len + n > OCG_ED_MAX) n = OCG_ED_MAX - g_ed_len;   /* a cap, not a crash */
    if (n <= 0) return;
    memmove(g_ed + g_ed_caret + n, g_ed + g_ed_caret,
            (size_t)(g_ed_len - g_ed_caret + 1) * sizeof(ocg_wch));
    memcpy(g_ed + g_ed_caret, s, (size_t)n * sizeof(ocg_wch));
    g_ed_len += n;
    g_ed_caret += n;
    g_ed_anchor = g_ed_caret;
    g_ed[g_ed_len] = 0;
    ocg_composer_ed_invalidate_layout();
}

int ocg_composer_ed_tab_reserved(ocg_wch c) { return c >= OCG_ED_TAB_BASE && c < OCG_ED_TAB_BASE + OCG_ED_TAB_SLOTS; }

const oca_table *ocg_composer_ed_tab_at(ocg_wch c) {
    return ocg_composer_ed_tab_reserved(c) ? g_ed_tab[c - OCG_ED_TAB_BASE] : NULL;
}

static int ed_is_tab(ocg_wch c) { return ocg_composer_ed_tab_at(c) != NULL; }

static void ed_tab_clean(ocg_wch *s, int n) {
    for (int i = 0; i < n && s[i]; i++) if (ocg_composer_ed_tab_reserved(s[i])) s[i] = 0xFFFD;
}

static void ed_tab_mark(const ocg_wch *s, int n, unsigned char *live) {
    for (int i = 0; i < n && s[i]; i++) if (ocg_composer_ed_tab_reserved(s[i])) live[s[i] - OCG_ED_TAB_BASE] = 1;
}

/* Free every slot no copy of the text can name. */
static void ed_tab_gc(void) {
    unsigned char live[OCG_ED_TAB_SLOTS];
    memset(live, 0, sizeof live);
    ed_tab_mark(g_ed, g_ed_len, live);
    ed_tab_mark(g_ed_prev, g_ed_prev_len, live);
    for (int k = 0; k < g_ed_n_undo; k++) ed_tab_mark(g_ed_undo[k].t, g_ed_undo[k].len, live);
    for (int k = 0; k < g_ed_n_redo; k++) ed_tab_mark(g_ed_redo[k].t, g_ed_redo[k].len, live);
    ed_tab_mark(g_draft_sent, OCG_DRAFT_TEXT_MAX, live);
    ed_tab_mark(ocg_composer_nm_saved, OCG_DRAFT_TEXT_MAX, live);
    for (int i = 0; i < OCG_ED_TAB_SLOTS; i++)
        if (!live[i] && g_ed_tab[i]) { oca_table_free(g_ed_tab[i]); g_ed_tab[i] = NULL; }
}

ocg_wch ocg_composer_ed_tab_new(oca_table *t) {
    if (!t) return 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < OCG_ED_TAB_SLOTS; i++)
            if (!g_ed_tab[i]) { g_ed_tab[i] = t; g_ed_tab_gen[i]++; return (ocg_wch)(OCG_ED_TAB_BASE + i); }
        ed_tab_gc();
    }
    oca_table_free(t);
    return 0;
}

static void ed_md_put(ed_mdbuf *b, const char *s, size_t n) {
    if (b->bad || !n) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->n + n + 1) c *= 2;
        char *q = realloc(b->p, c);
        if (!q) { b->bad = 1; return; }
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

/* Units [a, b) of the ocg_field as UTF-8, each table its Markdown on lines of its
 * own with a blank line either side -- the shape the parser takes as a table
 * and the one people type (MARKDOWN.md §1a: a table ends at a blank line).
 * Heap; NULL only when out of memory. */
static char *ed_md_range(int a, int b) {
    ed_mdbuf o = { 0 };
    char seg[3 * 256 + 4];
    if (a < 0) a = 0;
    if (b > g_ed_len) b = g_ed_len;
    o.p = malloc(256);
    if (!o.p) return NULL;
    o.p[0] = '\0'; o.cap = 256;
    for (int i = a; i < b; ) {
        const oca_table *t = ocg_composer_ed_tab_at(g_ed[i]);
        if (!t) {
            int j = i;
            while (j < b && j - i < 255 && !ed_is_tab(g_ed[j])) j++;
            /* Never between the halves of a surrogate pair. */
            if (j < b && j - i == 255 && g_ed[j - 1] >= 0xD800 && g_ed[j - 1] <= 0xDBFF) j--;
            int n = ocg_ui_to_u8n(g_ed + i, j - i, seg, sizeof seg);
            ed_md_put(&o, seg, (size_t)n);
            i = j;
            continue;
        }
        char *md = oca_table_to_markdown(t);
        if (o.n) {
            int nl = 0;
            while (nl < 2 && (size_t)nl < o.n && o.p[o.n - 1 - nl] == '\n') nl++;
            ed_md_put(&o, "\n\n", (size_t)(2 - nl));
        }
        if (md) { ed_md_put(&o, md, strlen(md)); free(md); }
        i++;
        if (i < b) {
            int nl = 0;
            while (nl < 2 && i + nl < b && g_ed[i + nl] == u'\n') nl++;
            ed_md_put(&o, "\n\n", (size_t)(2 - nl));
        }
    }
    if (o.bad) { free(o.p); return NULL; }
    return o.p;
}

char *ocg_composer_ed_md_all(void) { return ed_md_range(0, g_ed_len); }

static int ed_has_tab(void) {
    for (int i = 0; i < g_ed_len; i++) if (ed_is_tab(g_ed[i])) return 1;
    return 0;
}

/* `n` bytes of UTF-8 into out[*w..], cleaned of slot characters. */
static void ed_md_seg(const char *s, size_t n, ocg_wch *out, int cap, int *w) {
    if (!n || *w >= cap - 1) return;
    char *tmp = malloc(n + 1);
    if (!tmp) return;
    memcpy(tmp, s, n); tmp[n] = '\0';
    int got = ocg_ui_to_w(tmp, out + *w, cap - *w);
    ed_tab_clean(out + *w, got);
    *w += got;
    free(tmp);
}

/* `b` with each table in it as a slot character, the blank line the Markdown
 * keeps either side of one taken back to a line break (ed_md_range adds it
 * again). A table that is not one the grid can hold stays text, as it would
 * have been typed. Returns the units written. */
static int ed_collapse(const char *b, ocg_wch *out, int cap) {
    size_t len = b ? strlen(b) : 0, pos = 0;
    int w = 0;
    oct_rt_table rts[16];
    size_t nt = 0;
    out[0] = 0;
    if (!len) return 0;
    if (g_pref_richtext && memchr(b, '|', len)) {
        nt = oct_rt_tables(b, len, rts, 16);
        if (nt > 16) nt = 16;
    }
    for (size_t k = 0; k < nt; k++) {
        size_t s0 = rts[k].start, e = rts[k].start + rts[k].len;
        if (s0 < pos) continue;
        ocg_wch ph = ocg_composer_ed_tab_new(oca_table_from_markdown(b, len, &rts[k]));
        if (!ph) continue;                       /* text, carried with the next piece */
        size_t te = s0;
        if (te >= pos + 2 && b[te - 1] == '\n' && b[te - 2] == '\n') te--;
        ed_md_seg(b + pos, te - pos, out, cap, &w);
        if (w < cap - 1) out[w++] = ph;
        out[w] = 0;
        pos = e;
        if (pos + 1 < len && b[pos] == '\n' && b[pos + 1] == '\n') pos++;
    }
    ed_md_seg(b + pos, len - pos, out, cap, &w);
    out[w] = 0;
    return w;
}

int  ocg_composer_ed_len(void) { return g_ed_len; }

int  ocg_composer_ed_caret_pos(void) { return g_ed_caret; }

int  ocg_composer_ed_focused(void) { return ocg_field_ed_focus() && !(ocg_ui_view() == OCG_VIEW_NEWMSG && g_nm_to_focus); }

int ocg_composer_ed_get(ocg_wch *out, int cap) {
    int n = g_ed_len < cap - 1 ? g_ed_len : cap - 1;
    if (n < 0) n = 0;
    memcpy(out, g_ed, (size_t)n * sizeof(ocg_wch));
    out[n] = 0;
    return n;
}

/* `own` says the text may carry slot characters because ed_collapse put them
 * there; text from anywhere else has them replaced, so it cannot name a table
 * it never held. */
static void ed_set_text(const ocg_wch *s, int own) {
    ocg_composer_ed_intent_clear();
    ocg_composer_ed_begin_edit();
    int n = s ? ocg_ui_wlen(s) : 0;
    if (n > OCG_ED_MAX) n = OCG_ED_MAX;
    if (n > 0) memcpy(g_ed, s, (size_t)n * sizeof(ocg_wch));
    g_ed_len = n; g_ed[n] = 0;
    if (!own) ed_tab_clean(g_ed, n);
    g_ed_caret = g_ed_anchor = n;               /* caret to end, as EM_SETSEL -2 did */
    g_ed_scroll = 0;
    ocg_composer_ed_invalidate_layout();
}

static void ed_set(const ocg_wch *s) { ed_set_text(s, 0); }

void ocg_composer_ed_set_md(const char *u8) {
    static ocg_wch w[OCG_ED_MAX + 1];
    ed_collapse(u8 ? u8 : "", w, OCG_ED_MAX + 1);
    ed_set_text(w, 1);
}

void ocg_composer_ed_clear(void) { ed_set(u""); g_ed_n_undo = g_ed_n_redo = 0; ed_tab_gc(); }

void ocg_composer_ed_insert(const ocg_wch *s) { ocg_composer_ed_begin_edit(); ed_insert_n(s, s ? ocg_ui_wlen(s) : 0); }

static void ed_replace_range(int a, int b, const ocg_wch *s) {
    ocg_composer_ed_intent_clear();
    ocg_composer_ed_begin_edit();
    g_ed_caret = g_ed_anchor = a;
    ed_delete_range(a, b);
    ed_insert_n(s, s ? ocg_ui_wlen(s) : 0);
}

void ocg_composer_ed_select_all(void) { g_ed_anchor = 0; g_ed_caret = g_ed_len; }

/* The run of invisible CLOSERS starting at `pos`. Caret positions canonicalise
 * left, so a caret at the back edge of a formatted run sits with the closers
 * immediately AT it — this is how the typing paths recognise that edge. */
static int ed_closer_run_at(int pos) {
    int n = 0;
    while (pos + n < g_ed_len && ed_char_hidden(pos + n) == ED_H_CLOSE) n++;
    return n;
}

/* Does a PARSED run of delimiter `d0` enclose [a,b)? Scans outward for the
 * nearest invisible `d0` on each side, walking through content and other
 * styles' delimiters, stopping at a line break (a run cannot cross one).
 * Fills the innermost delimiter offsets when it does. */
static int ed_enclosing_run(int a, int b, ocg_wch d0, int *op, int *cl) {
    int k, found = 0;
    for (k = a; k > 0; k--) {
        ocg_wch c = g_ed[k - 1];
        if (c == u'\n') return 0;
        if (ed_char_hidden(k - 1) && c == d0) {
            if (ed_char_hidden(k - 1) != ED_H_OPEN) return 0;   /* after a closed run */
            *op = k - 1;
            found = 1;
            break;
        }
    }
    if (!found) return 0;
    for (k = b; k < g_ed_len; k++) {
        ocg_wch c = g_ed[k];
        if (c == u'\n') return 0;
        if (ed_char_hidden(k) && c == d0) {
            if (ed_char_hidden(k) != ED_H_CLOSE) return 0;
            *cl = k;
            return 1;
        }
    }
    return 0;
}

/* Wrap (or unwrap) the selection in `d` — see the module comment above for
 * the rules. */
/* Whether `a`..`b` holds a hidden `d` of its own: a delimiter at each end is
 * then not one run's pair but the outer ends of two runs ("*one* two
 * *three*"), and taking them off would leave the inner pair standing in the
 * open. Such a range is a partly formatted one, which is made whole instead. */
static int ed_two_runs(int a, int b, ocg_wch d) {
    if (!g_ed_hidden_valid) ed_hidden_build();
    for (int i = a; i < b; i++) if (g_ed_hidden[i] && g_ed[i] == d) return 1;
    return 0;
}

static void ed_fmt_inline(const ocg_wch *d) {
    int dl = ocg_ui_wlen(d);
    int a = ed_sel_lo(), b = ed_sel_hi();
    /* A toggle FROM a selection leaves the text selected (the second press is
     * the undo); a toggle from a bare caret collapses back to one — leaving
     * the word selected meant the next keystroke silently replaced it. */
    int had_sel = a < b;
    size_t db = (size_t)dl * sizeof(ocg_wch);

    /* Trim to the non-space core. A delimiter next to a space is not a
     * delimiter (MARKDOWN.md §2, rule 1), so wrapping the trailing space a
     * double-click includes would produce markup that cannot parse. */
    while (a < b && ocg_msgtext_ed_is_space(g_ed[a])) a++;
    while (b > a && ocg_msgtext_ed_is_space(g_ed[b - 1])) b--;

    ocg_composer_ed_begin_edit();
    /* Already wrapped? Take it off. The second press of a button undoing the
     * first is what every editor does, and it is the only way to remove
     * formatting without hunting for the delimiters by hand. Both shapes count:
     * the delimiters just OUTSIDE the selection (you selected the word), and
     * just inside it (you selected the marked-up run). */
    if (a >= dl && b + dl <= g_ed_len &&
        !memcmp(g_ed + a - dl, d, db) && !memcmp(g_ed + b, d, db) && !ed_two_runs(a, b, d[0])) {
        ed_delete_range(b, b + dl);
        ed_delete_range(a - dl, a);
        g_ed_anchor = a - dl; g_ed_caret = b - dl;
        return;
    }
    if (b - a >= 2 * dl && !memcmp(g_ed + a, d, db) && !memcmp(g_ed + b - dl, d, db) && !ed_two_runs(a + dl, b - dl, d[0])) {
        ed_delete_range(b - dl, b);
        ed_delete_range(a, a + dl);
        g_ed_anchor = a; g_ed_caret = b - 2 * dl;
        return;
    }
    if (a < b) {
        /* A mid-word EDGE cannot hold a delimiter (the word-boundary rule), so
         * it snaps OUTWARD to the word — selecting "bar" inside "foobar" and
         * pressing italic italicises the word, the way a rich editor grows the
         * range, instead of leaving `foo_bar_` sitting unparsed on screen. The
         * scan stops at spaces and at invisible delimiters, which already ARE
         * boundaries. Then the unwrap tests run once more, because the snapped
         * range may be exactly a run that should come off. */
        int a0 = a, b0 = b;
        while (a > 0 && !ocg_msgtext_ed_is_space(g_ed[a - 1]) && !ed_char_hidden(a - 1)) a--;
        while (b < g_ed_len && !ocg_msgtext_ed_is_space(g_ed[b]) && !ed_char_hidden(b)) b++;
        if ((a != a0 || b != b0)) {
            if (a >= dl && b + dl <= g_ed_len &&
                !memcmp(g_ed + a - dl, d, db) && !memcmp(g_ed + b, d, db) && !ed_two_runs(a, b, d[0])) {
                ed_delete_range(b, b + dl);
                ed_delete_range(a - dl, a);
                g_ed_anchor = a - dl; g_ed_caret = b - dl;
                return;
            }
            if (b - a >= 2 * dl && !memcmp(g_ed + a, d, db) && !memcmp(g_ed + b - dl, d, db) && !ed_two_runs(a + dl, b - dl, d[0])) {
                ed_delete_range(b - dl, b);
                ed_delete_range(a, a + dl);
                g_ed_anchor = a; g_ed_caret = b - 2 * dl;
                return;
            }
        }
    }
    if (a >= b) {
        /* No selection: take the uint16_t the caret is in or against, the way every
         * editor with a bold button does. The scan stops at INVISIBLE
         * characters as well as spaces — a word at the edge of a formatted run
         * must not swallow that run's delimiters into itself, which is how a
         * second press at the end of freshly-typed bold once wrapped the
         * closing delimiter in another pair. */
        int ws = a, we = a;
        while (ws > 0 && !ocg_msgtext_ed_is_space(g_ed[ws - 1]) && !ed_char_hidden(ws - 1)) ws--;
        while (we < g_ed_len && !ocg_msgtext_ed_is_space(g_ed[we]) && !ed_char_hidden(we)) we++;
        if (we > ws) { a = ws; b = we; }
        else {
            /* Genuinely nothing to wrap — whitespace, or an empty composer.
             * Inserting an empty pair here left it VISIBLE (an empty pair
             * cannot parse), so the press now arms a PENDING style instead:
             * the first character typed arrives already wrapped, and pressing
             * the button again before typing disarms it. If a continuation
             * for this very style is armed (bold, space, bold off again), the
             * press ends the continuation. */
            if (g_ed_cont && dl == 1) {
                int w = g_ed_caret;
                while (w > 0 && (g_ed[w - 1] == u' ' || g_ed[w - 1] == u'\t')) w--;
                if (w > 0 && ed_char_hidden(w - 1) == ED_H_CLOSE && g_ed[w - 1] == d[0]) {
                    g_ed_cont = 0;
                    return;
                }
            }
            for (int i = 0; i < g_ed_n_pending; i++)
                if (g_ed_pending[i] == d[0]) {
                    memmove(&g_ed_pending[i], &g_ed_pending[i + 1],
                            (size_t)(g_ed_n_pending - i - 1) * sizeof(ocg_wch));
                    g_ed_n_pending--;
                    return;
                }
            if (g_ed_n_pending < 4 && dl == 1) g_ed_pending[g_ed_n_pending++] = d[0];
            return;
        }
        /* The word may already be wrapped — "*hello*" with the caret in it is
         * the second press, and it has to come off, so both unwrap tests run
         * again against the word we just chose. */
        if (a >= dl && b + dl <= g_ed_len &&
            !memcmp(g_ed + a - dl, d, db) && !memcmp(g_ed + b, d, db) && !ed_two_runs(a, b, d[0])) {
            ed_delete_range(b, b + dl);
            ed_delete_range(a - dl, a);
            g_ed_anchor = g_ed_caret = b - dl;
            return;
        }
        if (b - a >= 2 * dl && !memcmp(g_ed + a, d, db) && !memcmp(g_ed + b - dl, d, db) && !ed_two_runs(a + dl, b - dl, d[0])) {
            ed_delete_range(b - dl, b);
            ed_delete_range(a, a + dl);
            g_ed_anchor = g_ed_caret = b - 2 * dl;
            return;
        }
    }

    /* The range sits INSIDE a larger run of this style: the press means "take
     * the style off this piece", so the run is SPLIT around it — close before
     * it, reopen after it — dropping whichever half comes out empty. This is
     * what un-bolding a word in the middle of a bold sentence means in every
     * rich editor; wrapping again here would nest same-style delimiters, which
     * the dialect reads as literal characters on screen. */
    if (dl == 1) {
        int op = -1, cl = -1;
        if (ed_enclosing_run(a, b, d[0], &op, &cl)) {
            int op0 = op, cl1 = cl + 1;
            while (op0 > 0 && ed_char_hidden(op0 - 1) && g_ed[op0 - 1] == d[0]) op0--;
            while (cl1 < g_ed_len && ed_char_hidden(cl1) && g_ed[cl1] == d[0]) cl1++;
            int run = op - op0 + 1;
            int la_end = a;                       /* left half content end */
            while (la_end > op + 1 && ocg_msgtext_ed_is_space(g_ed[la_end - 1])) la_end--;
            int rb = b;                           /* right half content start */
            while (rb < cl && ocg_msgtext_ed_is_space(g_ed[rb])) rb++;
            int left_has  = la_end > op + 1;
            int right_has = rb < cl;
            /* Right side first, so the left offsets stay the ones measured. */
            if (right_has) {                       /* reopen before the rest */
                g_ed_caret = g_ed_anchor = rb;
                for (int k = 0; k < run; k++) ed_insert_n(d, 1);
            } else {                               /* nothing follows: closer goes */
                ed_delete_range(cl, cl1);
            }
            if (left_has) {                        /* close after the lead-in */
                g_ed_caret = g_ed_anchor = la_end;
                for (int k = 0; k < run; k++) ed_insert_n(d, 1);
            } else {                               /* nothing precedes: opener goes */
                ed_delete_range(op0, op0 + run);
            }
            /* The now-plain text, at its shifted offsets: reselected when the
             * press came from a selection, a bare caret at its end otherwise. */
            {
                int shift = left_has ? run : -run;
                g_ed_caret = b + shift;
                if (g_ed_caret > g_ed_len) g_ed_caret = g_ed_len;
                g_ed_anchor = had_sel ? a + shift : g_ed_caret;
                if (g_ed_anchor < 0) g_ed_anchor = 0;
            }
            return;
        }
    }

    /* Absorb same-style delimiters the range touches: toggling bold across a
     * range that is already partly bold makes the WHOLE range bold, as a rich
     * editor does. The hidden map is snapshotted first — deleting one half of
     * a pair makes its partner visible mid-loop, and the partner must still be
     * recognised as absorbed markup rather than kept as text. A partner left
     * OUTSIDE the range becomes an orphan, which the repair pass deletes. */
    if (dl == 1) {
        if (!g_ed_hidden_valid) ed_hidden_build();
        static unsigned char inh[OCG_ED_MAX + 1];
        memcpy(inh, g_ed_hidden, (size_t)g_ed_len);
        for (int i = b - 1; i >= a; i--)
            if (inh[i] && g_ed[i] == d[0]) { ed_delete_range(i, i + 1); b--; }
    }

    /* Wrap — one line's segment at a time, because a run cannot cross a line
     * break (MARKDOWN.md §2, rule 2): wrapping a multi-line selection whole would
     * produce a pair that never parses and immediately repairs itself away,
     * a button that visibly does nothing. */
    {
        int segs[16][2], nseg = 0, i2 = a;
        while (i2 < b && nseg < 16) {
            int e3 = i2;
            while (e3 < b && g_ed[e3] != u'\n') e3++;
            int s3 = i2, t3 = e3;
            while (s3 < t3 && ocg_msgtext_ed_is_space(g_ed[s3])) s3++;
            while (t3 > s3 && ocg_msgtext_ed_is_space(g_ed[t3 - 1])) t3--;
            if (t3 > s3) { segs[nseg][0] = s3; segs[nseg][1] = t3; nseg++; }
            i2 = e3 + 1;
        }
        for (int k = nseg - 1; k >= 0; k--) {
            g_ed_caret = g_ed_anchor = segs[k][1]; ed_insert_n(d, dl);
            g_ed_caret = g_ed_anchor = segs[k][0]; ed_insert_n(d, dl);
        }
        if (nseg) {
            /* INSIDE the final closer — one short of past it, or the range a
             * second press sees is off by the delimiter and leaves an orphan. */
            g_ed_caret = segs[nseg - 1][1] + (2 * nseg - 1) * dl;
            if (g_ed_caret > g_ed_len) g_ed_caret = g_ed_len;
            g_ed_anchor = had_sel ? segs[0][0] + dl : g_ed_caret;
        }
    }
}

/* The block marker already on the line starting at `p`, if any: its offset and
 * length, indentation excluded. Mirrors scan_line() in richtext.c — the point
 * of the toolbar is to write what that function reads. */
static int ed_block_marker(int p, int kind, int *at, int *len) {
    int i = p, q;
    while (i < g_ed_len && (g_ed[i] == u' ' || g_ed[i] == u'\t')) i++;
    if (at) *at = i;
    if (kind == OCG_FMT_QUOTE) {
        if (i < g_ed_len && g_ed[i] == u'>') {
            /* A `>!` that closes on the line is a spoiler and no marker: taking
             * its `>` off would send what it hides in the open. The scanner says. */
            if (i + 1 < g_ed_len && g_ed[i + 1] == u'!') {
                static char line8[OCG_ED_MAX * 3 + 1];
                oct_rt_span first[1];
                int e = i;
                while (e < g_ed_len && g_ed[e] != u'\n') e++;
                int n8 = ocg_ui_to_u8n(g_ed + i, e - i, line8, sizeof line8);
                if (oct_rt_scan(line8, n8 > 0 ? (size_t)n8 : 0, first, 1) && !(first[0].style & OCT_RT_QUOTE)) return 0;
            }
            if (len) *len = (i + 1 < g_ed_len && g_ed[i + 1] == u' ') ? 2 : 1;
            return 1;
        }
    } else if (kind == OCG_FMT_BULLET) {
        if (i + 1 < g_ed_len && g_ed[i] == u'-' && g_ed[i + 1] == u' ') {
            if (len) *len = 2;
            return 1;
        }
    } else {
        q = i;
        while (q < g_ed_len && g_ed[q] >= u'0' && g_ed[q] <= u'9') q++;
        if (q > i && q + 1 < g_ed_len && g_ed[q] == u'.' && g_ed[q + 1] == u' ') {
            if (len) *len = q + 2 - i;
            return 1;
        }
    }
    return 0;
}

/* Toggle a block marker on every line the selection touches. */
static void ed_fmt_block(int kind) {
    int had_sel = ed_has_sel();
    int a = ed_sel_lo(), b = ed_sel_hi();
    int ls = a, le = b, i, n = 0, all = 1;
    int starts[256];                    /* a bound, not a guess: a 256-line block
                                         * toggle is past what OCG_ED_MAX can hold in
                                         * anything but empty lines */
    while (ls > 0 && g_ed[ls - 1] != u'\n') ls--;
    while (le < g_ed_len && g_ed[le] != u'\n') le++;
    for (i = ls; i <= le && n < (int)(sizeof starts / sizeof starts[0]); ) {
        starts[n++] = i;
        while (i < le && g_ed[i] != u'\n') i++;
        if (i < le) i++; else break;
    }
    for (i = 0; i < n; i++)
        if (!ed_block_marker(starts[i], kind, NULL, NULL)) { all = 0; break; }

    ocg_composer_ed_begin_edit();
    /* Backwards, so the offsets of the lines not yet touched stay valid. */
    for (i = n - 1; i >= 0; i--) {
        int at = 0, len = 0;
        if (all) {
            if (ed_block_marker(starts[i], kind, &at, &len)) {
                ed_delete_range(at, at + len);
                le -= len;
            }
        } else if (!ed_block_marker(starts[i], kind, &at, NULL)) {
            ocg_wch pre[12];
            /* Numbered by POSITION in the block, not by iteration order, so a
             * list reads 1. 2. 3. however it was built. */
            if (kind == OCG_FMT_ORDERED) { char tmp[16]; snprintf(tmp, sizeof tmp, "%d. ", i + 1); ocg_ui_to_w(tmp, pre, 20); }
            else ocg_ui_wcpyn(pre, kind == OCG_FMT_QUOTE ? u"> " : u"- ", 20);
            len = ocg_ui_wlen(pre);
            g_ed_caret = g_ed_anchor = at;
            ed_insert_n(pre, len);
            le += len;
        }
    }
    if (le > g_ed_len) le = g_ed_len;
    if (le < 0) le = 0;
    /* Keep a selection selected so a second press toggles the same block back;
     * a bare caret stays a bare caret rather than growing a selection nobody
     * asked for. */
    g_ed_caret = le;
    g_ed_anchor = had_sel ? ls : le;
    /* What this did to the parse it meant to: a `>` it put before a spoiler's
     * `>!` must not read to ed_repair_orphans as that opener stopping parsing. */
    ed_hidden_build();
    ed_remember();
}

/* A soft newline (Shift+Enter) inside a list or a quote CONTINUES it.
 *
 * Without this the toolbar could only mark the line the caret was on: you got
 * "- one", pressed Shift+Enter, and landed on a bare line with no marker, so
 * every item after the first had to be typed by hand — which is why the list
 * buttons read as "only working on the first entry". Every editor that has
 * lists continues them here, and the continuation is the whole reason the
 * marker is a prefix rather than a mode.
 *
 * An EMPTY item ends the list instead of adding another one: the marker on the
 * current line is removed and no newline is inserted, which is the standard way
 * out and the only one that does not require deleting characters you did not
 * type. Numbering follows the line above (`3.` yields `4.`), so a list built by
 * continuation reads in order; the toolbar's own numbering already worked that
 * way for a multi-line selection.
 */
static void ed_newline(void) {
    /* Enter at the back edge of a formatted run: the newline goes OUTSIDE the
     * closer — a run cannot cross a line (MARKDOWN.md §2, rule 2), and inserting it
     * inside stopped the closer parsing and un-formatted the line above. */
    if (!ed_has_sel() && g_pref_richtext) {
        int cr = ed_closer_run_at(g_ed_caret);
        if (cr > 0) g_ed_caret = g_ed_anchor = g_ed_caret + cr;
    }
    ocg_composer_ed_intent_clear();
    int ls = g_ed_caret, le = g_ed_caret, at = 0, len = 0, kind = -1, i, empty = 1;
    while (ls > 0 && g_ed[ls - 1] != u'\n') ls--;
    while (le < g_ed_len && g_ed[le] != u'\n') le++;
    if      (ed_block_marker(ls, OCG_FMT_BULLET,  &at, &len)) kind = OCG_FMT_BULLET;
    else if (ed_block_marker(ls, OCG_FMT_ORDERED, &at, &len)) kind = OCG_FMT_ORDERED;
    else if (ed_block_marker(ls, OCG_FMT_QUOTE,   &at, &len)) kind = OCG_FMT_QUOTE;
    if (kind < 0) { ocg_composer_ed_insert(u"\n"); return; }

    for (i = at + len; i < le; i++)
        if (g_ed[i] != u' ' && g_ed[i] != u'\t') { empty = 0; break; }
    ocg_composer_ed_begin_edit();
    if (empty) {                        /* the way out of the list */
        ed_delete_range(at, at + len);
        g_ed_caret = g_ed_anchor = at;
        return;
    }
    {
        ocg_wch pre[20];
        if (kind == OCG_FMT_ORDERED) {
            int num = 0;
            for (i = at; i < g_ed_len && g_ed[i] >= u'0' && g_ed[i] <= u'9'; i++)
                num = num * 10 + (g_ed[i] - u'0');
            { char tmp[16]; snprintf(tmp, sizeof tmp, "\n%d. ", num + 1); ocg_ui_to_w(tmp, pre, 20); }
        } else ocg_ui_wcpyn(pre, kind == OCG_FMT_QUOTE ? u"\n> " : u"\n- ", 20);
        /* From the END of the item, not from mid-word: Shift+Enter with the
         * caret in the middle of "one" would otherwise split the text across
         * the marker and leave half of it above. */
        g_ed_caret = g_ed_anchor = le;
        ed_insert_n(pre, ocg_ui_wlen(pre));
    }
}

void ocg_composer_ed_format(int what) {
    switch (what) {
    case OCG_FMT_TABLE:  ocg_composer_te_open(ocg_bars_main(), 0); break;      /* the table editor (MARKDOWN.md §6) */
    case OCG_FMT_BOLD:   ed_fmt_inline(u"*"); break;
    case OCG_FMT_ITALIC: ed_fmt_inline(u"_"); break;
    case OCG_FMT_STRIKE: ed_fmt_inline(u"~"); break;
    case OCG_FMT_CODE:   ed_fmt_inline(u"`"); break;
    default:         ed_fmt_block(what);  break;
    }
}

void ocg_composer_ed_focus(ocg_window *hwnd) {
    ocg_field_ed_focus_set(1);
    g_ed_blink = ocg_ui_now_ms();
    if (hwnd) ocg_field_focus_set(NULL);                   /* the MAIN window owns the keys */
}

/* A cell as the card shows it: on one line, its markup gone. */
static void card_cell(const char *cell, char *out, size_t cap) {
    size_t n = ocg_msgtext_tcell_plain(cell ? cell : "", 0, cell ? strlen(cell) : 0, NULL, 0, out, cap);
    for (size_t i = 0; i < n; i++) if (out[i] == '\n' || out[i] == '\t') out[i] = ' ';
}

/* "+2 more rows · 3 columns", or "4 rows · 3 columns" when every row shows. */
static void card_foot(const oca_table *t, const ed_card *c, char *out, size_t cap) {
    uint32_t shown = c->nrows - (t->header ? 1u : 0u);
    uint32_t more = t->rows > shown ? t->rows - shown : 0;
    if (more) snprintf(out, cap, "+%u more row%s \xC2\xB7 %u column%s", (unsigned)more, more == 1 ? "" : "s",
                       (unsigned)t->cols, t->cols == 1 ? "" : "s");
    else snprintf(out, cap, "%u row%s \xC2\xB7 %u column%s", (unsigned)t->rows, t->rows == 1 ? "" : "s",
                  (unsigned)t->cols, t->cols == 1 ? "" : "s");
}

static void card_measure(const oca_table *t, float avail, ed_card *c) {
    char cell[512], foot[96];
    float lh = ocg_composer_ed_line_h();
    memset(c, 0, sizeof *c);
    uint32_t body = t->header ? 2 : 3;
    if (body > t->rows) body = t->rows;
    c->first = t->header ? 0 : 1;
    c->nrows = (uint8_t)((t->header ? 1 : 0) + body);
    float maxgrid = avail - 2 * CARD_INX - CARD_BTNCOL;
    if (maxgrid < OCG_UIS(80.0f)) maxgrid = OCG_UIS(80.0f);
    float x = 0;
    for (uint8_t k = 0; k < t->cols; k++) {
        float nat = 0;
        for (uint32_t j = 0; j < c->nrows; j++) {
            uint32_t row = c->first + j;
            card_cell(oca_table_cell(t, row, k), cell, sizeof cell);
            float tw = ocg_draw_text_width(cell, row == 0 ? ocg_draw_ui_b() : ocg_draw_ui());
            if (tw > nat) nat = tw;
        }
        nat += 2 * CARD_PX;
        if (nat < CARD_COLMIN) nat = CARD_COLMIN;
        if (nat > CARD_COLMAX) nat = CARD_COLMAX;
        /* The columns that fit; the last takes what is left if that is enough
         * to say something, and the line under the grid counts them all. */
        if (x + nat > maxgrid) {
            if (maxgrid - x >= CARD_COLMIN || k == 0) { c->colw[k] = maxgrid - x; x = maxgrid; c->ncols = k + 1; }
            break;
        }
        c->colw[k] = nat;
        x += nat;
        c->ncols = k + 1;
    }
    c->gw = x;
    card_foot(t, c, foot, sizeof foot);
    c->w = c->gw + CARD_BTNCOL;
    float fw = ocg_draw_text_width(foot, ocg_draw_meta()) + 2 * CARD_PX + CARD_BTNCOL;
    if (c->w < fw) c->w = fw;
    if (c->w > avail - 2 * CARD_INX) c->w = avail - 2 * CARD_INX;
    float h = (float)c->nrows * CARD_RH + CARD_FOOT;
    c->lines = (int)((h + 2 * CARD_INSET) / lh + 0.999f);
    if (c->lines < 2) c->lines = 2;
    if (c->lines > 12) c->lines = 12;
    c->h = (float)c->lines * lh - 2 * CARD_INSET;
}

static void card_get(ocg_wch ch, float avail, ed_card *out) {
    int s = ch - OCG_ED_TAB_BASE;
    const oca_table *t = ocg_composer_ed_tab_at(ch);
    if (!t) { memset(out, 0, sizeof *out); return; }
    if (g_ed_cardc[s].slot_gen != g_ed_tab_gen[s] || g_ed_cardc[s].avail != avail ||
        g_ed_cardc[s].gen != ocg_draw_txt_gen()) {
        card_measure(t, avail, &g_ed_cardc[s].c);
        g_ed_cardc[s].slot_gen = g_ed_tab_gen[s]; g_ed_cardc[s].avail = avail; g_ed_cardc[s].gen = ocg_draw_txt_gen();
    }
    *out = g_ed_cardc[s].c;
}

/* The most lines one card in the ocg_field takes, so the box can hold it whole. */
static int ed_card_max_lines(void) {
    int m = 0;
    for (int i = 0; i < g_ed_ncard; i++) if (g_ed_card[i].lines > m) m = g_ed_card[i].lines;
    return m;
}

static void card_draw(ocg_gfx *rt, const ed_card *c, ocg_rectf r, ocg_rectf box, int sel, int beside) {
    const oca_table *t = ocg_composer_ed_tab_at(c->ch);
    if (!t) return;
    char cell[512], foot[96];
    float rh = CARD_RH, gx = r.left, gy = r.top, gh = (float)c->nrows * rh;
    ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_BASE);
    if (t->header) {
        /* Round at the card's top-left corner only: the fill is clipped to the row. */
        ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(gx, gy, gx + c->gw, gy + rh)));
        ocg_draw_fill_round_a(rt, ocg_draw_rf(gx, gy, gx + c->gw + 2 * OCG_R_CONTROL, gy + rh + 2 * OCG_R_CONTROL),
                     OCG_R_CONTROL, OCG_COL_TEXT, 0.06f);
        ocg_gfx_clip_pop(rt);
    }
    for (uint8_t j = 0; j < c->nrows; j++) {
        uint32_t row = c->first + j;
        float y = gy + (float)j * rh, x = gx;
        ocg_fmtw *fm = row == 0 ? ocg_draw_ui_b() : ocg_draw_ui();
        for (uint8_t k = 0; k < c->ncols; k++) {
            card_cell(oca_table_cell(t, row, k), cell, sizeof cell);
            if (cell[0] && c->colw[k] > 2 * CARD_PX) {
                int was = fm->align;
                uint8_t al = t->align[k];
                fm->align = al == OCT_RT_ALIGN_CENTER ? ST_ALIGN_CENTER : al == OCT_RT_ALIGN_RIGHT ? ST_ALIGN_RIGHT
                                                                                                : ST_ALIGN_LEFT;
                ocg_draw_text(rt, cell, fm, ocg_draw_rf(x + CARD_PX, y, x + c->colw[k] - CARD_PX, y + rh), OCG_COL_TEXT);
                fm->align = was;
            }
            x += c->colw[k];
        }
    }
    for (uint8_t j = 1; j <= c->nrows; j++)
        ocg_draw_fill(rt, ocg_draw_rf(gx, gy + (float)j * rh, gx + c->gw, gy + (float)j * rh + 1), OCG_COL_BORDER);
    {
        float x = gx;
        for (uint8_t k = 0; k < c->ncols; k++) {
            x += c->colw[k];
            ocg_draw_fill(rt, ocg_draw_rf(x, gy, x + 1, gy + gh + 1), OCG_COL_BORDER);
        }
    }
    card_foot(t, c, foot, sizeof foot);
    ocg_draw_text(rt, foot, ocg_draw_meta(), ocg_draw_rf(r.left + CARD_PX, gy + gh + 1, r.right - CARD_PX, r.bottom), OCG_COL_MUTED);
    /* Edit and Remove, top right. */
    ocg_rectf rm = ocg_draw_rf(r.right - OCG_UIS(6.0f) - CARD_BTN, r.top + OCG_UIS(5.0f), r.right - OCG_UIS(6.0f), r.top + OCG_UIS(5.0f) + CARD_BTN);
    ocg_rectf ed = ocg_draw_rf(rm.left - OCG_UIS(2.0f) - CARD_BTN, rm.top, rm.left - OCG_UIS(2.0f), rm.bottom);
    for (int k = 0; k < 2; k++) {
        ocg_rectf b = k ? rm : ed;
        int hov = !ocg_ui_pointer_blocked() && ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y()) && ocg_draw_in_rect(box, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hov) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
        float ih = OCG_UIS(14.0f), bw = b.right - b.left;
        ocg_draw_lucide(rt, k ? OCP_ICON_CLOSE : OCP_ICON_SQUARE_PEN,
                    ocg_draw_rf(b.left + (bw - ih) / 2, b.top + (bw - ih) / 2, b.left + (bw + ih) / 2, b.top + (bw + ih) / 2),
                    hov ? OCG_COL_TEXT : OCG_COL_MUTED);
    }
    if (sel) ocg_draw_fill_round_a(rt, r, OCG_R_CONTROL, OCG_COL_ACCENT, 0.10f);
    ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, sel || beside ? OCG_COL_ACCENT : OCG_COL_BORDER, sel ? 2.0f : 1.0f);
    if (g_n_ed_chit < OCG_ED_TAB_SLOTS) {
        ocg_ed_cardhit *h = &g_ed_chit[g_n_ed_chit++];
        h->ch = c->ch; h->at = c->at; h->r = r;
        h->vis = ocg_draw_rf(r.left > box.left ? r.left : box.left, r.top > box.top ? r.top : box.top,
                    r.right < box.right ? r.right : box.right, r.bottom < box.bottom ? r.bottom : box.bottom);
        if (h->vis.right <= h->vis.left || h->vis.bottom <= h->vis.top) h->vis = ocg_draw_rf(0, 0, 0, 0);
        /* A button half scrolled out of the ocg_field is not one to press. */
        h->edit = ed.top >= box.top && ed.bottom <= box.bottom ? ed : ocg_draw_rf(0, 0, 0, 0);
        h->rm   = rm.top >= box.top && rm.bottom <= box.bottom ? rm : ocg_draw_rf(0, 0, 0, 0);
    }
}

/* The layout, rebuilt only when the text or the width changed. The composition
 * string is spliced in at the caret so it wraps and measures like real text —
 * which is what makes the candidate window land in the right place. */
static st_layout *ed_layout(float w) {
    if (g_ed_layout && g_ed_layout_w == w) return g_ed_layout;
    ocg_composer_ed_invalidate_layout();
    ocg_wch tmp[OCG_ED_MAX + 130];
    int n = 0;
    memcpy(tmp, g_ed, (size_t)g_ed_caret * sizeof(ocg_wch)); n = g_ed_caret;
    if (g_ed_comp_len) { memcpy(tmp + n, g_ed_comp, (size_t)g_ed_comp_len * sizeof(ocg_wch)); n += g_ed_comp_len; }
    memcpy(tmp + n, g_ed + g_ed_caret, (size_t)(g_ed_len - g_ed_caret) * sizeof(ocg_wch));
    n += g_ed_len - g_ed_caret;
    tmp[n] = 0;

    /* One UTF-16 -> UTF-8 walk producing both the layout text and the offset
     * map the caret and hit-testing convert through. */
    /* static: too big for the stack. Room past the text for each card's lines. */
    static char u8[(OCG_ED_MAX + 130) * 3 + OCG_ED_TAB_SLOTS * 24 + 1];
    size_t bytes = 0;
    g_ed_ncard = 0;
    for (int i = 0; i < n; ) {
        g_ed_w2b[i] = (int)bytes;
        uint32_t cp = tmp[i];
        int units = 1;
        if (ed_is_tab(tmp[i]) && g_ed_ncard < OCG_ED_TAB_SLOTS) {
            /* A table (MARKDOWN.md §6): its character on a line of its own,
             * after as many empty lines as the card is tall less one. Every
             * byte of that maps to the one character, so the caret before the
             * card is at its top left and the caret after it at its bottom
             * right; the text after it starts on the next line, whether or not
             * the buffer has a line break there. */
            ed_card *c = &g_ed_card[g_ed_ncard++];
            card_get(tmp[i], w, c);
            c->ch = tmp[i];
            c->at = (g_ed_comp_len && i >= g_ed_caret + g_ed_comp_len) ? i - g_ed_comp_len : i;
            if (bytes && u8[bytes - 1] != '\n') u8[bytes++] = '\n';
            for (int k = 1; k < c->lines; k++) u8[bytes++] = '\n';
            c->xb = bytes;
            u8[bytes++] = (char)(0xE0 | (cp >> 12));
            u8[bytes++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u8[bytes++] = (char)(0x80 | (cp & 0x3F));
            if (i + 1 < n && tmp[i + 1] != u'\n') u8[bytes++] = '\n';
            i++;
            continue;
        }
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n &&
            tmp[i + 1] >= 0xDC00 && tmp[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (tmp[i + 1] - 0xDC00);
            units = 2;
            g_ed_w2b[i + 1] = (int)bytes;     /* both halves map to the char */
        }
        if (cp < 0x80) u8[bytes++] = (char)cp;
        else if (cp < 0x800) {
            u8[bytes++] = (char)(0xC0 | (cp >> 6));
            u8[bytes++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            u8[bytes++] = (char)(0xE0 | (cp >> 12));
            u8[bytes++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u8[bytes++] = (char)(0x80 | (cp & 0x3F));
        } else {
            u8[bytes++] = (char)(0xF0 | (cp >> 18));
            u8[bytes++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            u8[bytes++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            u8[bytes++] = (char)(0x80 | (cp & 0x3F));
        }
        i += units;
    }
    u8[bytes] = 0;
    g_ed_map_units = n;
    g_ed_w2b[n] = (int)bytes;

    g_ed_layout = st_layout_create(ocg_draw_st(), ocg_draw_body()->f, u8, bytes, w, 10000.0f,
                                   ST_ALIGN_LEFT);
    if (!g_ed_layout) return NULL;
    /* Each card's character becomes empty room the card's width; ocg_composer_ed_draw puts
     * the card over its lines. Shorter than the line, so the line keeps its
     * height (the format pins it). */
    for (int k = 0; k < g_ed_ncard; k++) {
        float lh = ocg_composer_ed_line_h();
        st_range_box(g_ed_layout, g_ed_card[k].xb, 3, g_ed_card[k].w + 2 * CARD_INX, lh * 0.5f, lh * 0.4f,
                     0x7AB00000u | (uint32_t)(g_ed_card[k].ch - OCG_ED_TAB_BASE));
    }

    /* Show the formatting AS YOU TYPE (REQ-220) — the same spans the
     * transcript styles, over the same bytes. Plain mode shows the markup as
     * written and restyles nothing. */
    if (g_pref_richtext)
        ocg_msgtext_apply_richtext(g_ed_layout, u8, bytes, 1, 0);
    /* Mark the @mentions AS YOU TYPE, through the daemon's own scanner, and
     * only the ones that RESOLVE — lighting up "@al" mid-word would promise a
     * notification that is not going to happen. */
    {
        const oca_model *m = ocg_ui_model();
        if (m && bytes) {
            oct_mention mm[OCT_MENTION_MAX];
            size_t nm = oct_mention_scan(u8, bytes, mm, OCT_MENTION_MAX);
            if (nm > OCT_MENTION_MAX) nm = OCT_MENTION_MAX;
            for (size_t i = 0; i < nm; i++) {
                /* A person, or a group's handle (REQ-308): both resolve. */
                if (mm[i].kind == OCT_MENTION_USER && !oca_model_user_id(m, mm[i].name) &&
                    !oca_model_group_by_handle(m, mm[i].name)) continue;
                st_range_color(g_ed_layout, mm[i].start, mm[i].len, OCG_COL_ACCENT, 1.0f);
                st_range_weight(g_ed_layout, mm[i].start, mm[i].len, 600);
            }
        }
    }
    /* The unknown words, for the draw to underline (the one the caret is in
     * excepted, which is still being typed). */
    g_n_spm = 0;
    if (g_pref_spell && bytes) {
        oct_spell_miss mm[SPELL_MISS_MAX];
        size_t nm = oct_spell_scan(u8, bytes, mm, SPELL_MISS_MAX);
        if (nm > SPELL_MISS_MAX) nm = SPELL_MISS_MAX;
        for (size_t i = 0; i < nm; i++) {
            if (mm[i].len >= OCT_SPELL_WORD_MAX) continue;
            char wd[OCT_SPELL_WORD_MAX];
            memcpy(wd, u8 + mm[i].start, mm[i].len); wd[mm[i].len] = 0;
            int ign = 0;
            for (int k = 0; k < g_n_sp_ignored && !ign; k++) ign = !strcmp(g_sp_ignored[k], wd);
            if (ign) continue;
            g_spm[g_n_spm].at = mm[i].start; g_spm[g_n_spm].len = mm[i].len;
            memcpy(g_spm[g_n_spm].word, wd, mm[i].len + 1);
            g_n_spm++;
        }
    }
    g_ed_layout_w = w;
    return g_ed_layout;
}

int ocg_composer_ed_lines(float w) {
    st_layout *tl = ed_layout(w);
    if (!tl || (!g_ed_len && !g_ed_comp_len)) return 1;
    st_metrics tm;
    st_layout_metrics(tl, &tm);
    return tm.lines < 1 ? 1 : tm.lines;
}

void ocg_composer_ed_caret_kill(void) {
    if (!ocg_field_caret_owned()) return;
    ocg_field_caret_owned_set(0);
    ocg_field_caret_at()->x = ocg_field_caret_at()->y = -32768;
    ocg_field_caret_h_set(0);
    ocg_plat_text_caret(ocg_draw_win(), NULL);
}

/* `cr` is the composer's caret rect in DIPs, as it draws it. Not focused, it
 * places nothing: another drawn ocg_field may hold the caret this frame, and a
 * caret nobody placed is removed at the end of the paint (ocg_field_caret_placed()). */
static void ed_caret_sync(ocg_rectf cr) {
    if (!ocg_composer_ed_focused()) return;
    SDL_Rect area = { OCG_PX(cr.left), OCG_PXY(cr.top), 1, OCG_PX(cr.bottom - cr.top) };
    ocg_field_caret_place(area);
}

static int ed_caret_rect(ocg_rectf box, ocg_rectf *out) {
    st_layout *tl = ed_layout(box.right - box.left);
    if (!tl) return 0;
    int pos = g_ed_caret + g_ed_comp_len;
    st_rect cr = st_hit_pos(tl, ed_b(pos), false);
    float top = cr.y, h = cr.h;
    /* Only the X comes from the cluster. Its HEIGHT is a property of the LINE,
     * and asking the cluster instead is a bug the moment a run on that line is
     * not full size — which is exactly what a collapsed delimiter is (0.1 DIP,
     * st_range_hide). The caret then came back 0.1 DIP tall — and that wrong
     * answer moves the drawn caret, the system caret a screen reader tracks,
     * and the IME candidate window all at once. */
    st_line lm[64];
    int n = st_layout_lines(tl, lm, 64);
    if (n > 64) n = 64;
    size_t pb = ed_b(pos);
    for (int i = 0; i < n; i++) {
        if (pb < lm[i].off + lm[i].len || i == n - 1) {
            top = lm[i].y; h = lm[i].height;
            break;
        }
    }
    *out = ocg_draw_rf(box.left + cr.x, box.top + top - g_ed_scroll,
              box.left + cr.x + 1.6f, box.top + top + h - g_ed_scroll);
    return 1;
}

/* Word boundaries for Ctrl+Left/Right and Ctrl+Backspace. Deliberately simple:
 * runs of non-space, which is what a message composer needs and what every user
 * expectation here is built on. */
static int ed_word_left(int from) {
    int i = from;
    while (i > 0 && g_ed[i - 1] == u' ') i--;
    while (i > 0 && g_ed[i - 1] != u' ') i--;
    return i;
}

static int ed_word_right(int from) {
    int i = from;
    while (i < g_ed_len && g_ed[i] != u' ') i++;
    while (i < g_ed_len && g_ed[i] == u' ') i++;
    return i;
}

/* Copy takes a card as its Markdown (MARKDOWN.md §6): what lands on the
 * clipboard is what would be sent. */
static void ed_clip_copy(ocg_window *hwnd) {
    if (!ed_has_sel()) return;
    char *u8 = ed_md_range(ed_sel_lo(), ed_sel_hi());
    if (!u8) return;
    ocg_ui_copy_to_clipboard(hwnd, u8);
    free(u8);
}

/* Paste what is not text as attachments (REQ-140): copied files as themselves,
 * so a GIF keeps its animation; otherwise an image, as the source put it on the
 * clipboard (the platform answers for its clipboard). Anything that also
 * carries text pastes as text. Returns 1 if it attached something. The New
 * message pane pastes text only; its files come by Attach or a drop. */
static int clip_paste_attach(ocg_window *hwnd) {
    if (!ocg_ui_client() || !ocg_ui_sel() || ocg_ui_view() == OCG_VIEW_NEWMSG) return 0;
    char *files = ocg_plat_clipboard_files();
    if (files) {
        int np = 0;
        for (const char *p = files; *p && np < OCG_FTRAY_MAX; p += strlen(p) + 1, np++) ocg_composer_ftray_add(hwnd, p);
        free(files);
        return np > 0;
    }
    if (!SDL_HasClipboardText()) {
        size_t n = 0; char ext[8];
        uint8_t *d = ocg_plat_clipboard_image(&n, ext);
        if (d && n) {
            char name[64];
            time_t now = ocg_ui_app_time(); struct tm t;
            if (!ocs_localtime_r(&now, &t)) memset(&t, 0, sizeof t);
            snprintf(name, sizeof name, "pasted-image-%04d%02d%02d-%02d%02d%02d.%s",
                     t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, ext);
            ocg_composer_ftray_add_mem(hwnd, name, d, n);
            return 1;
        }
        free(d);
    }
    return 0;
}

void ocg_composer_ed_paste_text(const char *src) {
    if (!src || !src[0]) return;
    ocg_wch *w = malloc(((size_t)strlen(src) + 1) * sizeof(ocg_wch));
    if (!w) return;
    ocg_ui_to_w(src, w, (int)strlen(src) + 1);
    static ocg_wch tmp[OCG_ED_MAX + 1];
    int n = 0;
    for (int i = 0; w[i] && n < OCG_ED_MAX; i++) {
        if (w[i] == '\r' && w[i + 1] == '\n') continue;
        tmp[n++] = w[i] == '\r' ? '\n' : w[i];
    }
    tmp[n] = 0;
    ed_tab_clean(tmp, n);
    ocg_composer_ed_insert(tmp);
    free(w);
}

int ocg_composer_ed_tab_insert(ocg_window *hwnd, oca_table *t) {
    if (!t) return 0;
    char *md = oca_table_to_markdown(t);
    size_t mdl = md ? strlen(md) : 0;
    free(md);
    if (!mdl || mdl > OCW_MAX_BODY_SIZE) {
        oca_table_free(t);
        ocg_composer_hint("That table is larger than a message can carry.", 1);
        return 0;
    }
    if (g_ed_len - (ed_sel_hi() - ed_sel_lo()) + 3 > OCG_ED_MAX) {
        oca_table_free(t);
        ocg_composer_hint("The message is too long for another table.", 1);
        return 0;
    }
    ocg_wch ch = ocg_composer_ed_tab_new(t);
    if (!ch) { ocg_composer_hint("A message can hold no more tables.", 1); return 0; }
    ocg_composer_ed_intent_clear();
    ocg_composer_ed_begin_edit();
    if (ed_has_sel()) ed_delete_range(ed_sel_lo(), ed_sel_hi());
    int c = g_ed_caret, n = 0;
    ocg_wch seq[3];
    if (c > 0 && g_ed[c - 1] != u'\n') seq[n++] = u'\n';
    seq[n++] = ch;
    int after = c < g_ed_len && g_ed[c] != u'\n';
    if (after) seq[n++] = u'\n';
    ed_insert_n(seq, n);
    if (after) g_ed_caret = g_ed_anchor = g_ed_caret - 1;
    ocg_composer_ed_changed(hwnd);
    return 1;
}

void ocg_composer_pastechoice_close(void) {
    if (!g_pch_open && !g_pch_text) return;
    g_pch_open = 0;
    free(g_pch_text); g_pch_text = NULL;
    oca_table_free(g_pch_tsv); g_pch_tsv = NULL;
    free(g_pch_pic); g_pch_pic = NULL; g_pch_pic_len = 0;
    for (int i = 0; i < OCG_PCH_N; i++) g_pch_btn[i] = ocg_draw_rf(0, 0, 0, 0);
    g_pch_panel = ocg_draw_rf(0, 0, 0, 0);
    ocg_ui_invalidate();
}

static void pastechoice_open(const char *text, oca_table *t) {
    ocg_composer_pastechoice_close();
    g_pch_text = strdup(text);
    g_pch_tsv = t;
    if (!g_pch_text) { oca_table_free(t); g_pch_tsv = NULL; return; }
    /* The picture, once, now: the web asks the browser for it, which is a
     * wait, and it is the one question the chooser has to answer before it
     * can be drawn. The tray lives in a conversation, so the New message pane
     * offers no Image. */
    g_pch_ext[0] = '\0';
    if (ocg_ui_view() != OCG_VIEW_NEWMSG && ocg_ui_client() && ocg_ui_sel()) {
        g_pch_pic = ocg_plat_clipboard_picture(&g_pch_pic_len, g_pch_ext);
        if (g_pch_pic && !g_pch_pic_len) { free(g_pch_pic); g_pch_pic = NULL; }
    }
    g_pch_focus = OCG_PCH_TABLE;
    g_pch_open = 1;
    ocg_ui_invalidate();
}

int ocg_composer_pastechoice_offered(int k) {
    return k != OCG_PCH_IMAGE || g_pch_pic != NULL || (ocg_ui_view() != OCG_VIEW_NEWMSG && ocg_ui_client() && ocg_ui_sel());
}

static void png_sink(void *ctx, void *data, int size) {
    png_sink_t *o = ctx;
    if (o->bad || size <= 0) return;
    if (o->n + (size_t)size > o->cap) {
        size_t c = o->cap ? o->cap * 2 : 65536;
        while (c < o->n + (size_t)size) c *= 2;
        uint8_t *g = realloc(o->p, c);
        if (!g) { o->bad = 1; return; }
        o->p = g; o->cap = c;
    }
    memcpy(o->p + o->n, data, (size_t)size);
    o->n += (size_t)size;
}

static uint8_t *table_png(const oca_table *t, size_t *len) {
    *len = 0;
    char *md = t ? oca_table_to_markdown(t) : NULL;
    if (!md || !ocg_draw_gfx()) { free(md); return NULL; }
    oca_msg m;
    memset(&m, 0, sizeof m);
    m.body = md;
    m.message_id = TABLE_PNG_MID;
    uint8_t *png = NULL;
    ocg_mlay_ent *e = ocg_msgtext_body_layout(&m, 4000.0f);
    if (e && e->ntab >= 1 && e->tab[0].w > 0) {
        ocg_mtab *tb = &e->tab[0];
        float pad = OCG_UIS(12.0f), sc = ocg_gfx_scale(ocg_draw_gfx());
        float W = tb->w + 2 * pad, H = tb->h + 2 * pad;
        int pw = (int)(W * sc + 0.999f), ph = (int)(H * sc + 0.999f);
        uint8_t *rgba = (pw > 0 && ph > 0 && pw <= 4096 && ph <= 8192) ? malloc((size_t)pw * ph * 4) : NULL;
        if (rgba && ocg_gfx_target_begin(ocg_draw_gfx(), pw, ph, OCG_COL_BASE)) {
            ocg_rectf keep = ocg_msgtext_tab_clip();
            ocg_msgtext_tab_clip_set(ocg_draw_rf(0, 0, 0, 0));
            ocg_msgtext_mtab_draw(ocg_draw_gfx(), &m, e, 0, pad, pad - OCG_TAB_GAP, tb->w);
            ocg_msgtext_tab_clip_set(keep);
            if (ocg_gfx_target_end(ocg_draw_gfx(), rgba)) {
                png_sink_t o = { 0 };
                if (stbi_write_png_to_func(png_sink, &o, pw, ph, 4, rgba, pw * 4) && !o.bad) {
                    png = o.p;
                    *len = o.n;
                } else {
                    free(o.p);
                }
            }
        }
        free(rgba);
    }
    free(md);
    return png;
}

void ocg_composer_pastechoice_pick(ocg_window *hwnd, int k) {
    if (!g_pch_open || k < 0 || k >= OCG_PCH_N || !ocg_composer_pastechoice_offered(k)) return;
    if (k == OCG_PCH_TABLE) {
        oca_table *t = g_pch_tsv;
        g_pch_tsv = NULL;
        char *h = ocg_plat_clipboard_html();
        if (h) {
            oca_table *ht = oca_table_from_html(h, strlen(h));
            if (ht && ht->rows == t->rows && ht->cols == t->cols) { oca_table_free(t); t = ht; }
            else oca_table_free(ht);
            free(h);
        }
        if (g_pref_richtext) ocg_composer_ed_tab_insert(hwnd, t);
        else {
            /* Plain text shows the markup as written, so the table goes in as
             * its Markdown. */
            char *md = oca_table_to_markdown(t);
            oca_table_free(t);
            if (md) { ocg_composer_ed_paste_text(md); free(md); }
            ocg_composer_ed_changed(hwnd);
        }
    } else if (k == OCG_PCH_IMAGE) {
        /* The clipboard's own picture when it has one (Excel puts one there);
         * otherwise the cells drawn here, from the same table Table would make
         * -- the HTML's when it matches, so links and bold show. */
        if (!g_pch_pic) {
            oca_table *t = g_pch_tsv, *ht = NULL;
            char *h = ocg_plat_clipboard_html();
            if (h) {
                ht = oca_table_from_html(h, strlen(h));
                if (ht && t && (ht->rows != t->rows || ht->cols != t->cols)) { oca_table_free(ht); ht = NULL; }
                free(h);
            }
            g_pch_pic = table_png(ht ? ht : t, &g_pch_pic_len);
            oca_table_free(ht);
            snprintf(g_pch_ext, sizeof g_pch_ext, "png");
            if (!g_pch_pic) {
                ocg_feedback_failed("The table could not be made into a picture. Paste it as a table instead.");
                ocg_composer_pastechoice_close();
                ocg_ui_invalidate();
                return;
            }
        }
        char name[64];
        time_t now = ocg_ui_app_time(); struct tm tv;
        if (!ocs_localtime_r(&now, &tv)) memset(&tv, 0, sizeof tv);
        snprintf(name, sizeof name, "pasted-table-%04d%02d%02d-%02d%02d%02d.%s",
                 tv.tm_year + 1900, tv.tm_mon + 1, tv.tm_mday, tv.tm_hour, tv.tm_min, tv.tm_sec,
                 g_pch_ext[0] ? g_pch_ext : "png");
        uint8_t *d = g_pch_pic;
        size_t n = g_pch_pic_len;
        g_pch_pic = NULL; g_pch_pic_len = 0;
        ocg_composer_ftray_add_mem(hwnd, name, d, n);
    } else {
        ocg_composer_ed_paste_text(g_pch_text);
        ocg_composer_ed_changed(hwnd);
    }
    ocg_composer_pastechoice_close();
    ocg_composer_ed_focus(hwnd);
    ocg_ui_invalidate();
}

int ocg_composer_pastechoice_key(ocg_window *hwnd, int vk) {
    if (!g_pch_open) return 0;
    if (vk == OCG_KEY_SHIFT || vk == OCG_KEY_CONTROL || vk == OCG_KEY_ALT) return 0;
    if (vk == OCG_KEY_ESCAPE) { ocg_composer_pastechoice_close(); return 1; }
    if (vk == OCG_KEY_RETURN || vk == OCG_KEY_SPACE) { ocg_composer_pastechoice_pick(hwnd, g_pch_focus); return 1; }
    int dir = vk == OCG_KEY_RIGHT || (vk == OCG_KEY_TAB && !ocg_ui_mod_down(OCG_KEY_SHIFT)) ? 1
            : vk == OCG_KEY_LEFT || vk == OCG_KEY_TAB ? -1 : 0;
    if (dir) {
        do g_pch_focus = (g_pch_focus + OCG_PCH_N + dir) % OCG_PCH_N; while (!ocg_composer_pastechoice_offered(g_pch_focus));
        ocg_ui_invalidate();
        return 1;
    }
    ocg_composer_pastechoice_close();
    return 0;
}

int ocg_composer_pastechoice_click(ocg_window *hwnd, float x, float y) {
    if (!g_pch_open) return 0;
    for (int k = 0; k < OCG_PCH_N; k++)
        if (ocg_composer_pastechoice_offered(k) && ocg_draw_in_rect(g_pch_btn[k], x, y)) { ocg_composer_pastechoice_pick(hwnd, k); return 1; }
    int inside = ocg_draw_in_rect(g_pch_panel, x, y);
    if (!inside) ocg_composer_pastechoice_close();
    return inside;
}

void ocg_composer_draw_pastechoice(ocg_gfx *rt, float W, float H) {
    for (int k = 0; k < OCG_PCH_N; k++) g_pch_btn[k] = ocg_draw_rf(0, 0, 0, 0);
    g_pch_panel = ocg_draw_rf(0, 0, 0, 0);
    if (!g_pch_open || !g_pch_tsv) return;
    /* A question about the ocg_field with the keys: once it has lost them -- another
     * conversation, another view -- there is nothing left to paste into. */
    if (!ocg_composer_ed_focused() || g_ed_box.right <= g_ed_box.left) { ocg_composer_pastechoice_close(); return; }
    if (ocg_ui_modal_open()) return;
    static const char *const LBL[OCG_PCH_N] = { "Table", "Image", "Text" };
    char title[64];
    snprintf(title, sizeof title, "Paste %u \xC3\x97 %u cells as", (unsigned)g_pch_tsv->rows + 1u,
             (unsigned)g_pch_tsv->cols);
    float pad = OCG_UIS(10.0f), bh = OCG_UIS(30.0f), gap = OCG_UIS(6.0f), th = ocg_draw_meta()->line_h + OCG_UIS(6.0f);
    float bw[OCG_PCH_N], row = 0;
    for (int k = 0; k < OCG_PCH_N; k++) {
        bw[k] = ocg_composer_pastechoice_offered(k) ? ocg_draw_text_width(LBL[k], ocg_draw_ui()) + OCG_UIS(30.0f) : 0;
        if (bw[k] > 0) row += bw[k] + (row > 0 ? gap : 0);
    }
    float tw = ocg_draw_text_width(title, ocg_draw_meta());
    float pw = 2 * pad + (row > tw ? row : tw), ph = pad + th + bh + pad;
    ocg_rectf cr;
    if (!ed_caret_rect(g_ed_box, &cr)) cr = ocg_draw_rf(g_ed_box.left, g_ed_box.top, g_ed_box.left + 1, g_ed_box.top + ocg_composer_ed_line_h());
    float px = cr.left - OCG_UIS(12.0f), py = cr.top - ph - OCG_UIS(6.0f);
    if (py < OCG_UIS(8.0f)) py = cr.bottom + OCG_UIS(6.0f);
    if (px + pw > W - OCG_UIS(8.0f)) px = W - OCG_UIS(8.0f) - pw;
    if (px < OCG_UIS(8.0f)) px = OCG_UIS(8.0f);
    if (py + ph > H - OCG_UIS(4.0f)) py = H - OCG_UIS(4.0f) - ph;
    ocg_rectf p = ocg_draw_rf(px, py, px + pw, py + ph);
    g_pch_panel = p;
    ocg_draw_fill_round_a(rt, ocg_draw_rf(p.left + 1, p.top + 3, p.right + 1, p.bottom + 3), OCG_R_OVERLAY, 0x000000, 0.18f);   /* shadow */
    ocg_draw_fill_round(rt, p, OCG_R_OVERLAY, OCG_COL_BASE);
    ocg_draw_stroke_round(rt, p, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
    ocg_draw_text(rt, title, ocg_draw_meta(), ocg_draw_rf(p.left + pad, p.top + pad - OCG_UIS(2.0f), p.right - pad, p.top + pad + th - OCG_UIS(2.0f)),
              OCG_COL_MUTED);
    float x = p.left + pad, y = p.top + pad + th;
    for (int k = 0; k < OCG_PCH_N; k++) {
        if (bw[k] <= 0) continue;
        ocg_rectf b = ocg_draw_rf(x, y, x + bw[k], y + bh);
        int on = g_pch_focus == k, hov = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, on ? OCG_COL_ACCENT : hov ? OCG_COL_HOVER : OCG_COL_INPUT);
        if (!on) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        int was = ocg_draw_ui()->align;
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, LBL[k], ocg_draw_ui(), b, on ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
        ocg_draw_ui()->align = was;
        g_pch_btn[k] = b;
        x = b.right + gap;
    }
}

void ocg_composer_snippet_compose(ocg_window *hwnd, const char *text) {
    if (!ocg_ui_client() || !ocg_ui_sel() || !text || !text[0]) return;
    size_t n = strlen(text);
    if (n > OCW_SNIPPET_MAX_SIZE) { ocg_feedback_failed("A snippet can be at most 1 MB."); return; }
    ocg_text_field f[2] = {
        { OCG_FF_TEXT,   "Title", "What it is, for the card and for search.", "" },
        { OCG_FF_CHOICE, "Language", "Plain text|C|Python|JavaScript|Shell|JSON|YAML|SQL|Go", "0" },
    };
    /* A first line that is short names it well enough to start from. */
    const char *nl = strchr(text, '\n');
    size_t fl = nl ? (size_t)(nl - text) : n;
    if (fl > 0 && fl <= 60) { memcpy(f[0].value, text, fl); f[0].value[fl] = '\0'; }
    else snprintf(f[0].value, sizeof f[0].value, "Snippet");
    if (!ocg_modal_form_dialog(hwnd, "Create snippet", f, 2)) return;
    if (!f[0].value[0]) snprintf(f[0].value, sizeof f[0].value, "Snippet");
    int lang = atoi(f[1].value);
    if (lang < 0 || lang >= OCT_LANG_COUNT) lang = OCT_LANG_NONE;
    if (oca_client_post_snippet(ocg_ui_client(), ocg_ui_sel(), 0, f[0].value, oct_lex_name(lang), text))
        ocg_feedback_confirm("Posting the snippet\xE2\x80\xA6");
    else ocg_feedback_failed("The snippet could not be posted.");
}

/* `n` bytes of text: how many characters. */
static size_t chars_of(const char *s, size_t n) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) k++;
    return k;
}

/* Edit a snippet (REQ-226). One of up to SNIP_EDIT_CHARS characters is edited
 * here, its title, language and text in one form. A longer one is not typed
 * into a dialog: its text is replaced by the clipboard's, when that is asked
 * for, and its title and language changed as any one's. */
#define SNIP_EDIT_CHARS 2000
void ocg_composer_snippet_edit(ocg_window *hwnd, uint64_t mid, uint64_t aid) {
    const oca_msg *on = NULL;
    const oca_attachment *at = ocg_msgtext_snip_find(mid, aid, &on);
    if (!ocg_ui_client() || !at || !ocg_ui_msg_may_edit(ocg_ui_model(), on)) return;
    size_t n = 0;
    const char *now = ocg_msgtext_snip_text(aid, &n);
    if (!now) { ocg_msgtext_snip_want(aid); ocg_feedback_failed("The snippet has not loaded yet."); return; }
    int in_place = chars_of(now, n) <= SNIP_EDIT_CHARS && n < OCG_FIELD_BUF;
    uint64_t cid = ocg_ui_msg_channel_of(mid);
    char *was = malloc(n + 1), *clip = in_place ? NULL : SDL_GetClipboardText();
    static char text[OCG_FIELD_BUF];
    if (!was) { SDL_free(clip); return; }
    memcpy(was, now, n); was[n] = '\0';          /* the cache may turn over while the dialog is up */
    size_t cn = clip ? strlen(clip) : 0;
    char clipsize[32], hint[160];
    ocg_ui_human_bytes(cn, clipsize, sizeof clipsize);
    if (cn) snprintf(hint, sizeof hint, "The clipboard has %s of text. It takes the place of all of the snippet's.", clipsize);
    else snprintf(hint, sizeof hint, "The clipboard has no text: copy the new text first.");
    ocg_text_field f[3] = {
        { .kind = OCG_FF_TEXT,   .label = "Title", .hint = "What it is, for the card and for search." },
        { .kind = OCG_FF_CHOICE, .label = "Language", .hint = "Plain text|C|Python|JavaScript|Shell|JSON|YAML|SQL|Go" },
        { .kind = in_place ? OCG_FF_MULTILINE : OCG_FF_CHECK },
    };
    snprintf(f[0].value, sizeof f[0].value, "%s", at->title);
    snprintf(f[1].value, sizeof f[1].value, "%d", oct_lex_language(at->language));
    if (in_place) {
        snprintf(text, sizeof text, "%s", was);
        f[2].label = "Text"; ocg_modal_form_longer(2, text, sizeof text);
    } else {
        f[2].label = "Replace the text with the clipboard's"; f[2].hint = hint;
        snprintf(f[2].value, sizeof f[2].value, "%d", cn ? 1 : 0);
    }
    if (ocg_modal_form_dialog(hwnd, "Edit snippet", f, 3)) {
        int paste = !in_place && atoi(f[2].value) != 0;
        const char *to = in_place ? text : paste ? (clip ? clip : "") : was;
        int lang = atoi(f[1].value);
        if (lang < 0 || lang >= OCT_LANG_COUNT) lang = OCT_LANG_NONE;
        if (!f[0].value[0]) snprintf(f[0].value, sizeof f[0].value, "Snippet");
        if (!to[0]) ocg_feedback_failed(paste ? "The clipboard has no text: copy the new text first." : "A snippet needs some text.");
        else if (strlen(to) > OCW_SNIPPET_MAX_SIZE) ocg_feedback_failed("A snippet can be at most 1 MB.");
        else if (oca_client_edit_snippet(ocg_ui_client(), cid, mid, aid, f[0].value, oct_lex_name(lang), to))
            ocg_feedback_confirm("Saving the snippet\xE2\x80\xA6");
        else ocg_feedback_failed("The snippet could not be saved.");
    }
    SDL_free(clip);
    free(was);
}

static void ed_clip_paste(ocg_window *hwnd) {
    ocg_composer_pastechoice_close();
    if (clip_paste_attach(hwnd)) return;
    char *src = SDL_GetClipboardText();
    if (src && src[0]) {
        /* Cells from a sheet ask first. */
        oca_table *t = oca_table_from_tsv(src, strlen(src));
        if (t) pastechoice_open(src, t);
        else if (ocg_ui_sel() && oca_snippet_offer(src, strlen(src))) {
            /* Long enough to read better as a snippet (REQ-226): asked first. */
            free(g_snip_paste);
            g_snip_paste = strdup(src);
            int lines = 1;
            for (const char *q = src; *q; q++) if (*q == '\n' && q[1]) lines++;
            char body[200];
            snprintf(body, sizeof body,
                     "That is %d lines. As a snippet it shows its first few lines, opens whole "
                     "with its colours, and stays searchable.", lines);
            ocg_modal_confirm_open(hwnd, OCG_CONF_SNIPPET_PASTE, 0, "Make it a snippet?", body, "Make a snippet");
        }
        else ocg_composer_ed_paste_text(src);
    }
    SDL_free(src);
}

void ocg_composer_ed_changed(ocg_window *hwnd) {
    g_cmp_hint[0] = '\0';                 /* an edit answers the hint */
    ocg_composer_ooo_note_dirty = 1;                 /* and may mention someone away */
    /* The typing indicator used to ride EN_CHANGE from the RichEdit. This is that
     * notification's replacement, and the rate limit is the same 2s. */
    uint32_t now = (uint32_t)ocg_ui_now_ms();
    if (ocg_ui_client() && ocg_ui_sel() && now - g_last_typing > 2000) {
        /* Not from the New message pane: its text is for somebody who is not in
         * the channel sel names, and they would see you typing into theirs. */
        if (ocg_ui_view() != OCG_VIEW_NEWMSG) {
            /* In a thread when the box replies in one (ocg_composer_send), so it
             * shows in that thread's pane and not in the main scroll (REQ-121). */
            const oca_model *tm = ocg_ui_model();
            /* Not where they may not post: nothing they type will be said. */
            uint64_t tcid = tm && tm->thread_open ? tm->thread_channel : ocg_ui_sel();
            if (tm && !oca_model_may_post(tm, tcid)) {}
            else if (tm && tm->thread_open) oca_client_typing(ocg_ui_client(), tm->thread_channel, tm->thread_parent);
            else oca_client_typing(ocg_ui_client(), ocg_ui_sel(), 0);
            g_last_typing = now;
        }
    }
    ed_repair_orphans();      /* before anything measures or draws */
    ed_remember();
    /* The draft is behind again. The write itself is debounced on the
     * ordinary tick: a frame per keystroke would be chattier than anything else
     * this client sends, and a draft nobody is reading yet does not need to be
     * that fresh. Leaving, blurring and quitting all flush immediately. */
    g_draft_dirty = 1;
    g_draft_touch_ms = ocg_ui_now_ms();
    ocg_composer_ac_rebuild();
    if (ocg_composer_remeasure()) ocg_composer_layout_composer(hwnd);
    g_ed_blink = ocg_ui_now_ms();       /* a caret that blinks while you type reads as lag */
    ocg_ui_invalidate();
}

/* Where typed text goes when the caret sits against an invisible marker.
 *
 * Inside it, always. The caret canonicalises LEFT, so at the front edge of a
 * bold word it sits before the opening delimiter — and text inserted there
 * would leave `X*bold*`, which is not emphasis at a word boundary, so the
 * repair pass would then drop the formatting off a word the user was only
 * editing. Landing inside keeps it: typing at either edge of a formatted run
 * joins that run.
 *
 * This is the one place the ocg_field departs from Slack, and it departs because
 * the markup is in band. Slack has no delimiters to be on the wrong side of, so
 * it can make the new character plain and leave the old one bold; the same
 * choice here costs the whole word its formatting, silently. Extending is the
 * smaller surprise, and Ctrl+B on the character undoes it. */
static int ed_caret_for_typing(void) {
    int c = g_ed_caret;
    /* Openers only. Stepping over a CLOSER would leave the run, which is the
     * opposite of what the caret sitting there means: at the back edge of a
     * bold word, typing continues the bold. */
    while (c < g_ed_len && (ed_char_hidden(c) == ED_H_OPEN)) c++;
    return c;
}

/* A typed emoticon ending at the caret becomes its emoji (emoticon.h), as an
 * edit of its own before the space that follows it: Undo puts the typed text
 * back. The ocg_field holds its Markdown, so code is seen by its backticks. */
static void ed_emoticon_at_caret(void) {
    static char text[OCG_ED_MAX * 4 + 1], head[OCG_ED_MAX * 4 + 1];
    int len = ocg_ui_to_u8n(g_ed, g_ed_len, text, sizeof text);
    int caret = ocg_ui_to_u8n(g_ed, g_ed_caret, head, sizeof head);
    size_t start = 0;
    const char *emoji = oca_emoticon_typed(g_pref_emoticons, text, (size_t)len, (size_t)caret, &start);
    if (!emoji) return;
    int n = caret - (int)start;          /* an emoticon is ASCII: bytes are units */
    ocg_wch w[8];
    int wn = ocg_ui_to_w(emoji, w, 8);
    ocg_composer_ed_begin_edit();
    ed_delete_range(g_ed_caret - n, g_ed_caret);
    ed_insert_n(w, wn);
}

/* Smart punctuation (smartpunct.h): when typing `ch` at the caret makes a
 * quote curly or an ASCII spelling typographic, `ch` goes in as typed, then the
 * replacement as an edit of its own, so Ctrl+Z puts back what was typed.
 * Returns 1 when it did, and the caller is done with the character. */
static int ed_smart_punct(ocg_window *hwnd, ocg_wch ch) {
    if (!g_pref_smart_punct || ed_has_sel()) return 0;
    static char text[OCG_ED_MAX * 4 + 1], head[OCG_ED_MAX * 4 + 1];
    int len = ocg_ui_to_u8n(g_ed, g_ed_len, text, sizeof text);
    int caret = ocg_ui_to_u8n(g_ed, g_ed_caret, head, sizeof head);
    size_t start = 0;
    char out[16];
    if (!oca_smart_punct_typed(1, text, (size_t)len, (size_t)caret, (unsigned)ch, &start, out, sizeof out)) return 0;
    int back = caret - (int)start;          /* what it takes before the caret is ASCII: bytes are units */
    ocg_wch s[2] = { ch, 0 }, w[8];
    int wn = ocg_ui_to_w(out, w, 8);
    ocg_composer_ed_insert(s);
    ocg_composer_ed_begin_edit();
    ed_delete_range(g_ed_caret - back - 1, g_ed_caret);
    ed_insert_n(w, wn);
    ocg_composer_ed_changed(hwnd);
    return 1;
}

int ocg_composer_ed_char(ocg_window *hwnd, ocg_wch ch) {
    /* The group's Add people ocg_field keeps every character while it has the
     * keys: the composer is off screen, and must not collect them. */
    if (ocg_composer_grp_pick_has_keys() || (ocg_composer_chan_pick_live() && g_chan_pick_focus)) {
        ocg_composer_tgt_char(ch); ocg_ui_invalidate(); return 1;
    }
    if (ocg_ui_view() == OCG_VIEW_NEWMSG && g_nm_to_focus && ocg_composer_tgt_char(ch)) {
        ocg_ui_invalidate();
        return 1;
    }
    if (!ocg_field_ed_focus()) return 0;
    if (ocg_draw_preview() && ocg_ui_view() != OCG_VIEW_NEWMSG) return 1;   /* the ocg_field takes no edits while previewed */
    if (g_pch_open) ocg_composer_pastechoice_close();     /* typing on answers the chooser: nothing pasted */
    if (ch == u'\t') return 1;               /* Tab is navigation, never text */
    if (ch < 0x20 && ch != u'\n') return 1;  /* control chars: eaten, not inserted */
    if (ocg_composer_ed_tab_reserved(ch)) ch = 0xFFFD;    /* a table's character is never typed */
    if (ch == u' ' && !ed_has_sel()) ed_emoticon_at_caret();
    if (ed_smart_punct(hwnd, ch)) return 1;
    ocg_wch s[2] = { ch, 0 };
    if (!ed_has_sel() && g_pref_richtext) {
        if (ch == u' ' || ch == u'\n') {
            /* Whitespace at the back edge of a formatted run: the dialect
             * cannot hold it against the closer (MARKDOWN.md §2), so it goes
             * OUTSIDE — and for a space, the CONTINUATION arms, so the next
             * word pulls the formatting forward. A newline ends the run
             * outright: a run cannot cross a line. Before this, the space
             * landed inside, stopped the closer parsing, and the orphan
             * repair silently unbolded what you were mid-way through typing. */
            int cr = ed_closer_run_at(g_ed_caret);
            if (cr > 0) {
                g_ed_caret = g_ed_anchor = g_ed_caret + cr;
                ocg_composer_ed_insert(s);
                g_ed_cont = (ch == u' ');
                ocg_composer_ed_changed(hwnd);
                return 1;
            }
            if (ch == u'\n') g_ed_cont = 0;
        } else {
            if (g_ed_cont) {
                /* The word after the gap: pull the closer run forward over the
                 * whitespace so this character lands back inside the run. */
                int w = g_ed_caret;
                while (w > 0 && (g_ed[w - 1] == u' ' || g_ed[w - 1] == u'\t')) w--;
                int cr = 0;
                while (w - cr > 0 && ed_char_hidden(w - cr - 1) == ED_H_CLOSE) cr++;
                if (w < g_ed_caret && cr > 0 && cr <= 8) {
                    ocg_wch run[8];
                    int tgt = g_ed_caret - cr;
                    for (int i = 0; i < cr; i++) run[i] = g_ed[w - cr + i];
                    ocg_composer_ed_begin_edit();
                    ed_delete_range(w - cr, w);
                    g_ed_caret = g_ed_anchor = tgt;
                    ed_insert_n(s, 1);
                    ed_insert_n(run, cr);
                    g_ed_caret = g_ed_anchor = g_ed_caret - cr;
                    ocg_composer_ed_changed(hwnd);
                    return 1;
                }
                g_ed_cont = 0;                 /* the pattern is gone; disarm */
            }
            if (g_ed_n_pending) {
                /* The style(s) toggled on with nothing to wrap: the first
                 * character arrives already wrapped, caret inside. */
                int np = g_ed_n_pending;
                ocg_composer_ed_begin_edit();
                for (int i = 0; i < np; i++) ed_insert_n(&g_ed_pending[i], 1);
                ed_insert_n(s, 1);
                for (int i = np - 1; i >= 0; i--) ed_insert_n(&g_ed_pending[i], 1);
                g_ed_caret = g_ed_anchor = g_ed_caret - np;
                g_ed_n_pending = 0;
                ocg_composer_ed_changed(hwnd);
                return 1;
            }
        }
    }
    if (!ed_has_sel()) g_ed_caret = g_ed_anchor = ed_caret_for_typing();
    ocg_composer_ed_insert(s);
    ocg_composer_ed_changed(hwnd);
    return 1;
}

int ocg_composer_ed_key(ocg_window *hwnd, int vk) {
    /* Admin > Groups' Add people: the field's keys are the picker's, as in New
     * message. What it declines -- Enter with nothing to pick, Escape on an
     * empty query, Tab -- adds the chosen people or lets go. */
    if (ocg_composer_grp_pick_has_keys()) {
        if (!ocg_composer_tgt_key(hwnd, vk, ocg_ui_mod_down(OCG_KEY_CONTROL), ocg_ui_mod_down(OCG_KEY_SHIFT))) {
            if (vk == OCG_KEY_RETURN && !g_tgt_q.len) ocg_composer_grp_pick_commit();   /* not on a query that matched nobody */
            else if (vk == OCG_KEY_ESCAPE || vk == OCG_KEY_TAB) g_grp_pick_focus = 0;
        }
        ocg_ui_invalidate();
        return 1;
    }
    /* The members pane's Add people, the same way: Enter on an empty query
     * invites the chosen, Escape on one closes the picker, Tab lets go. */
    if (ocg_composer_chan_pick_live() && g_chan_pick_focus) {
        if (!ocg_composer_tgt_key(hwnd, vk, ocg_ui_mod_down(OCG_KEY_CONTROL), ocg_ui_mod_down(OCG_KEY_SHIFT))) {
            if (vk == OCG_KEY_RETURN && !g_tgt_q.len) ocg_composer_chan_pick_commit();
            else if (vk == OCG_KEY_ESCAPE) ocg_composer_mem_mode_set(OCG_MEM_NORMAL, 0);
            else if (vk == OCG_KEY_TAB) g_chan_pick_focus = 0;
        }
        ocg_ui_invalidate();
        return 1;
    }
    /* In the New Message pane the To: ocg_field owns the keys until you leave it
     * (REQ-229): Enter there accepts a name rather than sending half a message
     * to nobody. */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG && g_nm_to_focus) {
        if (ocg_composer_tgt_key(hwnd, vk, ocg_ui_mod_down(OCG_KEY_CONTROL), ocg_ui_mod_down(OCG_KEY_SHIFT))) { ocg_ui_invalidate(); return 1; }
        /* Tab, or Enter with nothing left to pick: on to the message itself.
         * Shift+Tab is the other direction and there is nothing before this
         * field, so it stays -- taking it as "next" made Shift+Tab move forward,
         * which is the one thing it cannot mean. */
        if (vk == OCG_KEY_TAB && ocg_ui_mod_down(OCG_KEY_SHIFT)) return 1;
        if (vk == OCG_KEY_TAB || vk == OCG_KEY_RETURN) {
            g_nm_to_focus = 0; ocg_composer_ed_focus(hwnd);
            ocg_ui_invalidate();
            return 1;
        }
        /* EVERY OTHER KEY STOPS HERE. The ocg_field that has the keys is the ocg_field
         * that gets them: letting the rest fall through to the composer meant
         * Ctrl+V pasted into a message you could not see, Ctrl+A and Delete wiped
         * it, and the arrows walked a caret that was not drawn -- all while the
         * ring and the characters were on the To: field. Escape is the one key
         * the shell may still have (closing the pane, below). */
        if (vk == OCG_KEY_ESCAPE) { ocg_composer_newmsg_close(hwnd); return 1; }
        return 1;
    }
    if (ocg_ui_view() == OCG_VIEW_NEWMSG && vk == OCG_KEY_ESCAPE) { ocg_composer_newmsg_close(hwnd); return 1; }
    /* Shift+Tab from the message goes back to the recipients: a ocg_field you can
     * only leave is a keyboard trap. */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG && !g_nm_to_focus && vk == OCG_KEY_TAB && ocg_ui_mod_down(OCG_KEY_SHIFT)) {
        g_nm_to_focus = 1; ocg_composer_tgt_rebuild();
        ocg_ui_invalidate();
        return 1;
    }
    if (!ocg_field_ed_focus()) return 0;
    /* Previewing: Enter sends what is shown, Esc goes back to editing it, and
     * nothing edits the hidden field -- not a key, not a paste. Enter and
     * Ctrl+Enter both send, whichever key the Enter preference makes the
     * sending one: there is no line to start here. */
    if (ocg_draw_preview() && ocg_ui_view() != OCG_VIEW_NEWMSG) {
        if (vk == OCG_KEY_RETURN && !ocg_ui_mod_down(OCG_KEY_SHIFT)) { ocg_composer_send(); ocg_ui_invalidate(); return 1; }
        if (vk == OCG_KEY_ESCAPE) { ocg_composer_preview_set(hwnd, 0); return 1; }
        if (vk == OCG_KEY_BACK || vk == OCG_KEY_DELETE || vk == OCG_KEY_RETURN) return 1;
        if (ocg_ui_mod_down(OCG_KEY_CONTROL) && (vk == 'V' || vk == 'X' || vk == 'Z' || vk == 'Y' ||
                                      vk == 'v' || vk == 'x' || vk == 'z' || vk == 'y')) return 1;
        return 0;
    }
    int ctrl = ocg_ui_mod_down(OCG_KEY_CONTROL);
    int shift = ocg_ui_mod_down(OCG_KEY_SHIFT);
    int moved = 0, changed = 0;

    switch (vk) {
    case OCG_KEY_LEFT:
        g_ed_caret = ctrl ? ed_canon(ed_word_left(g_ed_caret)) : ed_step(g_ed_caret, -1);
        moved = 1; break;
    case OCG_KEY_RIGHT:
        g_ed_caret = ctrl ? ed_canon(ed_word_right(g_ed_caret)) : ed_step(g_ed_caret, 1);
        moved = 1; break;
    case OCG_KEY_UP: case OCG_KEY_DOWN: {
        /* With the completion popover open, Up and Down choose among its rows
         * (wrapping), as Enter and Tab then take the chosen one. */
        if (g_n_ac > 0) {
            g_ac_sel = (g_ac_sel + (vk == OCG_KEY_DOWN ? 1 : g_n_ac - 1)) % g_n_ac;
            ocg_ui_invalidate();
            return 1;
        }
        /* Up with no modifier in an empty box opens your newest message for
         * editing, as its Edit does -- the habit of fixing what you just sent.
         * Empty means nothing at all waits here: no text, no composition, no
         * files, no edit already open. Otherwise Up moves the caret. */
        if (vk == OCG_KEY_UP && !ctrl && !shift && !ocg_ui_mod_down(OCG_KEY_ALT) && !g_edit_msg &&
            ocg_ui_view() != OCG_VIEW_NEWMSG && ocg_composer_ed_len() == 0 && !g_ed_comp_len && !ocg_composer_ftray_waiting()) {
            const oca_msg *em = ocg_ui_newest_editable(ocg_ui_model());
            if (em) { ocg_composer_begin_edit(em); ocg_ui_invalidate(); return 1; }
        }
        /* Vertical movement goes through the LAYOUT, not the buffer: with wrapping,
         * "the line above" is a question only the sdltext layout can answer. */
        st_layout *tl = ed_layout(g_ed_box.right - g_ed_box.left);
        if (!tl) break;
        st_rect cr = st_hit_pos(tl, ed_b(g_ed_caret), false);
        float wanty = cr.y + (vk == OCG_KEY_UP ? -cr.h / 2 : cr.h * 1.5f);
        bool trail = false, inside = false;
        size_t hb = st_hit_point(tl, cr.x, wanty, &inside, &trail);
        int was = g_ed_caret;
        g_ed_caret = ed_u16(hb) + (trail ? 1 : 0);
        if (g_ed_caret > g_ed_len) g_ed_caret = g_ed_len;
        g_ed_caret = ed_canon(g_ed_caret);
        /* A card's lines all lead to the place before it, so Down from there
         * would go nowhere: it crosses the card instead. */
        if (vk == OCG_KEY_DOWN && g_ed_caret <= was && was < g_ed_len && ed_is_tab(g_ed[was]))
            g_ed_caret = was + 1;
        moved = 1; break;
    }
    case OCG_KEY_HOME: g_ed_caret = 0; moved = 1; break;
    /* End canonicalises INTO a trailing delimiter, which is the rule doing its
     * job: it puts the caret where typing continues the emphasis the message
     * ends in, as it would in any rich editor. */
    case OCG_KEY_END:  g_ed_caret = ed_canon(g_ed_len); moved = 1; break;
    case OCG_KEY_BACK:
        ocg_composer_ed_intent_clear();
        if (ed_has_sel()) { ocg_composer_ed_begin_edit(); ed_delete_range(ed_sel_lo(), ed_sel_hi()); }
        else if (g_ed_caret > 0) {
            ocg_composer_ed_begin_edit();
            /* The caret is canonical, so the character before it is a visible
             * one by construction — there is no invisible marker to step over
             * first, and no press that deletes nothing. */
            if (ctrl) ed_delete_range(ed_word_left(g_ed_caret), g_ed_caret);
            else      ed_delete_char_at(g_ed_caret - 1);
        }
        changed = 1; break;
    case OCG_KEY_DELETE:
        ocg_composer_ed_intent_clear();
        if (ed_has_sel()) { ocg_composer_ed_begin_edit(); ed_delete_range(ed_sel_lo(), ed_sel_hi()); }
        else if (g_ed_caret < g_ed_len) {
            ocg_composer_ed_begin_edit();
            if (ctrl) ed_delete_range(g_ed_caret, ed_word_right(g_ed_caret));
            else {
                /* Forward is the asymmetric one: the caret sits at the LEFT of
                 * its equivalent positions, so an invisible run can lie between
                 * it and the character the user is looking at. */
                int q = g_ed_caret;
                while (q < g_ed_len && ed_char_hidden(q)) q++;
                ed_delete_char_at(q);
            }
        }
        changed = 1; break;
    case OCG_KEY_RETURN:
        /* The completion popover claims Enter first — that is what makes Tab and
         * Enter interchangeable for accepting one. */
        if (g_n_ac > 0) { ocg_composer_ac_accept(); changed = 1; break; }
        /* Shift+Enter is always a new line and Ctrl+Enter always sends; plain
         * Enter does what the Messages preference says (g_pref_enter_newline).
         * Editing a sent message saves the way a new one sends: ocg_composer_send
         * is both. */
        if (shift || (!ctrl && g_pref_enter_newline)) { ed_newline(); changed = 1; break; }
        /* In the New message pane the message goes where the pane says it goes.
         * ocg_composer_send() posts to sel -- the channel that was open before --
         * so Enter used to file a private message into the last room you read. */
        if (ocg_ui_view() == OCG_VIEW_NEWMSG) { ocg_composer_newmsg_send_at(hwnd, 0); return 1; }
        ocg_composer_send();
        return 1;
    case OCG_KEY_TAB:
        if (g_n_ac > 0) { ocg_composer_ac_accept(); changed = 1; break; }
        return 1;                            /* never a literal tab in a message */
    case OCG_KEY_ESCAPE:
        if (g_n_ac > 0) { ocg_composer_ac_close(); ocg_ui_invalidate(); return 1; }
        if (g_edit_msg) { composer_cancel_edit(); return 1; }
        return 0;                            /* let the shell close what is open */
    case 'A': if (ctrl) { ocg_composer_ed_select_all(); ocg_ui_invalidate(); return 1; } return 0;
    /* Formatting. Slack's bindings, because they are the ones in the
     * fingers of anyone arriving here — and the Ctrl+Shift pairs sit on top of
     * cut and copy exactly as they do there. */
    case 'B': if (ctrl && !shift) { ocg_composer_ed_format(OCG_FMT_BOLD);   changed = 1; break; } return 0;
    case 'I': if (ctrl && !shift) { ocg_composer_ed_format(OCG_FMT_ITALIC); changed = 1; break; } return 0;
    case '7': if (ctrl && shift)  { ocg_composer_ed_format(OCG_FMT_ORDERED); changed = 1; break; } return 0;
    case '8': if (ctrl && shift)  { ocg_composer_ed_format(OCG_FMT_BULLET);  changed = 1; break; } return 0;
    case '9': if (ctrl && shift)  { ocg_composer_ed_format(OCG_FMT_QUOTE);   changed = 1; break; } return 0;
    case 'C': if (ctrl && shift) { ocg_composer_ed_format(OCG_FMT_CODE); changed = 1; break; }
              if (ctrl) { ed_clip_copy(hwnd); return 1; } return 0;
    case 'X': if (ctrl && shift) { ocg_composer_ed_format(OCG_FMT_STRIKE); changed = 1; break; }
              if (ctrl) { ed_clip_copy(hwnd);
                          if (ed_has_sel()) { ocg_composer_ed_begin_edit(); ed_delete_range(ed_sel_lo(), ed_sel_hi()); }
                          changed = 1; break; } return 0;
    case 'V': if (ctrl) { ed_clip_paste(hwnd); changed = 1; break; } return 0;
    case 'Z': if (ctrl) {
                  /* An empty box with nothing to undo: take back your newest
                   * message, as its Delete does, with Undo. Anything here --
                   * text, its history, a composition, files, an edit -- and
                   * Ctrl+Z undoes typing as ever. */
                  if (!shift && ocg_composer_ed_len() == 0 && g_ed_n_undo == 0 && !g_ed_comp_len && !g_edit_msg &&
                      !ocg_composer_ftray_waiting() && ocg_ui_view() != OCG_VIEW_NEWMSG) {
                      ocg_ui_command(hwnd, OCG_CMD_UNSEND_LAST);
                      return 1;
                  }
                  if (shift) ed_redo(); else ed_undo(); changed = 1; break; } return 0;
    case 'Y': if (ctrl) { ed_redo(); changed = 1; break; } return 0;
    default:
        /* Everything else — including the app's chords, which on_event has
         * already offered to ocg_shortcuts_accel_dispatch — is not ours. */
        return 0;
    }

    if (moved) {
        ocg_composer_ed_intent_clear();               /* the intent described the OLD caret */
        if (!shift) g_ed_anchor = g_ed_caret;
        ocg_composer_ed_invalidate_layout();          /* the composition splice moves with the caret */
        g_ed_blink = ocg_ui_now_ms();
        ocg_composer_ac_rebuild();
        ocg_ui_invalidate();
    }
    if (changed) ocg_composer_ed_changed(hwnd);
    return 1;
}

/* Click and drag. `x`/`y` are client DIPs, as every other hit test here uses. */
static int ed_hit(float x, float y) {
    st_layout *tl = ed_layout(g_ed_box.right - g_ed_box.left);
    if (!tl) return 0;
    bool trail = false, inside = false;
    size_t hb = st_hit_point(tl, x - g_ed_box.left,
                             y - g_ed_box.top + g_ed_scroll, &inside, &trail);
    int pos = ed_u16(hb) + (trail ? 1 : 0);
    /* The composition string is spliced into the layout but is not in the buffer,
     * so a hit past it has to come back by its length. */
    if (g_ed_comp_len && pos > g_ed_caret)
        pos = pos - g_ed_comp_len < g_ed_caret ? g_ed_caret : pos - g_ed_comp_len;
    return pos < 0 ? 0 : (pos > g_ed_len ? g_ed_len : pos);
}

int ocg_composer_ed_tab_index(ocg_wch ch) {
    for (int i = 0; i < g_ed_len; i++) if (g_ed[i] == ch) return i;
    return -1;
}

int ocg_composer_ed_card_remove(ocg_window *hwnd, ocg_wch ch) {
    int i = ocg_composer_ed_tab_index(ch);
    if (i < 0) return 0;
    int a = i, b = i + 1;
    if (b < g_ed_len && g_ed[b] == u'\n') b++;
    else if (a > 0 && g_ed[a - 1] == u'\n') a--;
    ocg_composer_ed_intent_clear();
    ocg_composer_ed_begin_edit();
    ed_delete_range(a, b);
    ocg_composer_ed_changed(hwnd);
    return 1;
}

/* A press on a card: its Edit, its Remove, or the card itself, which selects
 * it -- one character, so Delete, Ctrl+X and typing over it all take it. */
static int ed_card_press(ocg_window *hwnd, float x, float y, int dbl) {
    for (int i = 0; i < g_n_ed_chit; i++) {
        const ocg_ed_cardhit *h = &g_ed_chit[i];
        if (!ocg_draw_in_rect(h->vis, x, y)) continue;
        ocg_composer_ed_focus(hwnd);
        g_nm_to_focus = 0;
        ocg_composer_ed_intent_clear();
        if (dbl || ocg_draw_in_rect(h->edit, x, y)) { ocg_composer_te_open(hwnd, h->ch); ocg_ui_invalidate(); return 1; }
        if (ocg_draw_in_rect(h->rm, x, y)) { ocg_composer_ed_card_remove(hwnd, h->ch); return 1; }
        g_ed_anchor = h->at; g_ed_caret = h->at + 1;
        ocg_ui_invalidate();
        return 1;
    }
    return 0;
}

int ocg_composer_ed_mouse_down(ocg_window *hwnd, float x, float y) {
    if (!ocg_draw_in_rect(g_ed_box, x, y)) return 0;
    /* Previewing, a click in the box is not a caret placed in hidden text. */
    if (ocg_draw_preview() && ocg_ui_view() != OCG_VIEW_NEWMSG) { ocg_composer_ed_focus(hwnd); return 1; }
    if (ed_card_press(hwnd, x, y, 0)) return 1;
    ocg_composer_ed_focus(hwnd);
    /* A click in the body is the whole answer to which ocg_field has the keys. The
     * New message pane's own click handler says so too, but it never runs: this
     * is called first (on_lbutton_down) and consumes the click, which left the
     * caret in the body while every character went on to the To: query. */
    g_nm_to_focus = 0;
    ocg_composer_ed_intent_clear();
    g_ed_caret = g_ed_anchor = ed_canon(ed_hit(x, y));
    g_ed_dragging = 1;
    SDL_CaptureMouse(true);
    ocg_ui_invalidate();
    return 1;
}

void ocg_composer_ed_mouse_move(ocg_window *hwnd, float x, float y) {
    (void)hwnd;
    if (!g_ed_dragging) return;
    g_ed_caret = ed_canon(ed_hit(x, y));
    ocg_ui_invalidate();
}

void ocg_composer_ed_mouse_up(void) {
    if (!g_ed_dragging) return;
    g_ed_dragging = 0;
    SDL_CaptureMouse(false);
}

int ocg_composer_ed_select_word(ocg_window *hwnd, float x, float y) {
    int a, b;
    if (!ocg_draw_in_rect(g_ed_box, x, y)) return 0;
    if (ed_card_press(hwnd, x, y, 1)) return 1;       /* a double-click on a card is its Edit */
    ocg_composer_ed_focus(hwnd);
    ocg_msgtext_word_bounds(g_ed, g_ed_len, ed_hit(x, y), &a, &b);
    g_ed_anchor = a; g_ed_caret = b;
    return 1;
}

/* ---- IME ------------------------------------------------------------------
 * The composition string is drawn inline (underlined) and the candidate window is
 * pinned to the caret. Handled here rather than left to DefWindowProc because a
 * self-drawn ocg_field has no HIMC-owning control to place it for us. */
static void ed_ime_place(ocg_window *hwnd) {
    (void)hwnd;
    ocg_rectf cr;
    if (ed_caret_rect(g_ed_box, &cr)) ed_caret_sync(cr);
}

int ocg_composer_ed_ime(ocg_window *hwnd, const char *comp) {
    if (!ocg_composer_ed_focused()) return 0;
    g_ed_comp_len = comp ? ocg_ui_to_w(comp, g_ed_comp, (int)(sizeof g_ed_comp / sizeof g_ed_comp[0])) : 0;
    g_ed_comp[g_ed_comp_len] = 0;
    ocg_composer_ed_invalidate_layout();
    ed_ime_place(hwnd);
    ocg_composer_ed_changed(hwnd);
    ocg_ui_invalidate();
    return 1;
}

void ocg_composer_ed_draw(ocg_gfx *rt, ocg_rectf box) {
    g_ed_box = box;
    st_layout *tl = ed_layout(box.right - box.left);
    if (!tl) return;

    /* An empty ocg_field shows the cue, drawn in the scene like the text. */
    if (!g_ed_len && !g_ed_comp_len) {
        char cue[160];
        ocg_composer_cue(ocg_ui_model(), cue, sizeof cue);
        /* On the INPUT fill, which FAINT does not clear in dark (2.73:1). The
         * cue is the app's standing invitation to type and was the faintest
         * thing in the window. */
        /* ONE LINE, measured, and ellipsized rather than wrapped. It was drawn
         * with the WRAPPING body format into a rect a fixed 20 DIP tall: past
         * about 150% the line box is taller than that, so the whole cue was cut
         * away and the composer sat empty with no invitation in it at all, at
         * 240 DPI. ui does not wrap, so a
         * long channel name ends in an ellipsis instead of wrapping into a
         * second line there is no room for, and the rect is the line box, which
         * is what the glyphs actually need. */
        float cue_h = ocg_draw_ui()->line_h > 4.0f ? ocg_draw_ui()->line_h : 20.0f;
        if (cue[0]) ocg_draw_text(rt, cue, ocg_draw_ui(), ocg_draw_rf(box.left, box.top, box.right, box.top + cue_h),
                              OCG_INK_ON(OCG_TH_FAINT, OCG_TH_INPUT));
    }

    ocg_gfx_clip_push(rt, ocg_draw_gr(box));
    float ox = box.left, oy = box.top - g_ed_scroll;

    /* Selection under the text, as every editor draws it. */
    if (ed_has_sel()) {
        st_rect hm[64];
        int got = st_hit_range(tl, ed_b(ed_sel_lo()),
                               ed_b(ed_sel_hi()) - ed_b(ed_sel_lo()), hm, 64);
        if (got > 64) got = 64;
        for (int i = 0; i < got; i++)
            ocg_draw_fill(rt, ocg_draw_rf(ox + hm[i].x, oy + hm[i].y, ox + hm[i].x + hm[i].w,
                        oy + hm[i].y + hm[i].h), OCG_COL_SELECT);
    }

    /* The text: the layout's raster, rebuilt only when the layout was. */
    if (g_ed_len || g_ed_comp_len) {
        if (!g_ed_tex) {
            st_draw(ocg_draw_st(), tl, 0, 0, OCG_COL_TEXT, 1.0f);
            g_ed_tex = ocg_draw_cap_tex(); ocg_draw_cap_tex_set(NULL);
            g_ed_tex_w = ocg_draw_cap_w(); g_ed_tex_h = ocg_draw_cap_h();
        }
        if (g_ed_tex) {
            float sc = ocg_gfx_scale(rt);
            ocg_gfx_rect dst = { ox, oy, g_ed_tex_w / sc, g_ed_tex_h / sc };
            ocg_gfx_tex_draw(rt, g_ed_tex, dst, 0.0f, 1.0f);
        }
    }

    /* The tables, each over the lines its character keeps empty: the bottom
     * of the line its box is on is the bottom of the card (ed_layout). */
    g_n_ed_chit = 0;
    if (g_ed_ncard) {
        static st_line lm[512];
        int nl = st_layout_lines(tl, lm, 512);
        if (nl > 512) nl = 512;
        float lh = ocg_composer_ed_line_h();
        for (int k = 0; k < g_ed_ncard && nl > 0; k++) {
            const ed_card *c = &g_ed_card[k];
            int L = nl - 1;
            for (int j = 0; j < nl; j++)
                if (c->xb >= lm[j].off && c->xb < lm[j].off + lm[j].len) { L = j; break; }
            float bot = oy + lm[L].y + lm[L].height, top = bot - (float)c->lines * lh;
            if (bot < box.top || top > box.bottom) continue;
            int sel = ed_has_sel() && ed_sel_lo() <= c->at && ed_sel_hi() > c->at;
            int beside = !ed_has_sel() && ocg_composer_ed_focused() && (g_ed_caret == c->at || g_ed_caret == c->at + 1);
            card_draw(rt, c, ocg_draw_rf(ox + CARD_INX, top + CARD_INSET, ox + CARD_INX + c->w, bot - CARD_INSET), box, sel, beside);
        }
    }

    /* Unknown words: a dotted red line under each, once the caret has left it.
     * Each is a control a screen reader can find, named for the word. */
    for (int k = 0, shown = 0; k < g_n_spm && !g_ed_comp_len; k++) {
        size_t cb = ed_b(g_ed_caret);
        if (ocg_composer_ed_focused() && !ed_has_sel() && cb >= g_spm[k].at && cb <= g_spm[k].at + g_spm[k].len) continue;
        st_rect hm[4];
        int got = st_hit_range(tl, g_spm[k].at, g_spm[k].len, hm, 4);
        if (got > 4) got = 4;
        for (int i = 0; i < got; i++) {
            float y = oy + hm[i].y + hm[i].h - 2.0f;
            for (float x = ox + hm[i].x; x < ox + hm[i].x + hm[i].w - 1.0f; x += 3.5f)
                ocg_draw_fill(rt, ocg_draw_rf(x, y - 0.5f, x + 2.0f, y + 1.5f), OCG_COL_DANGER);
            if (i == 0) {
                char aid[32];
                snprintf(aid, sizeof aid, "composer.spell.%d", shown++);
                ocg_draw_control(aid, g_spm[k].word, ocg_draw_rf(ox + hm[i].x, oy + hm[i].y, ox + hm[i].x + hm[i].w, oy + hm[i].y + hm[i].h));
            }
        }
    }

    /* The composition string is underlined, the convention every IME user reads
     * as "not committed yet". */
    if (g_ed_comp_len) {
        st_rect hm[16];
        int got = st_hit_range(tl, ed_b(g_ed_caret),
                               ed_b(g_ed_caret + g_ed_comp_len) - ed_b(g_ed_caret),
                               hm, 16);
        if (got > 16) got = 16;
        for (int i = 0; i < got; i++)
            ocg_draw_fill(rt, ocg_draw_rf(ox + hm[i].x, oy + hm[i].y + hm[i].h - 1.5f,
                        ox + hm[i].x + hm[i].w, oy + hm[i].y + hm[i].h),
                 OCG_COL_ACCENT);
    }

    /* The caret: 530ms phases, and it does not blink while typing (ocg_composer_ed_changed
     * resets the phase) because a caret that vanishes mid-keystroke reads as lag.
     * With motion reduced it does not blink at all: lit while the box has focus. */
    if (ocg_composer_ed_focused()) {
        ocg_rectf cr;
        if (ed_caret_rect(box, &cr) &&
            ocg_motion_caret_lit(ocg_ui_now_ms(), g_ed_blink, ocg_ui_motion_reduced())) {
            ocg_draw_fill(rt, cr, OCG_COL_TEXT);
        }
    }
    ocg_gfx_clip_pop(rt);

    /* Keep the caret in view when the text is taller than the box.
     *
     * Only when the caret FITS. `cr` already carries `-g_ed_scroll`, so this is
     * a feedback loop, and a caret taller than its view has no offset that puts
     * both of its edges inside: the two branches then alternate forever and the
     * line visibly oscillates. The geometry above makes that
     * impossible now — the box is a real line tall — and this is the guard that
     * keeps it impossible if some future size makes them disagree again. */
    ocg_rectf cr;
    if (ed_caret_rect(box, &cr)) {
        if ((cr.bottom - cr.top) <= (box.bottom - box.top) + 0.5f) {
            if (cr.bottom > box.bottom) g_ed_scroll += cr.bottom - box.bottom;
            else if (cr.top < box.top)  g_ed_scroll -= box.top - cr.top;
            if (g_ed_scroll < 0) g_ed_scroll = 0;
        }
        /* The SYSTEM caret (REQ-269 / ARCH-99). Screen readers and magnifiers
         * follow the caret Windows knows about, not the one we paint — and this
         * ocg_field paints its own, so assistive technology could not follow typing
         * at all. Synced here because this is the one place guaranteed to run
         * whenever the caret has moved and the ocg_field is on screen.
         *
         * It is deliberately never shown: `ShowCaret` is not called, so Windows
         * tracks a 1px caret that is not drawn and the app's own caret stays the
         * visible one (blink phase, colour and thickness all stay ours).
         *
         * OUTSIDE the guard above: the scroll may decline to move, but a screen
         * reader must still be told where the caret is. */
        ed_caret_sync(cr);
    }
}

/* The caret, and the start of the token it sits in, as UTF-16 indices. */
static int ac_token_range(ocg_wch *buf, int cap, int *tok_start) {
    if (ed_has_sel()) return -1;                 /* a live selection: not completing */
    int len = ocg_composer_ed_len();
    if (len <= 0 || len >= cap) return -1;
    ocg_composer_ed_get(buf, cap);
    int caret = ocg_composer_ed_caret_pos();
    if (caret > len) caret = len;
    int ts = 0;
    for (int i = caret - 1; i >= 0; i--)
        if (buf[i] == u' ' || buf[i] == u'\t' || buf[i] == u'\n' || buf[i] == u'\r' || ed_is_tab(buf[i])) { ts = i + 1; break; }
    *tok_start = ts;
    return caret;
}

void ocg_composer_ac_close(void) { g_n_ac = 0; g_ac_sel = 0; }

void ocg_composer_ac_rebuild(void) {
    const oca_model *m = ocg_ui_model();
    ocg_wch buf[4096]; int ts = 0;
    int caret = m ? ac_token_range(buf, 4096, &ts) : -1;
    if (caret < 0 || caret == ts) { ocg_composer_ac_close(); return; }

    /* Only the text up to the caret is a completion context — what follows is
     * already-typed content the user moved back past. */
    buf[caret] = 0;
    char u8[4096];
    if (ocg_ui_to_u8(buf, u8, sizeof u8) <= 0) { ocg_composer_ac_close(); return; }

    /* A `/` that begins the text: the apps' commands here, asked for once. */
    if (u8[0] == '/') {
        static uint64_t asked;
        uint64_t ch = m->thread_open ? m->thread_channel : ocg_ui_sel();
        if (ch && ch != asked && !(m->app_cmds_have && m->app_cmds_channel == ch)) {
            asked = ch;
            oca_client_app_commands(ocg_ui_client(), ch);
        }
    }
    g_n_ac = (int)oca_complete(m, u8, g_ac, OCG_AC_MAX, NULL, &g_ac_kind);
    if (g_ac_sel >= g_n_ac) g_ac_sel = 0;
}

void ocg_composer_ac_accept(void) {
    ocg_crash_crumb("ac_accept sel=%d n=%d", g_ac_sel, g_n_ac);
    if (g_n_ac <= 0) return;
    ocg_wch buf[4096]; int ts = 0;
    int caret = ac_token_range(buf, 4096, &ts);
    if (caret < 0) { ocg_composer_ac_close(); return; }

    ocg_wch repl[128];
    int n = ocg_ui_to_w(g_ac[g_ac_sel].repl, repl, 127);   /* the units, without the NUL */
    if (n <= 0) { ocg_composer_ac_close(); return; }
    repl[n] = u' '; repl[n + 1] = 0;             /* after the last unit: the space, then the NUL */

    ed_replace_range(ts, caret, repl);
    ocg_composer_ac_close();
}

void ocg_composer_send(void) {
    ocg_crash_crumb("composer_send ch=%llu", (unsigned long long)ocg_ui_sel());
    /* Not the New message pane's send. That pane addresses its own recipients
     * (newmsg_send); reaching this from there -- through a stale button rect, an
     * accessibility action or a key -- posted the message to whatever channel was
     * last open. One send per pane, and this is the conversation's. */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG) { ocg_composer_newmsg_send_at(ocg_bars_main(), 0); return; }
    if (!ocg_ui_client() || !ocg_ui_sel()) return;
    /* Offline: the message waits in the box, said there, rather than going into a
     * queue that a dropped connection could lose. */
    {
        const oca_model *om = ocg_ui_model();
        if (om && !om->authed) {
            ocg_composer_hint("You are offline. Your message stays here; send it once you are back.", 0);
            return;
        }
    }
    /* Refuse locally in an archived channel so the text is not lost to a server
     * rejection you have to read in a toast (REQ-035). The daemon refuses it
     * too — this is the courteous half, not the enforcing one. */
    {
        const oca_model *m = ocg_ui_model();
        const oca_channel *c = m ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
        if (c && c->archived) {
            ocg_composer_hint("This channel is archived, so it is read-only.", 1);
            return;
        }
        /* A search channel shows what its search matches: it takes no message. */
        if (c && c->kind == OCW_CHANNEL_KIND_SEARCH) {
            ocg_composer_hint("This channel shows what its search finds, so it takes no messages.", 1);
            return;
        }
        /* Kept to its managers and admins: said, not sent to be refused. */
        if (c && c->kind == OCW_CHANNEL_KIND && !oca_model_may_post(m, c->channel_id)) {
            ocg_composer_hint("Only this channel's managers and admins can post here.", 1);
            return;
        }
        /* The workspace's own DM (its welcome): nobody reads a reply. */
        if (c && c->kind == OCW_CHANNEL_KIND_DM && oca_model_is_workspace_sender(m, c->peer_id)) {
            ocg_composer_hint("Messages from the workspace take no replies.", 1);
            return;
        }
        /* An encrypted DM takes text only while its session is open here; the
         * text stays in the box otherwise (PRIVATE-DM.md). */
        if (c && c->e2e) {
            const oca_pdm_view *v = oca_model_pdm((oca_model *)m, c->channel_id);
            if (!v || v->state != OCA_PDM_EV_OPEN) {
                ocg_composer_hint(!v ? "This encrypted conversation is not on this device."
                              : v->state == OCA_PDM_EV_KEY_CHANGED ? "Compare the safety words and trust the new key first."
                              : v->state == OCA_PDM_EV_ENDED ? "This encrypted conversation has ended."
                              : "Waiting for the other device.", 1);
                return;
            }
        }
    }
    /* Files waiting in the tray go with the text, as one message; the text may
     * then be empty. An edit changes text only, so the tray waits it out. */
    int files = !g_edit_msg && ocg_composer_ftray_waiting();
    int wn = ocg_composer_ed_len();
    if (wn <= 0 && !files) return;
    /* Each table its Markdown (MARKDOWN.md §6). The ocg_field holds at most OCG_ED_MAX
     * units, but a table's Markdown can be far longer than its one character,
     * so the body is measured against the daemon's limit here, where the text
     * is still in the box to be shortened. */
    char *b = ocg_composer_ed_md_all();
    if (ocg_composer_ed_refuse_open_spoiler(b)) { free(b); return; }
    /* What is left of the typed emoticons -- the last one, with no space after
     * it -- is converted as it goes. */
    if (b) {
        size_t bl = strlen(b), cap = bl * 2 + 16;
        char *c = malloc(cap);
        if (c && oca_emoticon_send(g_pref_emoticons, b, bl, c, cap) > 0) { free(b); b = c; } else free(c);
    }
    if (b && strlen(b) > OCW_MAX_BODY_SIZE) {
        free(b);
        ocg_composer_hint("This message is too long to send. Make a table smaller, or split it in two.", 1);
        return;
    }
    /* An encrypted DM's message is at most OCA_PDM_MAX_TEXT bytes (PRIVATE-DM.md).
     * Past it the seal refused it after the box was emptied, and the words went
     * with a sentence about the conversation not being open. Said here, while
     * they are still in the box. */
    {
        const oca_model *em = ocg_ui_model();
        uint64_t ecid = em && em->thread_open ? em->thread_channel : ocg_ui_sel();
        const oca_channel *ec = em && ecid ? oca_model_channel((oca_model *)em, ecid) : NULL;
        if (b && ec && ec->e2e && strlen(b) > OCA_PDM_MAX_TEXT) {
            free(b);
            ocg_composer_hint("This message is too long for an encrypted conversation (16,384 bytes at most). Split it in two.", 1);
            return;
        }
    }
    /* A broadcast mention under the workspace's rule (REQ-221), checked as
     * every send path checks it (ocg_composer_bc_gate). An edit notifies nobody, so not. */
    if (b && !g_edit_msg) {
        const oca_model *bm = ocg_ui_model();
        uint64_t bcid = bm && bm->thread_open ? bm->thread_channel : ocg_ui_sel();
        if (!ocg_composer_bc_gate(OCG_BCS_COMPOSER, bcid, 0, b)) { free(b); return; }
    }
    if (b) {
        /* Drop a trailing newline; skip empty/whitespace. */
        int nonspace = 0;
        for (char *p = b; *p; p++) if (*p != '\r' && *p != '\n' && *p != ' ' && *p != '\t') { nonspace = 1; break; }
        if (files) {
            if (!ocg_composer_ftray_post(nonspace ? b : "")) { free(b); return; }
            ocg_history_scroll_set(0);
        } else if (nonspace) {
            const oca_model *mm = ocg_ui_model();
            uint64_t cch = mm && mm->thread_open ? mm->thread_channel : ocg_ui_sel();
            if (!g_edit_msg && oca_model_command_match(mm, cch, b))     /* an app's command (APPS.md §6) */
                oca_client_app_command(ocg_ui_client(), cch, mm && mm->thread_open ? mm->thread_parent : 0, b);
            else if (g_edit_msg)
                oca_client_edit(ocg_ui_client(), ocg_ui_sel(), g_edit_msg, b);
            else if (mm && mm->thread_open)
                oca_client_reply(ocg_ui_client(), mm->thread_channel, mm->thread_parent, b, g_also_chan);
            else
                oca_client_send(ocg_ui_client(), ocg_ui_sel(), b);
            ocg_history_scroll_set(0);
        }
        free(b);
    }
    g_edit_msg = 0;
    g_also_chan = 0;                     /* per send (REQ-062) */
    ocg_composer_ac_close();
    /* Your own message ends the unread run; leaving the divider above it would
     * claim there is still something new to read. */
    ocg_msgtext_unread_from_set(0); g_unread_count = 0;
    ocg_msgtext_unread_hold_set(0);      /* and writing in it is reading it */
    /* It is sent, so it is not a draft any more. The daemon clears the row in
     * the send's own transaction (REQ-223); this keeps our own model in step
     * without waiting to be told, since we are not told — a draft is never
     * echoed to the connection that wrote it. */
    ocg_composer_sent_clear();
}

void ocg_composer_sent_clear(void) {
    const oca_model *sm2 = ocg_ui_model();
    if (sm2) oca_model_draft_local((oca_model *)sm2, ocg_ui_sel(), 0, "");
    g_draft_sent_cid = ocg_ui_sel(); g_draft_sent[0] = 0; g_draft_dirty = 0;
    ocg_composer_ed_clear();
    ocg_draw_preview_set(0);                         /* sent: back to an empty field */
}

void ocg_composer_preview_set(ocg_window *hwnd, int on) {
    ocg_draw_preview_set(on ? 1 : 0);
    ocg_composer_preview_ch = ocg_ui_sel();
    ocg_composer_ac_close();
    ocg_composer_ed_focus(hwnd);
    ocg_ui_invalidate();
}

void ocg_composer_begin_edit(const oca_msg *msg) {
    if (!msg || msg->deleted) return;
    g_edit_msg = msg->message_id;
    /* Each table back as a card (MARKDOWN.md §6); the whole body, up to the
     * field's own limit. */
    ocg_composer_ed_set_md(msg->body ? msg->body : "");               /* caret lands at the end */
    ocg_composer_ed_focus(ocg_bars_main());
}

static void composer_cancel_edit(void) {
    g_edit_msg = 0;
    ocg_composer_ed_clear();
}

void ocg_composer_cue(const oca_model *m, char *out, size_t cap) {
    /* In the New Message pane the ocg_field is not addressed to anything yet, so the
     * conversation cue below would name whichever channel happens to be
     * selected behind it — an answer to a question nobody asked (REQ-229). */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG) { snprintf(out, cap, "Start a new message"); return; }
    const oca_channel *c = (m && ocg_ui_sel()) ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    if (g_edit_msg)            snprintf(out, cap, "Edit this message. Esc to cancel");
    /* Say why, not just that it is disabled (REQ-035). */
    else if (c && c->archived) snprintf(out, cap, "#%s is archived, read-only",
                                        c->name ? c->name : "this channel");
    else if (c && c->kind == OCW_CHANNEL_KIND_SEARCH)
                               snprintf(out, cap, "Shows what \u201c%s\u201d finds, read-only", c->sc_query);
    else if (c && c->kind == OCW_CHANNEL_KIND && !oca_model_may_post(m, c->channel_id))
        snprintf(out, cap, "Only this channel's managers and admins can post here.");
    else if (m && m->thread_open) snprintf(out, cap, "Reply");
    else if (!c)               snprintf(out, cap, "Message");
    else if (c->kind == OCW_CHANNEL_KIND_DM) {
        const char *pn = oca_model_user_name(m, c->peer_id);
        snprintf(out, cap, "Message %s", (pn && pn[0]) ? pn : "them");
    } else
        snprintf(out, cap, "Message #%s", c->name ? c->name : "channel");
}

int ocg_composer_remeasure(void) {
    float want = COMPOSER_H;
    {
        /* From OUR layout now: the wrapped line count of the text at the width the
         * ocg_field is actually drawn at. EM_GETLINECOUNT answered the same question for
         * the RichEdit; this answers it for the same reason — a long paragraph has to
         * grow the box, which is the case a fixed height got worst. */
        float w = g_ed_box.right - g_ed_box.left;
        if (w < 40) w = 400;                     /* before the first layout pass */
        int lines = ocg_composer_ed_lines(w);
        if (lines < 1) lines = 1;
        /* A table's card is held whole, with a line of text either side of it
         * in view (MARKDOWN.md §6); past that the ocg_field scrolls as it does. */
        int cap = COMPOSER_MAX_LINES, kc = ed_card_max_lines();
        if (kc && kc + 2 > cap) cap = kc + 2;
        if (lines > cap) lines = cap;
        float th = (float)lines * ocg_composer_ed_line_h();
        float lh = ocg_composer_ed_line_h();
        want = composer_chrome() + (th > lh ? th : lh);
    }
    if (want == ocg_emoji_composer_h()) return 0;
    ocg_emoji_composer_h_set(want);
    return 1;
}

int ocg_composer_refit(ocg_window *hwnd) {
    int moved = 0;
    for (int i = 0; i < 2 && ocg_composer_remeasure(); i++) { ocg_composer_layout_composer(hwnd); moved = 1; }
    return moved;
}

/* The conversation composer's buttons are assigned by ocg_composer_draw_composer and by
 * nothing else, so in any view that does not draw it they keep the rects they had
 * in the last conversation -- live, invisible, and over empty background. One of
 * them is Send, which posts to sel: in the New message pane a click on blank
 * space filed the message you were addressing into the channel you had left. */
static void composer_btns_clear(void) {
    g_send_btn = g_sched_btn = g_attach_btn = g_video_btn = g_audio_btn = ocg_draw_rf(0, 0, 0, 0);
    g_emoji_btn = g_at_btn = ocg_draw_rf(0, 0, 0, 0);
    g_mic_btn = g_freetalk_btn = ocg_draw_rf(0, 0, 0, 0);
}

void ocg_composer_layout_composer(ocg_window *hwnd) {
    ocg_ui_layout_find(hwnd);
    /* The composer is drawn, not moved: this computes the TEXT ocg_irect that
     * ocg_composer_ed_draw paints into and ed_hit tests against. There is no child window to
     * show or hide any more — which also means no bare control punched through an
     * overlay, the class of bug that produced three defects in a row. Focus
     * is still dropped when the ocg_field is not typeable, or keys would go to a ocg_field
     * nobody can see. */
    /* The New Message pane BORROWS this ocg_field (REQ-229) and places it itself, so
     * the conversation rule below must not take it away: without this, every
     * relayout dropped focus and the keys went nowhere — the pane looked
     * focused and swallowed what you typed. */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG && !ocg_ui_window_is_covered()) { composer_btns_clear(); return; }
    if (!ocg_ui_main_is_conversation() || ocg_ui_window_is_covered()) {
        g_ed_box = ocg_draw_rf(0, 0, 0, 0);
        for (int i = 0; i < OCG_FMT_COUNT; i++) g_fmt_btn[i] = ocg_draw_rf(0, 0, 0, 0);
        g_fmt_hover = -1;
        composer_btns_clear();
        ocg_field_ed_focus_set(0);
        return;
    }
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    rc.right = (int32_t)OCG_DIPF(rc.right); rc.bottom = (int32_t)OCG_DIPF(rc.bottom);
    float members = ocg_ui_members_w((float)rc.right);
    float main_x = OCG_RAIL_W + OCG_SIDEBAR_W;
    /* In a call, the conversation's panel on the right holds the composer. */
    if (ocg_ui_view() == OCG_VIEW_CALL) { main_x = ocg_ui_call_chat_left((float)rc.right) + 1; members = 0; }
    /* Inside the composer box, between the attach (+) and send buttons. */
    float bx0 = main_x + 20, bx1 = (rc.right - members) - 20;
    if (ocg_ui_view() != OCG_VIEW_CALL) bx1 = ocg_split_left(main_x, rc.right - members) - 20;   /* beside a split */
    /* The SAME call ocg_composer_draw_composer makes, so the rect ed_hit tests against is the
     * rect ocg_composer_ed_draw paints into — not a second derivation that has to be kept in
     * step by hand. See ocg_composer_geom(). */
    ocg_rectf field;
    ocg_composer_geom(bx0, bx1, (float)rc.bottom, NULL, &field, NULL);
    /* Never hand back an inverted rect. ocg_ui_members_w() should have prevented it, but
     * `right < left` is the one shape every consumer of this box gets wrong
     * silently: ed_hit matches nothing and ocg_composer_ed_draw clips to nothing — so the
     * failure arrives as "the message box is gone" with no clue why. Collapse to empty
     * instead, which every consumer already handles because it is what a
     * non-conversation view returns. */
    if (field.right <= field.left) {
        g_ed_box = ocg_draw_rf(0, 0, 0, 0);
        for (int i = 0; i < OCG_FMT_COUNT; i++) g_fmt_btn[i] = ocg_draw_rf(0, 0, 0, 0);
        g_fmt_hover = -1;
        ocg_field_ed_focus_set(0);
        return;
    }
    g_ed_box = field;
}

void ocg_composer_create(ocg_window *parent) {
    ocg_composer_layout_composer(parent);
    ocg_composer_ed_focus(parent);
}

void ocg_composer_fmt_bar(ocg_gfx *rt, float x, float y, float w, float th, uint32_t c) {
    ocg_draw_fill(rt, ocg_draw_rf(x, y, x + w, y + th), c);
}

void ocg_composer_draw_clipboard_icon(ocg_gfx *rt, ocg_rectf b, uint32_t c) {
    float w = 1.4f, l = b.left + 0.5f, r = b.right - 0.5f, tp = b.top + 2.0f, bt = b.bottom - 0.5f;
    ocg_gfx_line(rt, l, tp, l, bt, w, c, 1.0f);          /* board */
    ocg_gfx_line(rt, r, tp, r, bt, w, c, 1.0f);
    ocg_gfx_line(rt, l, bt, r, bt, w, c, 1.0f);
    float cx = (l + r) / 2, clip = 2.5f;
    ocg_gfx_line(rt, l, tp, cx - clip, tp, w, c, 1.0f);  /* top edge, around the clip */
    ocg_gfx_line(rt, cx + clip, tp, r, tp, w, c, 1.0f);
    ocg_gfx_line(rt, cx - clip, tp + 0.5f, cx - clip, b.top, w, c, 1.0f);   /* the clip */
    ocg_gfx_line(rt, cx - clip, b.top, cx + clip, b.top, w, c, 1.0f);
    ocg_gfx_line(rt, cx + clip, b.top, cx + clip, tp + 0.5f, w, c, 1.0f);
    float y1 = tp + (bt - tp) * 0.42f, y2 = tp + (bt - tp) * 0.68f;  /* two lines of text */
    ocg_gfx_line(rt, l + 2.5f, y1, r - 2.5f, y1, w, c, 1.0f);
    ocg_gfx_line(rt, l + 2.5f, y2, r - 4.0f, y2, w, c, 1.0f);
}

static void draw_fmt_icon(ocg_gfx *rt, int which, ocg_rectf b, uint32_t c) {
    float cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2;
    switch (which) {
    case OCG_FMT_BOLD:
        /* One measured horizontal nudge: the raster's fixed 2-DIP pad estimate
         * biases this lone letter a pixel right (ink pads L9 R7 at 96 DPI).
         * Vertical needs nothing — the pinned metrics seat it (ARCH-108). */
        ocg_draw_text(rt, "B", ocg_draw_fmt_bold(), ocg_draw_rf(b.left - 1, b.top, b.right - 1, b.bottom), c);
        break;
    case OCG_FMT_ITALIC:
        ocg_draw_text(rt, "I", ocg_draw_fmt_ital(), b, c);
        break;
    case OCG_FMT_STRIKE:
        ocg_draw_text(rt, "S", ocg_draw_fmt_bold(), b, c);
        ocg_composer_fmt_bar(rt, cx - 6, cy - 0.5f, 12, 1.4f, c);      /* the line is the point */
        break;
    case OCG_FMT_CODE: {
        /* Two chevrons. Four short bars rather than a font's angle brackets,
         * which sit high and read as punctuation next to the letters. */
        float d = 4.0f;
        for (int i = 0; i < 2; i++) {
            float sx = i ? cx + 1.5f : cx - 1.5f, dir = i ? 1.0f : -1.0f;
            ocg_gfx_line(rt, sx + dir * 0.0f, cy - d, sx + dir * d, cy, 1.6f, c, 1.0f);
            ocg_gfx_line(rt, sx + dir * d, cy, sx + dir * 0.0f, cy + d, 1.6f, c, 1.0f);
        }
        break;
    }
    case OCG_FMT_QUOTE: {
        /* A quotation mark, not a rule-and-lines. The rule-and-lines drawing is
         * the honest depiction of what a blockquote renders as — and it came out
         * near-identical to the numbered list two buttons along, which is a
         * worse failure than being less literal. Nothing is mistakable for a
         * pair of quote marks. */
        /* Nudged DOWN, not centred: the glyph lives in the top third of its em
         * box, so a box centred on the em box hangs the mark above the row. */
        ocg_rectf q = ocg_draw_rf(b.left, b.top + 5, b.right, b.bottom + 5);
        ocg_draw_text(rt, "\u201C", ocg_draw_fmt_quote(), q, c);
        break;
    }
    case OCG_FMT_BULLET:
    case OCG_FMT_ORDERED: {
        float rowy[3] = { cy - 5.0f, cy - 0.7f, cy + 3.6f };
        for (int i = 0; i < 3; i++) {
            ocg_composer_fmt_bar(rt, cx - 2, rowy[i], 9, 1.4f, c);
            if (which == OCG_FMT_BULLET) {
                ocg_gfx_ellipse(rt, cx - 6, rowy[i] + 0.7f, 1.5f, 1.5f, c, 1.0f);
            } else {
                /* Not numerals: three digits at this size are mush, and the eye
                 * only has to tell this apart from the dots beside it. Ticks of
                 * increasing length say "ordered" and stay legible. */
                ocg_composer_fmt_bar(rt, cx - 8, rowy[i], 2.0f + (float)i * 1.5f, 1.4f, c);
            }
        }
        break;
    }
    case OCG_FMT_TABLE: {
        /* A grid: the frame, the header's rule a little heavier than the
         * others, and one column rule -- a table at a glance, in line work like
         * its neighbours. */
        float l = cx - 7.0f, r = cx + 7.0f, t = cy - 6.0f, btm = cy + 6.0f, w = 1.4f;
        ocg_gfx_line(rt, l, t, r, t, w, c, 1.0f);
        ocg_gfx_line(rt, l, btm, r, btm, w, c, 1.0f);
        ocg_gfx_line(rt, l, t, l, btm, w, c, 1.0f);
        ocg_gfx_line(rt, r, t, r, btm, w, c, 1.0f);
        ocg_composer_fmt_bar(rt, l, t + 3.2f, r - l, 1.8f, c);
        ocg_gfx_line(rt, l, cy + 2.2f, r, cy + 2.2f, 1.0f, c, 1.0f);
        ocg_gfx_line(rt, cx, t, cx, btm, 1.0f, c, 1.0f);
        break;
    }
    default: break;
    }
}

ocg_rectf ocg_composer_act_rect(int i) {
    switch (i) {
    case OCG_ACT_ATTACH:      return g_attach_btn;
    case OCG_ACT_VIDEO:       return g_video_btn;
    case OCG_ACT_AUDIO:       return g_audio_btn;
    case OCG_ACT_EMOJI:       return g_emoji_btn;
    case OCG_ACT_MENTION:     return g_at_btn;
    case OCG_ACT_MIC:         return g_mic_btn;
    case OCG_ACT_FREETALK:    return g_freetalk_btn;
    case OCG_ACT_SEND:        return g_send_btn;
    case OCG_ACT_SCHEDULE:    return g_sched_btn;
    case OCG_ACT_NM_ATTACH:   return g_nm_attach;
    case OCG_ACT_NM_EMOJI:    return g_nm_emoji;
    case OCG_ACT_NM_MENTION:  return g_nm_at;
    case OCG_ACT_NM_SEND:     return g_nm_send;
    case OCG_ACT_NM_SCHEDULE: return g_nm_sched;
    case OCG_ACT_TIME:        return g_time_btn;
    default:              return ocg_draw_rf(0, 0, 0, 0);
    }
}

ocg_rectf ocg_composer_glyph(ocg_rectf b) {
    float w = b.right - b.left, g = COMPOSER_GLYPH < w * 0.6f ? COMPOSER_GLYPH : w * 0.6f;
    float cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2;
    return ocg_draw_rf(cx - g / 2, cy - g / 2, cx + g / 2, cy + g / 2);
}

float ocg_composer_row_x(float bx0) {
    return bx0 + OCG_COMPOSER_PAD - (OCG_COMPOSER_BTN - COMPOSER_GLYPH) / 2;
}

void ocg_composer_draw_act_tip(ocg_gfx *rt, int first, int last, float lim0, float lim1) {
    if (g_act_hover < first || g_act_hover > last) return;
    ocg_rectf b = ocg_composer_act_rect(g_act_hover);
    if (b.right <= b.left || ocg_ui_now_ms() - g_act_hover_since < OCG_FMT_TIP_MS) return;
    ocg_draw_tip(rt, b, g_act_name[g_act_hover], g_act_chord[g_act_hover], lim0, lim1);
}

void ocg_composer_draw_fmt_toolbar(ocg_gfx *rt, float bx0, float by0, float bx1) {
    float sq = OCG_COMPOSER_BTN;
    float y = by0 + (OCG_COMPOSER_TB - sq) / 2;
    float x = ocg_composer_row_x(bx0);
    for (int i = 0; i < OCG_FMT_COUNT; i++) {
        /* A gap before the block forms: emphasis wraps a selection, a block
         * marker changes whole lines, and the two are not the same gesture. */
        if (i == OCG_FMT_QUOTE || i == OCG_FMT_TABLE) x += 8;
        /* Stop at the box's edge. At a small window and a large scale the seven
         * buttons are wider than the composer, and the tail was drawn off the
         * WINDOW — found as composer.format.numbers escaping. Every one
         * of them has a keyboard chord and a palette entry, so a button that does
         * not fit is hidden rather than unreachable. */
        if (x + sq > bx1 - OCG_COMPOSER_PAD) {
            for (int j = i; j < OCG_FMT_COUNT; j++) g_fmt_btn[j] = ocg_draw_rf(0, 0, 0, 0);
            break;
        }
        g_fmt_btn[i] = ocg_draw_rf(x, y, x + sq, y + sq);
        if (g_fmt_hover == i) ocg_draw_fill_round(rt, g_fmt_btn[i], OCG_R_CONTROL, OCG_COL_HOVER);
        draw_fmt_icon(rt, i, g_fmt_btn[i], g_fmt_hover == i ? OCG_COL_TEXT : OCG_COL_MUTED);
        x += OCG_COMPOSER_PITCH;
    }
    /* The tooltip, once the pointer has RESTED on a button (ocg_draw_tip). */
    if (g_fmt_hover >= 0 && g_fmt_hover < OCG_FMT_COUNT &&
        g_fmt_btn[g_fmt_hover].right > 0 &&
        ocg_ui_now_ms() - g_fmt_hover_since >= OCG_FMT_TIP_MS)
        ocg_draw_tip(rt, g_fmt_btn[g_fmt_hover], ocg_composer_fmt_name[g_fmt_hover], g_fmt_chord[g_fmt_hover], bx0, bx1);
}

void ocg_composer_geom(float bx0, float bx1, float h,
                          ocg_rectf *box, ocg_rectf *field, float *act_y) {
    float by0 = h - ocg_emoji_composer_h() + COMPOSER_MT, by1 = h - COMPOSER_MB;
    float atop = by1 - OCG_COMPOSER_PAD - OCG_COMPOSER_ACTIONS;   /* the row of buttons */
    float ty   = by0 + ocg_composer_tray() + ocg_composer_tb() + OCG_COMPOSER_PAD;   /* under the tray and toolbar */
    float inner = composer_inner_h(), lh = ocg_composer_ed_line_h();
    float texth = inner > lh ? inner : lh;
    if (ty + texth > atop - OCG_COMPOSER_GAP) texth = atop - OCG_COMPOSER_GAP - ty;
    if (box)   *box   = ocg_draw_rf(bx0, by0, bx1, by1);
    if (act_y) *act_y = atop + (OCG_COMPOSER_ACTIONS - OCG_COMPOSER_BTN) / 2;
    if (field) {
        float tx = bx0 + OCG_COMPOSER_PAD, tr = bx1 - OCG_COMPOSER_PAD;
        *field = (tr <= tx || texth < 1.0f) ? ocg_draw_rf(0, 0, 0, 0) : ocg_draw_rf(tx, ty, tr, ty + texth);
    }
}

void ocg_composer_toast_reply_send(uint64_t cid, const char *text) {
    if (ocg_composer_bc_gate(OCG_BCS_TOAST, cid, 0, text)) oca_client_send(ocg_ui_client(), cid, text);
}

void ocg_composer_draw_autocomplete(ocg_gfx *rt, float x0, float w, float h) {
    if (g_n_ac <= 0) { g_ac_panel = ocg_draw_rf(0, 0, 0, 0); return; }
    /* Height = header band + rows + hint band. Each band is accounted for once,
     * or the hint lands on top of the last row. */
    float rowh = OCG_UIS(26), hdr_h = OCG_UIS(22), hint_h = OCG_UIS(22);
    float pw = 320; if (pw > w - 40) pw = w - 40;
    float ph = hdr_h + g_n_ac * rowh + hint_h;
    float px = x0 + 20, py = h - ocg_emoji_composer_h() - ph - 6;
    if (py < OCG_EMOJI_HEADER_H + 6) py = OCG_EMOJI_HEADER_H + 6;
    g_ac_panel = ocg_draw_rf(px, py, px + pw, py + ph);

    /* Same surface + drop shadow as the dropdown menus, so the popover reads as
     * one of the app's floating panels rather than a new kind of thing. */
    ocg_draw_fill_round(rt, ocg_draw_rf(g_ac_panel.left + 2, g_ac_panel.top + 4,
                      g_ac_panel.right + 2, g_ac_panel.bottom + 4), OCG_R_CONTROL, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, g_ac_panel, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_ac_panel, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);

    const char *hdr = g_ac_kind == OCA_AC_MENTION ? "PEOPLE"
                    : g_ac_kind == OCA_AC_CHANNEL ? "CHANNELS" : "EMOJI";
    ocg_draw_text(rt, hdr, ocg_draw_meta(), ocg_draw_rf(px + 12, py + 5, px + pw - 12, py + hdr_h), OCG_COL_FAINT);

    float y = py + hdr_h;
    for (int i = 0; i < g_n_ac; i++) {
        ocg_rectf r = ocg_draw_rf(px + 4, y, px + pw - 4, y + rowh);
        g_ac_rows[i] = r;
        {   /* A suggestion, as a control: pressed, it is inserted as a click inserts it. */
            char aid[24];
            snprintf(aid, sizeof aid, "ac.%d", i);
            ocg_draw_control(aid, g_ac[i].disp, r);
        }
        if (i == g_ac_sel) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_ACCENT);
        ocg_draw_text(rt, g_ac[i].disp, ocg_draw_ui(), ocg_draw_rf(px + 12, y + 3, px + pw - 12, y + rowh),
                  i == g_ac_sel ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
        if (g_ac_kind == OCA_AC_MENTION && g_ac[i].repl[0] == '@' && ocg_ui_model()) {
            uint64_t au = oca_model_user_id(ocg_ui_model(), g_ac[i].repl + 1);
            if (au && oca_model_user_is_agent(ocg_ui_model(), au))
                ocg_draw_agent_tag(rt, px + 12 + ocg_draw_text_width(g_ac[i].disp, ocg_draw_ui()) + 8, ocg_draw_rf(px, y, px + pw - 12, y + rowh));
        }
        y += rowh;
    }
    ocg_draw_meta()->align = ST_ALIGN_RIGHT;
    ocg_draw_text(rt, "Tab or Enter to insert", ocg_draw_meta(),
              ocg_draw_rf(px + 12, py + ph - hint_h + 3, px + pw - 12, py + ph - 2), OCG_COL_FAINT);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
}

/* Where a broadcast check says what it found: at the composer while the text
 * waits in it, and beside a send from it; at the question while a poll waits
 * in its card; in a toast across the window once the text has left the box
 * any other way -- Send later, the New message pane and Post poll say what
 * they did in a toast, and the box's next change clears a hint -- or is in
 * none, as the pane's text once its conversation is made, or a reply typed
 * into a notification. */
static void bc_say(int path, const char *text, int held) {
    if (path == OCG_BCS_POLL && held) ocg_composer_pc_say(text);
    else if (path == OCG_BCS_TOAST || path == OCG_BCS_OPENED || path == OCG_BCS_VIDEO || (path != OCG_BCS_COMPOSER && !held)) ocg_feedback_confirm(text);
    else ocg_composer_hint(text, 0);
}

int ocg_composer_bc_gate(int path, uint64_t cid, uint64_t at, const char *text) {
    /* Text with no box to go back to is put back in one, not dropped. */
    if (path == OCG_BCS_OPENED && g_bc_wait[path].text) bc_opened_back(&g_bc_wait[path]);
    bc_held_clear(&g_bc_wait[path]);
    if (g_bc_confirmed || !text || !cid) return 1;
    oca_bc_check v;
    oca_model_broadcast_check(ocg_ui_model(), cid, text, &v);
    ocg_bc_held *h = NULL;
    if (v.act == OCA_BC_LOAD) h = &g_bc_wait[path];
    else if (v.act == OCA_BC_CONFIRM) { h = &g_bc_conf; bc_held_clear(h); g_bc_conf_path = path; }
    if (h) {
        h->text = strdup(text);
        if (!h->text) return 0;
        h->cid = cid; h->at = at; h->ws = g_ws_active;
    }
    switch (v.act) {
    case OCA_BC_LOAD:
        oca_client_list_members(ocg_ui_client(), cid);
        bc_say(path, v.note, 1);
        return 0;
    case OCA_BC_CONFIRM:
        if (path == OCG_BCS_TOAST) ocg_field_show_and_focus(ocg_bars_main());   /* asked where it can be seen */
        ocg_modal_confirm_open(ocg_bars_main(), OCG_CONF_BROADCAST, cid, v.title, v.why, "Send");
        return 0;
    case OCA_BC_NOTE:
        bc_say(path, v.note, 0);
        return 1;
    default:
        return 1;
    }
}

static void bc_held_clear(ocg_bc_held *h) { free(h->text); memset(h, 0, sizeof *h); }

void ocg_composer_bc_drop_box(void) {
    bc_held_clear(&g_bc_wait[OCG_BCS_COMPOSER]);
    bc_held_clear(&g_bc_wait[OCG_BCS_LATER]);
    bc_held_clear(&g_bc_wait[OCG_BCS_NEWMSG]);
}

void ocg_composer_hint_draw(ocg_gfx *rt) {
    if (ocg_composer_cmp_hint_anchor.right <= ocg_composer_cmp_hint_anchor.left) return;
    if (!g_cmp_hint[0]) ocg_composer_ooo_note_refresh();
    const char *say = g_cmp_hint[0] ? g_cmp_hint : ocg_composer_ooo_note;
    if (!say[0]) return;
    float th = ocg_draw_text_height(say, ocg_draw_meta_w(), ocg_composer_cmp_hint_anchor.right - ocg_composer_cmp_hint_anchor.left - OCG_UIS(40.0f));
    ocg_rectf r = ocg_composer_cmp_hint_below
            ? ocg_draw_rf(ocg_composer_cmp_hint_anchor.left, ocg_composer_cmp_hint_anchor.bottom + OCG_UIS(6.0f), ocg_composer_cmp_hint_anchor.right,
                 ocg_composer_cmp_hint_anchor.bottom + th + OCG_UIS(16.0f))
            : ocg_draw_rf(ocg_composer_cmp_hint_anchor.left, ocg_composer_cmp_hint_anchor.top - th - OCG_UIS(14.0f), ocg_composer_cmp_hint_anchor.right,
                 ocg_composer_cmp_hint_anchor.top - OCG_UIS(4.0f));
    uint32_t col = g_cmp_hint_err ? OCG_COL_DANGER : OCG_COL_NOTICE;
    ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, col, 1.0f);
    ocg_draw_lucide(rt, g_cmp_hint_err ? OCP_ICON_ALERT : OCP_ICON_INFO,
                ocg_draw_rf(r.left + OCG_UIS(10.0f), r.top + (r.bottom - r.top - OCG_UIS(16.0f)) / 2, r.left + OCG_UIS(26.0f),
                   r.top + (r.bottom - r.top + OCG_UIS(16.0f)) / 2), col);
    ocg_draw_text(rt, say, ocg_draw_meta_w(), ocg_draw_rf(r.left + OCG_UIS(34.0f), r.top + OCG_UIS(5.0f), r.right - OCG_UIS(8.0f),
                                    r.bottom - OCG_UIS(5.0f)), OCG_COL_TEXT);
}

/* ---- A DM's proposal to become a private channel, above the composer ---- */

static ocg_rectf g_dmc_btn[3];   /* Agree, Decline, Withdraw */

void ocg_composer_dmconv_draw(ocg_gfx *rt) {
    for (int k = 0; k < 3; k++) g_dmc_btn[k] = ocg_draw_rf(0, 0, 0, 0);
    if (ocg_composer_cmp_hint_anchor.right <= ocg_composer_cmp_hint_anchor.left || ocg_composer_cmp_hint_below) return;
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = m && ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    if (!c || c->kind != OCW_CHANNEL_KIND_DM || !c->dmc_proposer) return;
    const char *who = oca_model_user_name((oca_model *)m, c->dmc_proposer);
    int everyone = c->n_peers ? c->n_peers : 2;
    char say[300];
    snprintf(say, sizeof say, "%s proposed turning this into #%s. %u of %d agreed.",
             c->dmc_proposer == m->user_id ? "You" : (who && who[0] ? who : "Someone"), c->dmc_name, (unsigned)c->dmc_n, everyone);
    /* Above the hint when there is one, as it sits above the box. */
    float above = 0;
    if (g_cmp_hint[0] || ocg_composer_ooo_note[0]) {
        const char *hs = g_cmp_hint[0] ? g_cmp_hint : ocg_composer_ooo_note;
        above = ocg_draw_text_height(hs, ocg_draw_meta_w(), ocg_composer_cmp_hint_anchor.right - ocg_composer_cmp_hint_anchor.left - OCG_UIS(40.0f)) + OCG_UIS(14.0f);
    }
    /* As tall as the sentence needs beside its buttons: it wraps, never cut. */
    float btnw = 0;
    {
        static const char *const L[3] = { "Agree", "Decline", "Withdraw" };
        int mine = c->dmc_proposer == m->user_id, ans = !mine && !oca_model_dmconv_agreed(m, c->channel_id, m->user_id);
        for (int k = 0; k < 3; k++)
            if ((k == 2 && mine) || (k < 2 && ans)) btnw += ocg_draw_text_width(L[k], ocg_draw_meta()) + OCG_UIS(26.0f);
    }
    float tw = ocg_composer_cmp_hint_anchor.right - ocg_composer_cmp_hint_anchor.left - OCG_UIS(48.0f) - btnw;
    float th = ocg_draw_text_height(say, ocg_draw_meta_w(), tw > OCG_UIS(60.0f) ? tw : OCG_UIS(60.0f));
    float h = th + OCG_UIS(22.0f) > OCG_UIS(40.0f) ? th + OCG_UIS(22.0f) : OCG_UIS(40.0f);
    ocg_rectf r = ocg_draw_rf(ocg_composer_cmp_hint_anchor.left, ocg_composer_cmp_hint_anchor.top - above - h - OCG_UIS(4.0f),
                              ocg_composer_cmp_hint_anchor.right, ocg_composer_cmp_hint_anchor.top - above - OCG_UIS(4.0f));
    ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_ACCENT, 1.0f);
    static const char *const BL[3] = { "Agree", "Decline", "Withdraw" };
    static const char *const BA[3] = { "dmconv.agree", "dmconv.decline", "dmconv.withdraw" };
    int show[3] = { 0, 0, 0 };
    if (c->dmc_proposer == m->user_id) show[2] = 1;
    else if (!oca_model_dmconv_agreed(m, c->channel_id, m->user_id)) show[0] = show[1] = 1;
    float bx = r.right - OCG_UIS(8.0f);
    for (int k = 2; k >= 0; k--) {
        if (!show[k]) continue;
        float bw = ocg_draw_text_width(BL[k], ocg_draw_meta()) + OCG_UIS(20.0f);
        float my = (r.top + r.bottom) / 2;
        g_dmc_btn[k] = ocg_draw_rf(bx - bw, my - OCG_UIS(13.0f), bx, my + OCG_UIS(13.0f));
        int hot = ocg_draw_in_rect(g_dmc_btn[k], ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, g_dmc_btn[k], OCG_R_CONTROL, k == 0 ? OCG_COL_ACCENT : hot ? OCG_COL_HOVER : OCG_COL_BASE);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, BL[k], ocg_draw_meta(), ocg_draw_rf(g_dmc_btn[k].left, g_dmc_btn[k].top + OCG_UIS(4.0f), g_dmc_btn[k].right,
                      g_dmc_btn[k].bottom), k == 0 ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        ocg_draw_control(BA[k], BL[k], g_dmc_btn[k]);
        bx = g_dmc_btn[k].left - OCG_UIS(6.0f);
    }
    ocg_draw_lucide(rt, OCP_ICON_INFO, ocg_draw_rf(r.left + OCG_UIS(10.0f), r.top + OCG_UIS(12.0f), r.left + OCG_UIS(26.0f), r.top + OCG_UIS(28.0f)),
                    OCG_COL_ACCENT);
    ocg_rectf tr = ocg_draw_rf(r.left + OCG_UIS(34.0f), r.top + OCG_UIS(11.0f), bx - OCG_UIS(6.0f), r.bottom - OCG_UIS(5.0f));
    ocg_draw_text(rt, say, ocg_draw_meta_w(), tr, OCG_COL_TEXT);
    ocg_draw_control("dmconv.proposal", say, tr);
}

int ocg_composer_dmconv_click(float x, float y) {
    for (int k = 0; k < 3; k++) {
        if (!ocg_draw_in_rect(g_dmc_btn[k], x, y)) continue;
        if (!ocg_ui_client() || !ocg_ui_sel()) return 1;
        if (k == 2) oca_client_dmconv_withdraw(ocg_ui_client(), ocg_ui_sel());
        else        oca_client_dmconv_answer(ocg_ui_client(), ocg_ui_sel(), k == 0);
        return 1;
    }
    return 0;
}

/* ---- A message only you see (chat.postEphemeral), above the composer ---- */

static ocg_rectf g_eph_btn;
static uint64_t  g_eph_id;

void ocg_composer_ephemeral_draw(ocg_gfx *rt) {
    g_eph_btn = ocg_draw_rf(0, 0, 0, 0);
    g_eph_id = 0;
    if (ocg_composer_cmp_hint_anchor.right <= ocg_composer_cmp_hint_anchor.left || ocg_composer_cmp_hint_below) return;
    const oca_model *m = ocg_ui_model();
    const oca_ephemeral *e = m && ocg_ui_sel() ? oca_model_ephemeral(m, ocg_ui_sel()) : NULL;
    const oca_channel *c = e ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    if (!e || (c && c->dmc_proposer)) return;           /* a proposal holds that place */
    const char *who = e->author_name[0] ? e->author_name : oca_model_user_name((oca_model *)m, e->author_id);
    char say[OCW_MAX_BODY_SIZE / 64 + 200];
    /* From no one: the workspace's own word, as when a command went nowhere. */
    snprintf(say, sizeof say, "Only visible to you. %s: %.600s", !e->author_id ? "OpenChime" : who && who[0] ? who : "An app",
             e->body ? e->body : "");
    float above = 0;
    if (g_cmp_hint[0] || ocg_composer_ooo_note[0]) {
        const char *hs = g_cmp_hint[0] ? g_cmp_hint : ocg_composer_ooo_note;
        above = ocg_draw_text_height(hs, ocg_draw_meta_w(), ocg_composer_cmp_hint_anchor.right - ocg_composer_cmp_hint_anchor.left - OCG_UIS(40.0f)) + OCG_UIS(14.0f);
    }
    float bw = ocg_draw_text_width("Dismiss", ocg_draw_meta()) + OCG_UIS(20.0f);
    float tw = ocg_composer_cmp_hint_anchor.right - ocg_composer_cmp_hint_anchor.left - OCG_UIS(56.0f) - bw;
    float th = ocg_draw_text_height(say, ocg_draw_meta_w(), tw > OCG_UIS(60.0f) ? tw : OCG_UIS(60.0f));
    float h = th + OCG_UIS(22.0f) > OCG_UIS(40.0f) ? th + OCG_UIS(22.0f) : OCG_UIS(40.0f);
    ocg_rectf r = ocg_draw_rf(ocg_composer_cmp_hint_anchor.left, ocg_composer_cmp_hint_anchor.top - above - h - OCG_UIS(4.0f),
                              ocg_composer_cmp_hint_anchor.right, ocg_composer_cmp_hint_anchor.top - above - OCG_UIS(4.0f));
    ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_lucide(rt, OCP_ICON_INFO, ocg_draw_rf(r.left + OCG_UIS(10.0f), r.top + OCG_UIS(12.0f), r.left + OCG_UIS(26.0f),
                                                    r.top + OCG_UIS(28.0f)), OCG_COL_MUTED);
    g_eph_btn = ocg_draw_rf(r.right - OCG_UIS(8.0f) - bw, r.top + OCG_UIS(8.0f), r.right - OCG_UIS(8.0f), r.top + OCG_UIS(32.0f));
    ocg_draw_fill_round(rt, g_eph_btn, OCG_R_CONTROL, ocg_draw_in_rect(g_eph_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y()) ? OCG_COL_HOVER : OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_eph_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_text(rt, "Dismiss", ocg_draw_meta(), ocg_draw_rf(g_eph_btn.left + OCG_UIS(10.0f), g_eph_btn.top + OCG_UIS(4.0f), g_eph_btn.right,
                                                            g_eph_btn.bottom), OCG_COL_TEXT);
    ocg_draw_control("ephemeral.dismiss", "Dismiss", g_eph_btn);
    ocg_rectf tr = ocg_draw_rf(r.left + OCG_UIS(34.0f), r.top + OCG_UIS(11.0f), g_eph_btn.left - OCG_UIS(6.0f), r.bottom - OCG_UIS(5.0f));
    ocg_draw_text(rt, say, ocg_draw_meta_w(), tr, OCG_COL_TEXT);
    ocg_draw_control("ephemeral.message", say, tr);
    g_eph_id = e->id;
}

int ocg_composer_ephemeral_click(float x, float y) {
    if (!g_eph_id || !ocg_draw_in_rect(g_eph_btn, x, y)) return 0;
    oca_model_ephemeral_dismiss((oca_model *)ocg_ui_model(), g_eph_id);
    g_eph_id = 0;
    return 1;
}

/* This component's state, as the other components reach it. */
int ocg_composer_pref_richtext(void) { return g_pref_richtext; }
void ocg_composer_pref_richtext_set(int v) { g_pref_richtext = v; }
int ocg_composer_pref_enter_newline(void) { return g_pref_enter_newline; }
void ocg_composer_pref_enter_newline_set(int v) { g_pref_enter_newline = v; }
int ocg_composer_pref_emoticons(void) { return g_pref_emoticons; }
int ocg_composer_pref_spell(void) { return g_pref_spell; }
void ocg_composer_pref_spell_set(int v) {
    if (g_pref_spell != (v ? 1 : 0)) { g_pref_spell = v ? 1 : 0; ocg_composer_ed_invalidate_layout(); }
}

void ocg_composer_spell_load(const oca_model *m) {
    static char list[OCG_SPELL_WORDS_KEYS * 512];
    size_t o = 0;
    list[0] = 0;
    for (int i = 0; m && i < OCG_SPELL_WORDS_KEYS; i++) {
        char key[32];
        snprintf(key, sizeof key, "spell.words.%d", i);
        const char *v = oca_model_setting(m, key);
        if (!v || !v[0]) continue;
        o += (size_t)snprintf(list + o, sizeof list - o, "%s%s", o ? "\n" : "", v);
        if (o >= sizeof list) break;
    }
    oct_spell_personal_load(list);
    ocg_composer_ed_invalidate_layout();
}

/* The dictionary into its settings: whole words, at most 511 bytes a key. */
static void spell_save(void) {
    static char all[OCT_SPELL_PERSONAL_BYTES + 1];
    size_t n = oct_spell_personal_save(all, sizeof all), at = 0;
    for (int i = 0; i < OCG_SPELL_WORDS_KEYS; i++) {
        char key[32], v[512];
        size_t take = n - at < sizeof v - 1 ? n - at : sizeof v - 1;
        if (at + take < n) while (take > 0 && all[at + take] != '\n') take--;
        memcpy(v, all + at, take); v[take] = 0;
        at += take;
        if (at < n && all[at] == '\n') at++;
        snprintf(key, sizeof key, "spell.words.%d", i);
        const char *had = ocg_ui_model() ? oca_model_setting(ocg_ui_model(), key) : NULL;
        if (strcmp(had ? had : "", v)) oca_client_set_setting(ocg_ui_client(), key, v);
    }
}

int ocg_composer_spell_menu(ocg_window *hwnd, float x, float y) {
    (void)hwnd;
    if (!g_n_spm || !g_ed_layout || !ocg_draw_in_rect(g_ed_box, x, y)) return 0;
    size_t b = ed_b(ed_hit(x, y));
    for (int k = 0; k < g_n_spm; k++) {
        if (b < g_spm[k].at || b > g_spm[k].at + g_spm[k].len) continue;
        g_sp_menu.at = g_spm[k].at; g_sp_menu.len = g_spm[k].len;
        memcpy(g_sp_menu.word, g_spm[k].word, sizeof g_sp_menu.word);
        g_sp_menu.n_sug = oct_spell_suggest(g_spm[k].word, g_spm[k].len, g_sp_menu.sug, OCT_SPELL_SUGGEST_MAX);
        ocg_menu_n_mi_set(0);
        for (int i = 0; i < g_sp_menu.n_sug; i++) OCG_MI_ITEM(i, g_sp_menu.sug[i]);
        if (!g_sp_menu.n_sug) OCG_MI_ITEM_D(9, "No suggestions");
        OCG_MI_SEP();
        OCG_MI_ITEM(10, "Add to dictionary");
        OCG_MI_ITEM(11, "Ignore");
        ocg_ui_menu_set(OCG_MENU_SPELL); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
        ocg_menu_target_set(0); ocg_menu_target2_set(0);
        ocg_menu_w_set(OCG_UIS(220));
        ocg_menu_x_set(x); ocg_menu_y_set(y);
        return 1;
    }
    return 0;
}

void ocg_composer_spell_menu_run(ocg_window *hwnd, int cmd) {
    /* The word must still be where it was: the text may have changed under the menu. */
    size_t a = g_sp_menu.at, n = g_sp_menu.len;
    char cur[OCT_SPELL_WORD_MAX] = "";
    int ia = ed_u16(a), ib = ed_u16(a + n);
    if (ia >= 0 && ib <= g_ed_len && ib > ia && ib - ia < OCT_SPELL_WORD_MAX)
        ocg_ui_to_u8n(g_ed + ia, ib - ia, cur, sizeof cur);
    if (strcmp(cur, g_sp_menu.word)) return;
    if (cmd >= 0 && cmd < g_sp_menu.n_sug) {
        ocg_wch w[OCT_SPELL_WORD_MAX];
        ocg_ui_to_w(g_sp_menu.sug[cmd], w, OCT_SPELL_WORD_MAX);
        ed_replace_range(ia, ib, w);                     /* undoable, as any edit */
        ocg_composer_ed_invalidate_layout();
        ocg_composer_ed_changed(hwnd);
    } else if (cmd == 10) {
        if (oct_spell_personal_add(g_sp_menu.word, strlen(g_sp_menu.word))) spell_save();
        ocg_composer_ed_invalidate_layout();
    } else if (cmd == 11) {
        if (g_n_sp_ignored < SPELL_IGNORE_MAX) snprintf(g_sp_ignored[g_n_sp_ignored++], OCT_SPELL_WORD_MAX, "%s", g_sp_menu.word);
        ocg_composer_ed_invalidate_layout();
    }
    ocg_ui_invalidate();
}
int ocg_composer_pref_smart_punct(void) { return g_pref_smart_punct; }
void ocg_composer_pref_smart_punct_set(int v) { g_pref_smart_punct = v ? 1 : 0; }
void ocg_composer_pref_emoticons_set(int v) { g_pref_emoticons = v; }
void ocg_composer_draft_sent_cid_set(uint64_t v) { g_draft_sent_cid = v; }
ocg_wch *ocg_composer_draft_sent(void) { return g_draft_sent; }
int ocg_composer_draft_dirty(void) { return g_draft_dirty; }
void ocg_composer_draft_dirty_set(int v) { g_draft_dirty = v; }
uint64_t ocg_composer_draft_touch_ms(void) { return g_draft_touch_ms; }
void ocg_composer_draft_touch_ms_set(uint64_t v) { g_draft_touch_ms = v; }
int ocg_composer_ws_active(void) { return g_ws_active; }
void ocg_composer_ws_active_set(int v) { g_ws_active = v; }
ocg_rectf ocg_composer_attach_btn(void) { return g_attach_btn; }
void ocg_composer_attach_btn_set(ocg_rectf r) { g_attach_btn = r; }
ocg_rectf *ocg_composer_attach_btn_ref(void) { return &g_attach_btn; }
ocg_rectf ocg_composer_send_btn(void) { return g_send_btn; }
void ocg_composer_send_btn_set(ocg_rectf r) { g_send_btn = r; }
int ocg_composer_also_chan(void) { return g_also_chan; }
void ocg_composer_also_chan_set(int v) { g_also_chan = v; }
ocg_rectf ocg_composer_sched_btn(void) { return g_sched_btn; }
void ocg_composer_sched_btn_set(ocg_rectf r) { g_sched_btn = r; }
ocg_rectf ocg_composer_emoji_btn(void) { return g_emoji_btn; }
void ocg_composer_emoji_btn_set(ocg_rectf r) { g_emoji_btn = r; }
ocg_rectf *ocg_composer_emoji_btn_ref(void) { return &g_emoji_btn; }
ocg_rectf ocg_composer_at_btn(void) { return g_at_btn; }
void ocg_composer_at_btn_set(ocg_rectf r) { g_at_btn = r; }
ocg_rectf *ocg_composer_at_btn_ref(void) { return &g_at_btn; }
ocg_rectf ocg_composer_time_btn(void) { return g_time_btn; }
void ocg_composer_time_btn_set(ocg_rectf r) { g_time_btn = r; }
ocg_rectf ocg_composer_nm_send(void) { return g_nm_send; }
void ocg_composer_nm_send_set(ocg_rectf r) { g_nm_send = r; }
ocg_rectf ocg_composer_nm_sched(void) { return g_nm_sched; }
void ocg_composer_nm_sched_set(ocg_rectf r) { g_nm_sched = r; }
ocg_rectf ocg_composer_nm_attach(void) { return g_nm_attach; }
void ocg_composer_nm_attach_set(ocg_rectf r) { g_nm_attach = r; }
ocg_rectf *ocg_composer_nm_attach_ref(void) { return &g_nm_attach; }
ocg_rectf ocg_composer_nm_emoji(void) { return g_nm_emoji; }
ocg_rectf *ocg_composer_nm_emoji_ref(void) { return &g_nm_emoji; }
ocg_rectf ocg_composer_nm_at(void) { return g_nm_at; }
ocg_rectf *ocg_composer_nm_at_ref(void) { return &g_nm_at; }
uint64_t ocg_composer_edit_msg(void) { return g_edit_msg; }
void ocg_composer_edit_msg_set(uint64_t v) { g_edit_msg = v; }
ocg_rectf *ocg_composer_fmt_btn(void) { return g_fmt_btn; }
int ocg_composer_fmt_hover(void) { return g_fmt_hover; }
void ocg_composer_fmt_hover_set(int v) { g_fmt_hover = v; }
uint64_t ocg_composer_fmt_hover_since(void) { return g_fmt_hover_since; }
void ocg_composer_fmt_hover_since_set(uint64_t v) { g_fmt_hover_since = v; }
int ocg_composer_act_hover(void) { return g_act_hover; }
void ocg_composer_act_hover_set(int v) { g_act_hover = v; }
uint64_t ocg_composer_act_hover_since(void) { return g_act_hover_since; }
void ocg_composer_act_hover_since_set(uint64_t v) { g_act_hover_since = v; }
char *ocg_composer_cmp_hint(void) { return g_cmp_hint; }
int ocg_composer_ed_is_newmsg(void) { return g_ed_is_newmsg; }
void ocg_composer_ed_is_newmsg_set(int v) { g_ed_is_newmsg = v; }
ocg_wch *ocg_composer_ed(void) { return g_ed; }
int ocg_composer_ed_caret(void) { return g_ed_caret; }
void ocg_composer_ed_caret_set(int v) { g_ed_caret = v; }
int ocg_composer_ed_anchor(void) { return g_ed_anchor; }
void ocg_composer_ed_anchor_set(int v) { g_ed_anchor = v; }
int ocg_composer_ed_dragging(void) { return g_ed_dragging; }
ocg_rectf ocg_composer_ed_box(void) { return g_ed_box; }
void ocg_composer_ed_box_set(ocg_rectf r) { g_ed_box = r; }
int ocg_composer_ed_comp_len(void) { return g_ed_comp_len; }
ocg_ed_cardhit *ocg_composer_ed_chit(void) { return g_ed_chit; }
int ocg_composer_n_ed_chit(void) { return g_n_ed_chit; }
ocg_rectf *ocg_composer_pch_btn(void) { return g_pch_btn; }
ocg_tfield *ocg_composer_tgt_q(void) { return &g_tgt_q; }
int ocg_composer_nm_to_focus(void) { return g_nm_to_focus; }
void ocg_composer_nm_to_focus_set(int v) { g_nm_to_focus = v; }
ocg_rectf ocg_composer_video_btn(void) { return g_video_btn; }
ocg_rectf ocg_composer_audio_btn(void) { return g_audio_btn; }
void ocg_composer_audio_btn_set(ocg_rectf r) { g_audio_btn = r; }
ocg_rectf *ocg_composer_audio_btn_ref(void) { return &g_audio_btn; }
void ocg_composer_video_btn_set(ocg_rectf r) { g_video_btn = r; }
ocg_rectf *ocg_composer_video_btn_ref(void) { return &g_video_btn; }
ocg_rectf ocg_composer_mic_btn(void) { return g_mic_btn; }
void ocg_composer_mic_btn_set(ocg_rectf r) { g_mic_btn = r; }
ocg_rectf *ocg_composer_mic_btn_ref(void) { return &g_mic_btn; }
ocg_rectf ocg_composer_freetalk_btn(void) { return g_freetalk_btn; }
void ocg_composer_freetalk_btn_set(ocg_rectf r) { g_freetalk_btn = r; }
ocg_rectf *ocg_composer_freetalk_btn_ref(void) { return &g_freetalk_btn; }
ocvo_dictate *ocg_composer_dict(void) { return g_dict; }
void ocg_composer_dict_set(ocvo_dictate *v) { g_dict = v; }
char *ocg_composer_snip_paste(void) { return g_snip_paste; }
void ocg_composer_snip_paste_set(char *v) { g_snip_paste = v; }
int ocg_composer_unread_count(void) { return g_unread_count; }
void ocg_composer_unread_count_set(int v) { g_unread_count = v; }
void ocg_composer_bc_confirmed_set(int v) { g_bc_confirmed = v; }
ocg_bc_held *ocg_composer_bc_conf(void) { return &g_bc_conf; }
int ocg_composer_bc_conf_path(void) { return g_bc_conf_path; }
int ocg_composer_grp_pick_focus(void) { return g_grp_pick_focus; }
void ocg_composer_grp_pick_focus_set(int v) { g_grp_pick_focus = v; }
int ocg_composer_chan_pick_focus(void) { return g_chan_pick_focus; }
void ocg_composer_chan_pick_focus_set(int v) { g_chan_pick_focus = v; }
int ocg_composer_pch_open(void) { return g_pch_open; }
int ocg_composer_n_ac(void) { return g_n_ac; }
void ocg_composer_n_ac_set(int v) { g_n_ac = v; }
void ocg_composer_ac_sel_set(int v) { g_ac_sel = v; }
ocg_rectf *ocg_composer_ac_rows(void) { return g_ac_rows; }
ocg_rectf ocg_composer_ac_panel(void) { return g_ac_panel; }
