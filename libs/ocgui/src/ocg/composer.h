/* The composer, our own editor (ARCH-98): the text, its formatting and rich
 * text, input and IME, autocomplete, paste, the caret, drafts, the send path
 * and the broadcast check. */
#ifndef OCG_COMPOSER_H
#define OCG_COMPOSER_H

#include "ocg/ui.h"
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

#define OCG_VM_MAX_BTNS    12

/* Tooltip dwell for the toolbar (REQ-none; icon-only buttons need names).
 * Armed by the hover machine, shown after the pointer RESTS — a tip that
 * chases every pass over the bar is noise, not help. */
#define OCG_FMT_TIP_MS 500

#define OCG_DH_KEY 1                                /* ...the talk key */

/* ---- tables in the composer (REQ-220, ARCH-100, MARKDOWN.md §1a, §6) --------
 * A table in the ocg_field is ONE character: a private-use code point standing for
 * a slot in g_ed_tab, which holds the table as a grid. ed_layout gives that
 * character a box as wide as the card and lines enough to hold it, and ocg_composer_ed_draw
 * draws the card there -- so the caret steps over a table in one press,
 * Backspace takes it whole, and undo puts it back, all by the rules the ocg_field
 * already had for one character. The Markdown replaces the character wherever
 * the text leaves the ocg_field (a send, a draft, Copy), and a table coming in (an
 * edit of a sent message, a draft) becomes a character again, so what the
 * daemon stores is the dialect and nothing else (MARKDOWN.md §1a).
 *
 * A slot's table never changes once it has a character: Edit gives the new
 * table a new character and swaps it in, which is what lets undo take an edit
 * back and lets a draft notice one. A slot is reclaimed only when nothing can
 * name its character any more -- the buffer, the undo and redo snapshots, the
 * repair baseline and the copies the drafts compare against (ed_tab_gc). */
#define OCG_ED_TAB_BASE  0xE000

#define OCG_ED_TAB_SLOTS 64                     /* sdltext reserves at most 64 boxes a layout */

typedef struct { ocg_rectf r; int cmd; char label[48]; } ocg_vm_btns;

/* What a themed confirmation (ocg_modal_confirm_open) will do if confirmed. */
enum { OCG_CONF_NONE = 0, OCG_CONF_WEBHOOK_DELETE, OCG_CONF_WEBHOOK_ROTATE, OCG_CONF_INVITE_REVOKE,
       OCG_CONF_CHANNEL_ARCHIVE, OCG_CONF_WS_FORGET,
       OCG_CONF_CHANNEL_PRIVATE, OCG_CONF_CHANNEL_PUBLIC, OCG_CONF_MENTION_ADD, OCG_CONF_DRAFT_DELETE,
       OCG_CONF_GROUP_DELETE, OCG_CONF_CHANNEL_GROUP_REMOVE, OCG_CONF_LINK_OPEN, OCG_CONF_CERT_TRUST,
       OCG_CONF_PDM_TRUST, OCG_CONF_PDM_SAFETY,
       OCG_CONF_WS_FORGET_ALL, OCG_CONF_BROADCAST, OCG_CONF_DEACTIVATE_SELF, OCG_CONF_EMOJI_DELETE,
       /* A call started in a channel asks first, saying how many it will ring;
        * End for everyone asks before it ends the call (CALLS.md §2). */
       OCG_CONF_CALL_START, OCG_CONF_CALL_END,
       /* Someone started transcribing the call: allow your speech, or don't (REQ-306). */
       OCG_CONF_CALL_TRANSCRIBE,
       OCG_CONF_MESSAGE_MOVE,
       OCG_CONF_SNIPPET_PASTE,
       OCG_CONF_PFIELD_DELETE,
       OCG_CONF_WS_FORGET_SET,
       /* Mark all read, asked first (Preferences > Messages). */
       OCG_CONF_MARK_ALL,
       /* Leave several channels at once (the sidebar's selection). */
       OCG_CONF_LEAVE_MANY,
       /* Admin > Agents: remove an agent, revoke one of its tokens. */
       OCG_CONF_AGENT_REMOVE, OCG_CONF_AGENT_REVOKE, OCG_CONF_CONN_REVOKE, OCG_CONF_CONN_REVOKE_ALL, OCG_CONF_OUTWH_DELETE,
       /* Admin > Apps: uninstall an app, remove a delegate key. */
       OCG_CONF_APP_UNINSTALL, OCG_CONF_APP_KEY_REMOVE,
       /* An account connected to an app ended (Preferences, Admin > Apps): the model's app_links[id]. */
       OCG_CONF_APP_LINK_END,
       /* An app acting as me ended (Preferences): its install, the token stopping at once. */
       OCG_CONF_APP_GRANT_END,
       /* Channels not visited in a while: Tidy up, or Later (a month's snooze). */
       OCG_CONF_TIDY,
       /* An edited message's earlier versions (REQ-051): shown, nothing to do. */
       OCG_CONF_VERSIONS,
       OCG_CONF_LINKIFIER_DELETE,
       OCG_CONF_FOLDER_DELETE,
       /* An app's button that asks first (its confirm object). */
       OCG_CONF_APP_ACTION };

/* A send the broadcast check holds (REQ-221, ocg_composer_bc_gate), by the path it came
 * from: the composer, its Send later, the New message pane into a conversation
 * that exists, the pane's text once the DM or group DM it asked for does
 * (OCG_BCS_OPENED, no longer in any box), a poll's question, a reply from a
 * notification, a video message's caption (the composer's text). Each path's text waits on its conversation's member list in
 * its own slot (ocg_composer_bc_tick sends it once the list is in), and one waits on the
 * confirmation. `text` is heap; `at` a schedule's time, 0 for a send; `ws`
 * the workspace it was written in. */
enum { OCG_BCS_COMPOSER, OCG_BCS_LATER, OCG_BCS_NEWMSG, OCG_BCS_OPENED, OCG_BCS_POLL, OCG_BCS_TOAST, OCG_BCS_VIDEO, OCG_BCS_N };

typedef struct { uint64_t cid, at; char *text; int ws; } ocg_bc_held;

/* Add people is the target picker (REQ-229), hosted here as well as in New
 * message. One set of state serves both, so it says whose it is: the group's
 * member view is only drawn while the group holds it. */
enum { OCG_TGT_HOST_NEWMSG = 0, OCG_TGT_HOST_GROUP, OCG_TGT_HOST_CHANNEL };

/* The members pane's one mode (REQ-031): adding people with the picker, which
 * is then the channel's (OCG_TGT_HOST_CHANNEL). It belongs to the channel it was
 * started for and ends when another is shown. */
enum { OCG_MEM_NORMAL = 0, OCG_MEM_ADDING };

enum { OCG_AC_MAX = 8 };

/* The formatting toolbar (REQ-220). One entry per button, in the order
 * they are drawn — emphasis, then code, then the block forms, which is both
 * Slack's grouping and the order MARKDOWN.md lists the dialect in. */
enum {
    OCG_FMT_BOLD = 0, OCG_FMT_ITALIC, OCG_FMT_STRIKE, OCG_FMT_CODE,
    OCG_FMT_QUOTE, OCG_FMT_BULLET, OCG_FMT_ORDERED, OCG_FMT_TABLE, OCG_FMT_COUNT
};

/* The ACTION row's tooltips, on the same dwell: which button the pointer rests
 * on (ACT_*, -1 none) and since when. */
enum { OCG_ACT_ATTACH = 0, OCG_ACT_VIDEO, OCG_ACT_AUDIO, OCG_ACT_EMOJI, OCG_ACT_MENTION, OCG_ACT_MIC, OCG_ACT_FREETALK, OCG_ACT_SEND,
       OCG_ACT_SCHEDULE, OCG_ACT_NM_ATTACH, OCG_ACT_NM_EMOJI, OCG_ACT_NM_MENTION, OCG_ACT_NM_SEND, OCG_ACT_NM_SCHEDULE,
       OCG_ACT_TIME,
       OCG_ACT_COUNT };

enum { OCG_FTRAY_MAX = OCW_MAX_ATTACH };

typedef struct {
    char      path[1024];   /* a local file; empty when the bytes are in `mem` */
    char      name[128];
    uint64_t  size;
    uint8_t  *mem;          /* a pasted image's bytes, owned: never written to disk (ARCH-88) */
    oca_client *cl;          /* the workspace it was added in */
    uint64_t  cid;          /* ...and the conversation */
    uint64_t  thumb;        /* its key in the thumbnail cache, when it is an image */
    uint64_t  tag;          /* 0 while it waits for Send; then the post carrying it */
    uint8_t   ix;           /* its place in that post */
    uint8_t   failed;       /* the last try stopped at this file */
    float     shown;        /* the bar as drawn, easing toward the real fraction */
    uint64_t done_at;
    ocg_rectf     r, x;         /* the chip, and its remove / cancel button */
    /* An image's description, sent with it, and the link that edits it. */
    char      alt[OCW_ALT_TEXT_MAX + 1];
    ocg_rectf a;
} ocg_ftray_chip;

typedef struct { ocg_rectf r; int min, on; } ocg_sch_times;

/* ---- the table editor's state (MARKDOWN.md §6) ------------------------------
 * Declared here, beside the other cards', because the modal frame, the ocg_field
 * visibility pass and the pointer's ocg_field list all ask about it; the editor
 * itself is with the composer it inserts into (ocg_composer_te_open). */
enum { OCG_TE_CELLHITS = 600, OCG_TE_ROWHITS = 64 };

typedef struct { uint32_t r; uint8_t c; ocg_rectf b; } ocg_te_cellhit;

typedef struct { uint32_t r; ocg_rectf b; } ocg_te_rowhit;

/* The card's controls by number, for assistive technology: the
 * option rows, their removes, then the rest. A deadline day is its date. */
enum { OCG_PCA_OPT = 0, OCG_PCA_RM = OCW_POLL_MAX_OPTIONS, OCG_PCA_ADD = 2 * OCW_POLL_MAX_OPTIONS, OCG_PCA_MULTI, OCG_PCA_ANON,
       OCG_PCA_NODL, OCG_PCA_CLOSES, OCG_PCA_PREV, OCG_PCA_NEXT, OCG_PCA_Q, OCG_PCA_TIME, OCG_PCA_N };

enum { OCG_TGT_MAX = 12, OCG_TGT_CHIPS_MAX = 32, OCG_TGT_MSG_CHIPS = 8, OCG_TGT_GROUP_CHIPS = 32 };

typedef struct { uint64_t id; int is_channel; char name[80]; } ocg_tgt_chip;

/* Where each card was drawn this frame, and its two buttons; `vis` is the part
 * inside the field, which is all of it that takes a click. */
typedef struct { ocg_wch ch; int at; ocg_rectf r, vis, edit, rm; } ocg_ed_cardhit;

/* ---- pasting a spreadsheet's cells (MARKDOWN.md §6) -------------------------
 * Cells copied from a sheet are text -- tabs between the cells, a line a row --
 * and pasting them asks, every time, what they are to be: a Table (a card), an
 * Image of them (when the sheet put a picture on the clipboard too, as Excel
 * does), or the Text exactly as it came. A small chooser at the caret; Enter
 * takes Table, Esc pastes nothing, and a click anywhere else dismisses it.
 * oca_table_from_tsv decides whether the text is cells at all: a rectangle of at
 * least two rows and two columns, which is not what a sentence with a tab in it
 * looks like. */
enum { OCG_PCH_TABLE = 0, OCG_PCH_IMAGE, OCG_PCH_TEXT, OCG_PCH_N };

/* The editor's controls by number, for assistive technology. */
enum { OCG_TEA_MINUS = 0, OCG_TEA_PLUS, OCG_TEA_HEADER, OCG_TEA_ADDROW, OCG_TEA_ADDCOL, OCG_TEA_N,
       OCG_TEA_ALIGN = 100,                        /* + col * 3 + (0 left, 1 centre, 2 right) */
       OCG_TEA_RMCOL = 200,                        /* + col */
       OCG_TEA_RMROW = 1000,                       /* + row */
       OCG_TEA_CELL  = 100000 };                   /* + row * 100 + col */

enum { OCG_VM_CLOSED, OCG_VM_REC, OCG_VM_PLAY };

enum { OCG_DH_NONE = 0, OCG_DH_MOUSE = OCG_DH_KEY + 1, OCG_DH_INVOKE };   /* ocg_composer_dict_hold(), with OCG_DH_KEY */

static const char *const ocg_composer_sch_wdays[7] = { "Sunday", "Monday", "Tuesday", "Wednesday",
    "Thursday", "Friday", "Saturday" };

/* 1 = the rich editor (formatting shown, markup hidden),
 * 0 = plain text, where the markup is what you see and the ocg_field never restyles
 * what you typed. Rich by default: it is the mode that needs no explaining. */
int ocg_composer_pref_richtext(void);
void ocg_composer_pref_richtext_set(int v);
/* What plain Enter does in the composer: 0 sends (the default), 1 starts a new
 * line. Ctrl+Enter sends and Shift+Enter starts a new line in both, so neither
 * chord changes meaning with the preference. */
int ocg_composer_pref_enter_newline(void);
void ocg_composer_pref_enter_newline_set(int v);
/* Typed emoticons become emoji as a space follows them and on send
 * (compose.emoticons, a setting of its own: the terminal client reads it too). */
int ocg_composer_pref_emoticons(void);
/* Smart punctuation as typed (Preferences > Messages; smartpunct.h). */
int  ocg_composer_pref_smart_punct(void);
void ocg_composer_pref_smart_punct_set(int v);
void ocg_composer_pref_emoticons_set(int v);

/* Spellcheck (CLIENT.md, "Spelling"): the message box underlines each unknown
 * word once the caret has left it; right-clicking one offers its suggestions,
 * "Add to dictionary" and "Ignore". On unless "Check spelling" is turned off
 * (the client setting `spell`). The person's own dictionary is the settings
 * spell.words.0 to .19, its words one to a line: _load reads them, and adding
 * a word writes them. */
enum { OCG_SPELL_WORDS_KEYS = 20 };
int  ocg_composer_pref_spell(void);
void ocg_composer_pref_spell_set(int v);
void ocg_composer_spell_load(const oca_model *m);
/* A right-click at (x, y): 1 when it was on an underlined word, whose menu is open. */
int  ocg_composer_spell_menu(ocg_window *hwnd, float x, float y);
void ocg_composer_spell_menu_run(ocg_window *hwnd, int cmd);
void ocg_composer_draft_sent_cid_set(uint64_t v);
ocg_wch *ocg_composer_draft_sent(void);
int ocg_composer_draft_dirty(void);
void ocg_composer_draft_dirty_set(int v);
uint64_t ocg_composer_draft_touch_ms(void);
void ocg_composer_draft_touch_ms_set(uint64_t v);
int ocg_composer_ws_active(void);
void ocg_composer_ws_active_set(int v);
ocg_rectf ocg_composer_attach_btn(void);
ocg_rectf *ocg_composer_attach_btn_ref(void);
void ocg_composer_attach_btn_set(ocg_rectf r);
ocg_rectf ocg_composer_send_btn(void);
void ocg_composer_send_btn_set(ocg_rectf r);
/* "Also send to #channel" (REQ-062): shown while the composer replies in a
 * thread, off by default, and off again after each send and in another thread. */
int ocg_composer_also_chan(void);
void ocg_composer_also_chan_set(int v);
ocg_rectf ocg_composer_also_btn(void);
ocg_rectf ocg_composer_sched_btn(void);
void ocg_composer_sched_btn_set(ocg_rectf r);
ocg_rectf ocg_composer_emoji_btn(void);
ocg_rectf *ocg_composer_emoji_btn_ref(void);
void ocg_composer_emoji_btn_set(ocg_rectf r);
ocg_rectf ocg_composer_at_btn(void);
ocg_rectf *ocg_composer_at_btn_ref(void);
void ocg_composer_at_btn_set(ocg_rectf r);
ocg_rectf ocg_composer_time_btn(void);
void ocg_composer_time_btn_set(ocg_rectf r);
/* The New message pane's own copies (REQ-229). */
ocg_rectf ocg_composer_nm_send(void);
void ocg_composer_nm_send_set(ocg_rectf r);
ocg_rectf ocg_composer_nm_sched(void);
void ocg_composer_nm_sched_set(ocg_rectf r);
ocg_rectf ocg_composer_nm_ed(void);
ocg_rectf ocg_composer_nm_attach(void);
ocg_rectf *ocg_composer_nm_attach_ref(void);
void ocg_composer_nm_attach_set(ocg_rectf r);
ocg_rectf ocg_composer_nm_emoji(void);
ocg_rectf *ocg_composer_nm_emoji_ref(void);
/* The New message pane's own copies (REQ-229). */
ocg_rectf ocg_composer_nm_at(void);
ocg_rectf *ocg_composer_nm_at_ref(void);
uint64_t ocg_composer_edit_msg(void);
void ocg_composer_edit_msg_set(uint64_t v);
ocg_rectf ocg_composer_preview_btn(void);
ocg_rectf *ocg_composer_fmt_btn(void);
int ocg_composer_fmt_hover(void);
void ocg_composer_fmt_hover_set(int v);
uint64_t ocg_composer_fmt_hover_since(void);
void ocg_composer_fmt_hover_since_set(uint64_t v);
int ocg_composer_act_hover(void);
void ocg_composer_act_hover_set(int v);
uint64_t ocg_composer_act_hover_since(void);
void ocg_composer_act_hover_since_set(uint64_t v);
/* Which half of the composer's send split-button the pointer is over:
 * 0 neither, 1 Send, 2 the "send later" dropdown. */
int ocg_composer_send_hover(void);
void ocg_composer_send_hover_set(int v);
/* What the composer holds is wrong, or not enough, to send: said AT the
 * composer, not in a toast across the window -- a hint about a ocg_field belongs on
 * that field. It stays until the next edit or another conversation, and is
 * spoken as it appears. */
char *ocg_composer_cmp_hint(void);
/* DIALOGS STACK. A dialog opened from another one returns to it when it closes,
 * whichever way it closes: Remove in the Workspaces dialog asks its question and
 * then the list is still there, one workspace shorter, where it was scrolled to,
 * so the next one can go too. It used to drop to the shell, and each removal was
 * a trip back through the menu.
 *
 * What is remembered is the opener's FLAG, and only for the dialogs that are
 * nothing but their flag -- the lists. A form, the status card and the schedule
 * card hold half-typed input in native controls that are collected when they
 * close, so they are not something that can be set aside and resumed, and they
 * are never pushed.
 *
 * Leaving is not closing. Anything that calls close_overlays() is going somewhere
 * else -- switching workspace, signing out, opening a conversation -- and empties
 * the stack, so a dialog is never handed back on top of a place it was not
 * opened from. modal_enter() is the one caller that is not leaving. */
#define OCG_COMPOSER_MODAL_STACK_MAX 4
int **ocg_composer_modal_stack(void);                  /* OCG_COMPOSER_MODAL_STACK_MAX of them, ocg_composer_n_modal_stack() set */
int ocg_composer_n_modal_stack(void);
void ocg_composer_n_modal_stack_set(int v);
/* WHO OWNS THE TEXT IN THE EDITOR. There is one editor and two kinds of author:
 * a conversation's draft and the New message pane's unaddressed one. This flag is
 * the answer, set when the text is taken and cleared when it is handed back, and
 * every write consults it. It is not `g_view == OCG_VIEW_NEWMSG`: the view changes at
 * 40 sites and changes BEFORE the text does, so a flush in between filed the
 * wrong body under the wrong key -- which is how an unaddressed message became a
 * draft of the channel you had just left. */
int ocg_composer_ed_is_newmsg(void);
void ocg_composer_ed_is_newmsg_set(int v);
/* The set a just-issued OPEN_GROUP_DM asked for, so the reply can be recognised
 * and selected. Separate from g_dm_pending, which holds a user id. */
uint64_t *ocg_composer_group_pending(void);
int ocg_composer_n_group_pending(void);
void ocg_composer_n_group_pending_set(int v);
ocg_wch *ocg_composer_ed(void);
int ocg_composer_ed_caret(void);
void ocg_composer_ed_caret_set(int v);
int ocg_composer_ed_anchor(void);
void ocg_composer_ed_anchor_set(int v);
int ocg_composer_ed_dragging(void);
ocg_rectf ocg_composer_ed_box(void);
void ocg_composer_ed_box_set(ocg_rectf r);
int ocg_composer_ed_comp_len(void);
ocg_ed_cardhit *ocg_composer_ed_chit(void);
int ocg_composer_n_ed_chit(void);
ocg_rectf *ocg_composer_pch_btn(void);
/* A screen recording (REQ-162): the screens and windows there are to record, the
 * one chosen (by id, since the list changes as windows come and go; "" is the
 * camera), the camera box's corner, whether the box is left out, and whether the
 * computer's sound is recorded. */
ocv_capture_device *ocg_composer_vm_screens(void);
int ocg_composer_vm_nscreens(void);
#define OCG_COMPOSER_VM_SRC_CAP 256
char *ocg_composer_vm_src(void);                    /* OCG_COMPOSER_VM_SRC_CAP bytes */
int ocg_composer_vm_corner(void);
void ocg_composer_vm_corner_set(int v);
int ocg_composer_vm_nocam(void);
void ocg_composer_vm_nocam_set(int v);
/* What each button is called, and its key if it has one: the tooltip says both
 * and the accessibility name says the first, from the one table, so the two
 * cannot drift. The chord is exactly as ed_key and the accelerators bind it — a
 * tooltip that teaches the shortcut retires itself. */
extern const char *const ocg_composer_fmt_name[OCG_FMT_COUNT];
int ocg_composer_sch_min(void);
void ocg_composer_sch_err_set(int v);
float ocg_composer_sch_tscroll(void);
void ocg_composer_sch_tscroll_set(float v);
ocg_rectf ocg_composer_sch_prev(void);
ocg_rectf ocg_composer_sch_next(void);
ocg_rectf ocg_composer_sch_tlist(void);
ocg_calday *ocg_composer_sch_days(void);
int ocg_composer_n_sch_days(void);
ocg_sch_times *ocg_composer_sch_times(void);
int ocg_composer_n_sch_times(void);
extern const char *const ocg_composer_sch_months[12];
int ocg_composer_pc_mode(void);
int ocg_composer_pc_n(void);
ocg_rectf ocg_composer_pc_qrect(void);
ocg_rectf *ocg_composer_pc_orect(void);
ocg_rectf ocg_composer_pc_trect(void);
ocg_calday *ocg_composer_pc_days(void);
int ocg_composer_n_pc_days(void);
int ocg_composer_te_mode(void);
oca_table *ocg_composer_te_t(void);
float ocg_composer_te_sx(void);
void ocg_composer_te_sx_set(float v);
float ocg_composer_te_sy(void);
void ocg_composer_te_sy_set(float v);
float ocg_composer_te_sxmax(void);
float ocg_composer_te_symax(void);
ocg_rectf ocg_composer_te_view(void);
ocg_rectf (*ocg_composer_te_align(void))[3];
ocg_rectf *ocg_composer_te_rmcol(void);
ocg_te_cellhit *ocg_composer_te_cells(void);
int ocg_composer_n_te_cells(void);
ocg_te_rowhit *ocg_composer_te_rmrow(void);
int ocg_composer_n_te_rmrow(void);
/* ---- the target picker (REQ-229) -------------------------------------------
 * A first-class control, not a dropdown welded to one pane: chips for what you
 * have chosen, a type-ahead over PEOPLE AND CHANNELS together, and a list you
 * drive with the keyboard. Written with its own state and its own hit-boxes so
 * the palette and the invite dialog can adopt it rather than growing a third
 * near-copy of "search a list and pick something".
 *
 * Its data comes from oca_complete_targets() in the shared core, so the TUI gets
 * the same answers when its turn comes — the reason the ranking lives there and
 * not here. */
/* A message goes to at most 8 people; a group takes up to 32 at a time. */
ocg_tgt_chip *ocg_composer_tgt_chip(void);
int ocg_composer_n_tgt_chip(void);
void ocg_composer_n_tgt_chip_set(int v);
ocg_tfield *ocg_composer_tgt_q(void);
/* One chip per Backspace PRESS: an auto-repeat used to walk the whole list. */
void ocg_composer_tgt_chip_armed_set(int v);
float ocg_composer_tgt_qx(void);
int ocg_composer_tgt_top(void);
void ocg_composer_tgt_top_set(int v);
ocg_rectf ocg_composer_tgt_list(void);
oca_target *ocg_composer_tgt(void);
int ocg_composer_n_tgt(void);
ocg_rectf *ocg_composer_tgt_rows(void);
ocg_rectf *ocg_composer_tgt_chip_x(void);
ocg_rectf ocg_composer_tgt_box(void);
/* ---- New message (REQ-229) -------------------------------------------------
 * A PANE in the main area, not a modal over the app. The old picker asked who
 * first and let you write second, which is backwards: you know what you want to
 * say before you know it is a group DM. This is Slack's shape — address and
 * compose in one place, send resolves the conversation — and it is a real view
 * so it keeps the sidebar, survives a resize, and cannot be dismissed by a
 * stray click the way a card can.
 *
 * The composer is THE composer: ed_draw() binds the ocg_field to whatever rect it
 * is drawn into, so this pane borrows the same editor, undo stack, IME handling
 * and formatting toolbar rather than growing a second one that would drift. */
int ocg_composer_nm_to_focus(void);
void ocg_composer_nm_to_focus_set(int v);
/* End-to-end encrypted (PRIVATE-DM.md): a box offered when the message is for
 * one person; ticked, the send starts an encrypted DM with them instead. */
int ocg_composer_nm_e2e(void);
void ocg_composer_nm_e2e_set(int v);
ocg_rectf ocg_composer_nm_e2e_r(void);
uint64_t ocg_composer_nm_wait_uid(void);
void ocg_composer_nm_wait_uid_set(uint64_t v);
char *ocg_composer_nm_pending(void);
void ocg_composer_nm_pending_set(char *v);
uint64_t ocg_composer_nm_pending_at(void);
uint64_t ocg_composer_nm_pending_when(void);
void ocg_composer_nm_pending_when_set(uint64_t v);
int ocg_composer_dict_hold(void);
/* The recording quality, as a height: 360, 720 or 1080. Synced with the prefs. */
int ocg_composer_vm_quality(void);
void ocg_composer_vm_quality_set(int v);
ocg_rectf ocg_composer_video_btn(void);
/* An audio clip played in its message (REQ-273): a press on its play button
 * (seek < 0) or along its scrubber (seek 0..1); the tick that tells msgtext
 * what it is doing; stopping it. */
/* What the box held was sent: it, and the conversation's draft, are emptied. */
void ocg_composer_sent_clear(void);
void ocg_composer_clip_press(uint64_t aid, float seek);
void ocg_composer_clip_tick(void);
void ocg_composer_clip_stop(void);
ocg_rectf ocg_composer_audio_btn(void);
ocg_rectf *ocg_composer_audio_btn_ref(void);
void ocg_composer_audio_btn_set(ocg_rectf r);
ocg_rectf *ocg_composer_video_btn_ref(void);
void ocg_composer_video_btn_set(ocg_rectf r);
/* Voice input (REQ-296-300, ARCH-112): the microphone button (hold to talk), the
 * free-talk toggle, and the session while one is open. */
ocg_rectf ocg_composer_mic_btn(void);
ocg_rectf *ocg_composer_mic_btn_ref(void);
void ocg_composer_mic_btn_set(ocg_rectf r);
/* Voice input (REQ-296-300, ARCH-112): the microphone button (hold to talk), the
 * free-talk toggle, and the session while one is open. */
ocg_rectf ocg_composer_freetalk_btn(void);
ocg_rectf *ocg_composer_freetalk_btn_ref(void);
void ocg_composer_freetalk_btn_set(ocg_rectf r);
ocvo_dictate *ocg_composer_dict(void);
void ocg_composer_dict_set(ocvo_dictate *v);
ocg_rectf ocg_composer_vm_close_rect(void);
ocg_vm_btns *ocg_composer_vm_btns(void);
int ocg_composer_n_vm_btns(void);
/* The text a long paste brought, held while the person is asked whether to
 * make it a snippet; declined, it is pasted as it would have been. */
char *ocg_composer_snip_paste(void);
void ocg_composer_snip_paste_set(char *v);
int ocg_composer_unread_count(void);
void ocg_composer_unread_count_set(int v);
/* The picker's Add and Cancel, while it is open. */
ocg_rectf ocg_composer_mem_pick_add(void);
void ocg_composer_mem_pick_add_set(ocg_rectf r);
/* The picker's Add and Cancel, while it is open. */
ocg_rectf ocg_composer_mem_pick_cancel(void);
void ocg_composer_mem_pick_cancel_set(ocg_rectf r);
void ocg_composer_bc_confirmed_set(int v);
ocg_bc_held *ocg_composer_bc_conf(void);
int ocg_composer_bc_conf_path(void);
uint64_t ocg_composer_grp_sel(void);
void ocg_composer_grp_sel_set(uint64_t v);
ocg_rectf ocg_composer_grp_add_btn(void);
void ocg_composer_grp_add_btn_set(ocg_rectf r);
int ocg_composer_tgt_host(void);
int ocg_composer_grp_pick_focus(void);
void ocg_composer_grp_pick_focus_set(int v);
int ocg_composer_mem_mode(void);
uint64_t ocg_composer_mem_mode_cid(void);
int ocg_composer_chan_pick_focus(void);
void ocg_composer_chan_pick_focus_set(int v);
int ocg_composer_pch_open(void);
int ocg_composer_n_ac(void);
void ocg_composer_n_ac_set(int v);
void ocg_composer_ac_sel_set(int v);
ocg_rectf *ocg_composer_ac_rows(void);
ocg_rectf ocg_composer_ac_panel(void);
ocg_ftray_chip *ocg_composer_ftray(void);
int ocg_composer_n_ftray(void);

void ocg_composer_hint(const char *text, int is_error);
void ocg_composer_draft_flush(uint64_t cid);
/* Put `cid`'s stored draft in the composer, or clear it. */
void ocg_composer_draft_restore(uint64_t cid);
/* A held send goes on (ocg_composer_bc_gate, REQ-221), through the path it came from,
 * which checks it again: now with its conversation's member list, or past
 * the confirmation. Text from a box, or a poll's card, goes only if it still
 * holds it, where it was written; changed, or another conversation's, the
 * hold is dropped and the next send judges what is there. Text in no box goes
 * where it was going, in the workspace it was written in. Takes the text. */
void ocg_composer_bc_resume(int path, ocg_bc_held h);
/* The broadcast confirmation said no to (REQ-221): the send it held is not
 * made. Its text stays where it was written -- the box, or the poll's card,
 * which comes back -- and the pane's text for a conversation it opened, in no
 * box, is put back in one (bc_opened_back). */
void ocg_composer_bc_unconfirmed(void);
/* Once a tick: each send waiting on its channel's member list goes on when
 * the list is in. */
void ocg_composer_bc_tick(void);
void ocg_composer_ed_invalidate_layout(void);
void ocg_composer_ed_mode_changed(void);
/* Is `c` in the range the slots use? Text from outside never carries one: a
 * code point there, typed or pasted, is replaced on the way in (ed_tab_clean). */
int ocg_composer_ed_tab_reserved(ocg_wch c);
/* The table a character stands for; NULL for any other character. */
const oca_table *ocg_composer_ed_tab_at(ocg_wch c);
char *ocg_composer_ed_md_all(void);
int  ocg_composer_ed_len(void);
/* The composer has the keyboard only when nothing in front of it does. In the
 * New message pane the To: ocg_field takes every character while it is focused, so
 * the editor must not draw a caret there: a caret in the body while the letters
 * land in the address line is the ocg_field lying about where you are typing. */
int  ocg_composer_ed_focused(void);
/* Put a body in the ocg_field as the author is to see it: each table a card
 * (MARKDOWN.md §6). Editing a sent message and restoring a draft come here. */
void ocg_composer_ed_set_md(const char *u8);
void ocg_composer_ed_clear(void);
void ocg_composer_ed_insert(const ocg_wch *s);
void ocg_composer_ed_select_all(void);
/* One entry point for both the toolbar and the chords, so they cannot drift. */
void ocg_composer_ed_format(int what);
void ocg_composer_ed_focus(ocg_window *hwnd);
void ocg_composer_ed_caret_kill(void);
/* Text into the ocg_field at the caret, as a paste puts it: newlines kept -- a
 * pasted paragraph is a paragraph -- but a lone CR from a CRLF pair would draw
 * as a stray glyph, so the pair collapses to one LF. */
void ocg_composer_ed_paste_text(const char *src);
/* Image is offered wherever an attachment can go -- a conversation, not the
 * New message pane -- whether or not the clipboard holds a picture: a sheet in
 * a browser puts none there, so the picture is drawn here (table_png). */
int ocg_composer_pastechoice_offered(int k);
/* Paste as `k`. Table prefers the clipboard's HTML when it holds the same
 * rows and columns as the text, which keeps a cell's links and bold; the text
 * is the answer otherwise. */
void ocg_composer_pastechoice_pick(ocg_window *hwnd, int k);
/* Keys while it is up: Enter takes the choice in focus, Esc pastes nothing,
 * Tab and the arrows move along. Any other key dismisses it and goes on to the
 * field. Returns 1 when the key was the chooser's. */
int ocg_composer_pastechoice_key(ocg_window *hwnd, int vk);
/* A press while it is up: a choice, or anywhere else, which dismisses it and
 * is then whatever it would have been. Returns 1 when it took the press. */
int ocg_composer_pastechoice_click(ocg_window *hwnd, float x, float y);
/* Above the caret, as a menu would open from the field; below it when there is
 * no room above. */
void ocg_composer_draw_pastechoice(ocg_gfx *rt, float W, float H);
/* Ask for a snippet's title and language, then post `text` as one into the
 * open conversation, where a file would go. */
void ocg_composer_snippet_compose(ocg_window *hwnd, const char *text);
/* Edit message `mid`'s snippet `aid`, the person's own: its title, language
 * and text, or, for a long one, its text replaced by the clipboard's. */
void ocg_composer_snippet_edit(ocg_window *hwnd, uint64_t mid, uint64_t aid);
/* Open the editor: a new table when `ch` is 0, else a copy of that card's. Not
 * through ocg_ui_modal_enter: that closes the overlays, the open thread among them,
 * and a reply being written in a thread would then go to the channel instead.
 * The editor is the composer's own dialog, and leaves where you are alone. */
void ocg_composer_te_open(ocg_window *hwnd, ocg_wch ch);
/* ocg_ui_modal_finish's: the ocg_field goes, the copy is dropped, and the keys go back to
 * the message. */
void ocg_composer_te_closed(void);
/* Insert / Save. The trailing rows nobody typed in (Enter after the last row
 * adds one) are dropped; a table with nothing in it, or one too large for a
 * message, is refused with the reason under the grid. Returns 1 when the card
 * went into the ocg_field and the editor closed. */
int ocg_composer_te_submit(void);
float ocg_composer_te_body_h(void);
void ocg_composer_draw_table_editor(ocg_gfx *rt, ocg_rectf body);
/* A click on the card. Every control gives the keys back to the cell field,
 * which the press outside it took. Returns 1 for any click inside the card. */
int ocg_composer_te_click(ocg_window *hwnd, int x, int y);
ocg_rectf ocg_composer_te_control_rect(uint64_t a);
/* Anything that CHANGED the text: re-measure the box, refresh the completion
 * popover and repaint. One place, so no key handler can forget a step. */
void ocg_composer_ed_changed(ocg_window *hwnd);
int ocg_composer_ed_char(ocg_window *hwnd, ocg_wch ch);
/* A virtual key. Returns 1 when consumed. */
int ocg_composer_ed_key(ocg_window *hwnd, int vk);
/* Remove a card, and the line break that kept it on its own line, as one edit
 * that undo takes back. */
int ocg_composer_ed_card_remove(ocg_window *hwnd, ocg_wch ch);
int ocg_composer_ed_mouse_down(ocg_window *hwnd, float x, float y);
void ocg_composer_ed_mouse_move(ocg_window *hwnd, float x, float y);
void ocg_composer_ed_mouse_up(void);
int ocg_composer_ed_select_word(ocg_window *hwnd, float x, float y);
/* An IME composition in progress (SDL_EVENT_TEXT_EDITING): `comp` is the text
 * being composed, empty when it ended; the committed text arrives as ordinary
 * text input. ocg_composer_ed_focused(), not ocg_field_ed_focus(): with the New message pane's To:
 * ocg_field focused the composition belongs to that field. */
int ocg_composer_ed_ime(ocg_window *hwnd, const char *comp);
/* The send-later menu (REQ-224). One builder, called by the chevron's click and
 * by an automation invoke, because two copies of a menu's items are two things
 * to keep in step — and the automation route exists to exercise the real one. */
void ocg_composer_sched_menu_open(float x, float y);
/* How many named drafts (REQ-223) the conversation on screen keeps, when its
 * own composer is the one in use (not a thread, New message or an encrypted
 * DM); 0 otherwise. The send button's menu offers them. */
int  ocg_composer_named_here(void);
void ocg_composer_ac_close(void);
/* Composer autocomplete. The candidate list is rebuilt from the text up
 * to the caret on every change; the popover renders above the composer and the
 * composer's key handling takes the navigation keys while it is open. */
void ocg_composer_ac_rebuild(void);
/* Replace the trailing token with the selected candidate, plus a trailing space
 * so the next word starts cleanly. */
void ocg_composer_ac_accept(void);
/* Hand the composer's text to the daemon's queue instead of sending it now
 * (REQ-224, ARCH-102). The body leaves the ocg_field exactly as a send would take
 * it, so what arrives later is what you wrote. */
void ocg_composer_sched_menu_run(ocg_window *hwnd, int cmd);
/* Hand the composer's text to the schedule at `at`. Shared by the presets and the
 * custom card, so a message scheduled either way leaves the composer, its draft
 * and the toast in the same state. */
void ocg_composer_sched_at(ocg_window *hwnd, uint64_t at);
void ocg_composer_send(void);
/* Into or out of Preview. Out puts the keys back in the field, whose caret and
 * selection were never moved. */
void ocg_composer_preview_set(ocg_window *hwnd, int on);
void ocg_composer_begin_edit(const oca_msg *msg);
/* The composer's cue text, derived from the open conversation.
 *
 * A pure function of the model, deliberately: it was a cached global set only
 * from ocg_composer_layout_composer, which does not run on a channel switch — so the cue kept
 * the PREVIOUS conversation's name ("Message bob" while you were reading alice)
 * until something unrelated forced a relayout. Caching a derived string means
 * every site that changes the inputs has to remember to refresh it, and one
 * never did. Computed where it is used, it cannot be stale anywhere. */
void ocg_composer_cue(const oca_model *m, char *out, size_t cap);
/* The composer's keys (ocg_composer_ed_key): Enter sends and Shift+Enter inserts a newline,
 * or, with the Enter preference set to a new line, Enter inserts one and
 * Ctrl+Enter sends.
 * While the autocomplete popover is open it takes Up/Down/Tab/Enter/Esc first — Enter
 * accepting a candidate rather than sending is what makes the popover feel like
 * part of the composer instead of a thing floating over it. */


/* Recompute the composer's height from what is actually in it. ocg_composer_ed_lines
 * counts WRAPPED lines, so a long single paragraph grows the box too — which
 * is the case that made the old fixed height worst. Returns 1 when the height
 * changed, so the caller can re-lay-out rather than doing it on every
 * keystroke. */
int ocg_composer_remeasure(void);
/* Size the box to its text, however the text got there. Typing re-measures
 * through ocg_composer_ed_changed, but text can also arrive by being SET -- a draft restored
 * when the client starts or a conversation opens -- and before the first layout
 * the width is a guess, so a measure can be right for the guess and wrong for the
 * field. Twice at most: measuring can move the field, and the second measure is at
 * the width the first laid out. Returns 1 if anything moved. */
int ocg_composer_refit(ocg_window *hwnd);
void ocg_composer_layout_composer(ocg_window *hwnd);
void ocg_composer_vm_tex_drop(void);
/* Close the microphone. `send_rest` 1 sends what was being said (let go, turned
 * off); 0 drops it (left the conversation). */
void ocg_composer_dict_stop(ocg_window *hwnd, int send_rest);
/* A client is about to be stopped: a session sending through it goes first. */
void ocg_composer_dict_forget(oca_client *c);
void ocg_composer_dict_ptt_down(ocg_window *hwnd, int by);
/* Let go: only what pressed it may release it, so a mouse-up does not end a
 * hold the keyboard started. */
void ocg_composer_dict_ptt_up(ocg_window *hwnd, int by);
void ocg_composer_dict_freetalk_toggle(ocg_window *hwnd);
/* Once a frame: end the session when its conversation is no longer on screen,
 * say what the daemon refused, and put push-to-talk words into the composer they
 * were spoken into -- each piece one undo step. */
void ocg_composer_dict_tick(ocg_window *hwnd, const oca_model *m);
/* Close everything: the camera and microphone are released here, at once
 * (REQ-166), and an unsent take is freed. */
void ocg_composer_vm_close(ocg_window *hwnd);
void ocg_composer_rec_open_devices(ocg_window *hwnd);
void ocg_composer_vm_open_player(ocg_window *hwnd, const oca_attachment *at);
/* A fetched attachment arrived. Returns 1 if it was the video being opened. */
int ocg_composer_vm_take_bytes(uint64_t id, uint8_t *d, size_t n);
/* The fetch of `id` ended with nothing: 1 when it was the video or clip being opened, which says so. */
int ocg_composer_vm_missed(uint64_t id);
/* Reopen the recorder after a choice on the card changed what it records. */
void ocg_composer_vm_reopen(ocg_window *hwnd);
/* A device chosen from a dropdown: reopen the recorder on it. */
void ocg_composer_vm_pick_device(ocg_window *hwnd, int camera, int ix);
void ocg_composer_vm_command(ocg_window *hwnd, int cmd);
/* Per tick: advance the recording card, and report how a send went. */
void ocg_composer_vm_tick(ocg_window *hwnd, const oca_model *m);
void ocg_composer_draw_video_overlay(ocg_gfx *rt, const oca_model *m, float W, float H);
/* Clicks while the overlay is up: always consumed. */
int ocg_composer_vm_click(ocg_window *hwnd, int x, int y);
int ocg_composer_vm_key(ocg_window *hwnd, int wp);
/* Where the RichEdit used to be created. Nothing to create: the composer is part of
 * the scene. It still needs the focus at startup, because typing into the
 * conversation without clicking first is the whole point of a chat client. */
void ocg_composer_create(ocg_window *parent);
/* Save compatible copy (ARCH-135): the daemon's H.264 + MP3 copy of a video
 * message, offered under the video's name with "-compatible". It is queued
 * and tracked as a download, so the web client hands the finished file to the
 * browser's download the same way (ocg_plat_file_saved). */
void ocg_composer_export_video(ocg_window *hwnd, uint64_t attachment_id, const char *filename);
/* Pick local files for the selected conversation's upload tray. Several at once:
 * the dialog then answers with the folder, then each name, each NUL-ended. */
void ocg_composer_upload_file(ocg_window *hwnd);
/* A clipboard: the board's outline, its clip on top, two lines of what is on
 * it. Drawn in lines, as the formatting icons are, so it is crisp at every
 * DPI and reads at twelve pixels. */
void ocg_composer_draw_clipboard_icon(ocg_gfx *rt, ocg_rectf b, uint32_t c);
/* The rect each action button was last drawn at; empty when it is not drawn. */
ocg_rectf ocg_composer_act_rect(int i);
/* Is there something the send split-button can act on? BOTH halves are gated on
 * the same answer — Send and Send later differ in when the message leaves, not
 * in what makes one possible — and three places ask (the painter, the click
 * handler, the accessibility name). One function, so a disabled-looking button
 * cannot also be a live one. An archived channel is read-only (REQ-035): the
 * daemon refuses the send regardless, this is so you can see why first. */
int ocg_composer_ready(void);
/* Insert a time (MARKDOWN.md §1c): the same date and time card, in this
 * person's own zone, opened on the next half hour; any day may be picked, and
 * Insert puts the moment's token at the caret. */
void ocg_composer_time_insert_open(ocg_window *hwnd);
/* The token for the moment the card shows, at the caret. */
void ocg_composer_time_insert_commit(ocg_window *hwnd, uint64_t at);
float ocg_composer_sched_custom_body_h(void);
void ocg_composer_draw_sched_custom(ocg_gfx *rt, ocg_rectf body);
/* A click on the card. Returns 1 for any click inside it. */
int ocg_composer_sched_custom_click(ocg_window *hwnd, int x, int y);
/* The poll being changed, as the model holds it now; NULL for a new one. */
const oca_poll_view *ocg_composer_pc_poll(void);
void ocg_composer_pc_fields_hide(void);
/* Open the card: a new poll in conversation `cid` when `mid` is 0, else poll
 * `mid` there, which only its author may change. */
void ocg_composer_poll_compose_open(ocg_window *hwnd, uint64_t cid, uint64_t mid);
float ocg_composer_poll_compose_body_h(void);
void ocg_composer_draw_poll_compose(ocg_gfx *rt, ocg_rectf body);
/* A click on the card. Returns 1 for any click inside it. */
int ocg_composer_poll_compose_click(ocg_window *hwnd, int x, int y);
ocg_rectf ocg_composer_pc_control_rect(uint64_t c);
/* Control `c`'s id and name; 0 when it is not on the card. */
int ocg_composer_pc_control_name(int c, char *aid, size_t acap, char *nm, size_t ncap);
/* Post poll / Save. Checked here, where each refusal can be said at its field,
 * before the core's own check (oca_client_post_poll), which can only say no.
 * Returns 1 when something was sent and the card closed. Also run with the
 * card under the broadcast confirmation, once that says Send (ocg_composer_bc_resume):
 * posted, the card does not come back; refused, it does, with the reason. */
int ocg_composer_poll_compose_submit(void);
/* Close poll now: the deadline moved to this moment, the rest as it stands. */
int ocg_composer_poll_compose_close_now(void);
void ocg_composer_tgt_clear(void);
/* The recipients are half of an unaddressed draft, so changing them makes it
 * unsaved -- only typing used to, which meant choosing three people and leaving
 * saved nothing at all. */
void ocg_composer_tgt_touch(void);
/* Whether `s` holds `needle`, ignoring case; an empty needle is in anything. */
int ocg_composer_tgt_ci_has(const char *s, const char *needle);
void ocg_composer_tgt_rebuild(void);
void ocg_composer_tgt_accept(int i);
/* Draw the field. Returns its height: the chips WRAP, so the ocg_field grows with
 * what is in it rather than running its contents out past its own border.
 *
 * Every metric here is scaled. Half of them were raw pixels inside a box that was
 * itself a raw 38, so the parts moved against each other as the text size changed
 * — the chip got shorter as its label got bigger. */
float ocg_composer_tgt_draw(ocg_gfx *rt, ocg_rectf box, int focused);
/* The suggestion list, drawn AFTER the composer so it floats over it — like the
 * composer's own autocomplete, and unlike the version that pushed the message box
 * (and everything you had written in it) down the pane on every keystroke. */
void ocg_composer_tgt_list_draw(ocg_gfx *rt, const oca_model *m, float top, float bottom, int focused);
/* The group's picker: armed when a group's members are opened, and let go
 * when they close. Taking it from New message writes that pane's draft first,
 * as every other way out of the pane does. */
void ocg_composer_grp_pick_arm(void);
void ocg_composer_grp_pick_close(void);
int ocg_composer_grp_pick_chosen(void);
int ocg_composer_tgt_n_chosen(void);
/* Add the chosen people. 1 if there was anyone to add. */
int ocg_composer_grp_pick_commit(void);
/* A click on the group's picker, its list or its Add. 1 if it was one. */
int ocg_composer_grp_pick_click(int x, int y);
/* The members pane's modes. Adding takes the picker for the channel, as a
 * group's people view does for the group, writing New message's draft first;
 * leaving the mode lets it go. */
void ocg_composer_mem_mode_set(int mode, uint64_t cid);
/* The channel's picker is on screen and still the channel's. */
int ocg_composer_chan_pick_live(void);
/* Invite the chosen people, and close the picker. 1 if there was anyone. */
int ocg_composer_chan_pick_commit(void);
/* A click on the channel's picker, its list, or its Add or Cancel. */
int ocg_composer_chan_pick_click(int x, int y);
void ocg_composer_draw_newmsg(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* The pane's own draft (REQ-229, ARCH-101 as amended): channel 0, recipients
 * carried beside it. Written on the same debounce a conversation's draft uses,
 * so closing the pane — or the app — does not lose what you wrote before you
 * had decided who it was for. */
void ocg_composer_newmsg_flush(void);
/* Take the editor for the pane: the conversation's draft is written first, then
 * the pane's own text is put in. */
void ocg_composer_nm_editor_take(void);
/* Hand it back: the pane's draft is written, then the conversation's text
 * returns -- otherwise the message you were addressing stays in the composer of
 * whatever you switched to, ready to be sent there by the next Enter. */
void ocg_composer_nm_editor_release(void);
/* Coming back to the pane picks up what was left in it — the words AND the
 * people. Restoring only the words left a draft that could not be sent without
 * remembering, unaided, who it had been for. */
void ocg_composer_newmsg_restore(void);
/* Start a new message: the New message view, with its To ocg_field taking the keys.
 * One function for every door to it (the channel header's compose button, the DM
 * list's pencil, the Drafts pane's New) so they cannot come to mean different
 * things. */
void ocg_composer_open_new_message(ocg_window *hwnd);
/* Whether New message has someone to send to, and words or a file to send. */
int  ocg_composer_nm_ready(void);
/* Resolve the chips into a conversation and post. A channel goes straight
 * there; people need a DM opened first, which is asynchronous — so the body is
 * held and sent when the channel arrives (the tick watches for it). */
/* now, or then. `at` is 0 for a send and a wall-clock ms for a schedule. */
void ocg_composer_newmsg_deliver(uint64_t cid, const char *body, uint64_t at);
/* Send the pane's message, or -- when `at` is non-zero -- schedule it for then.
 * Both need the same conversation, and when that conversation does not exist yet
 * both wait for the daemon to create it (REQ-224, REQ-229). */
void ocg_composer_newmsg_email_tick(const oca_model *m);   /* the conversation by email asked for has come: open it */
void ocg_composer_newmsg_send_at(ocg_window *hwnd, uint64_t at);
/* A reply typed into a notification, into the channel it is about: checked as
 * a send from that channel's composer is (ocg_composer_bc_gate, REQ-221). */
void ocg_composer_toast_reply_send(uint64_t cid, const char *text);
/* The candidate popover, anchored to the composer's top edge and growing
 * upwards. Drawn last so it sits over the transcript. */
void ocg_composer_draw_autocomplete(ocg_gfx *rt, float x0, float w, float h);
/* The one broadcast check every send path makes before its text goes to
 * `cid` (REQ-221; oca_model_broadcast_check): 1 to send now, 0 when the send
 * is held. One that will notify nobody is said and sent. One that will notify
 * a channel the workspace calls large is held for the confirmation, and goes
 * from ocg_dispatch_confirm_run. One whose answer is the channel's size, when the member
 * list this client holds is another channel's or still loading, is held while
 * the list is asked for: judged from the wrong list, the note said a
 * broadcast that notifies would not, or the confirmation asked in a small
 * channel. ocg_composer_bc_tick sends it once the list is in. Asked for on each such send,
 * as the terminal client does, so a load that never finished is not waited on
 * for good. A new send on a path replaces the one it held. */
int ocg_composer_bc_gate(int path, uint64_t cid, uint64_t at, const char *text);
/* The sends whose text is in a box: another conversation puts other text
 * there, and a send waiting on the one left is dropped with it. */
void ocg_composer_bc_drop_box(void);
/* Is chip `c` in the conversation on screen? */
int ocg_composer_ftray_here(const ocg_ftray_chip *c);
/* A message that did not go, its text back: into the box when it is the one of
 * that conversation, or of its thread `root`, and empty; otherwise as its
 * draft, unless it already has one. */
void ocg_composer_text_back(ocg_window *hwnd, oca_client *cl, uint64_t cid, uint64_t root, const char *t);
/* New message's held files (composer.priv.h, ocg_composer_ftray_nm_hold). */
void ocg_composer_ftray_nm_opened(uint64_t cid);
void ocg_composer_ftray_nm_back(uint64_t held, uint64_t to);
/* Add a local file (UTF-8 path) to the tray of the open conversation, or of New
 * message once someone is chosen. */
void ocg_composer_ftray_add(ocg_window *hwnd, const char *path);
/* The chip's × : a waiting file leaves the tray; a file on its way cancels its
 * whole post, since a message is posted whole or not at all, and the rest of
 * that post's files wait again. */
void ocg_composer_ftray_remove(ocg_window *hwnd, int i);
/* A post's state, for one of its chips: 0 waiting its turn, 1 moving, 2 sent. */
int ocg_composer_ftray_state(const oca_model *m, const ocg_ftray_chip *c, float *frac);
/* Once a frame: follow each post by its tag, ease the bars, retire what landed,
 * and give back what failed. */
void ocg_composer_ftray_tick(ocg_window *hwnd);
/* A workspace going away takes its chips and posts with it. */
void ocg_composer_ftray_forget(oca_client *cl);
/* A press on a chip's × . Returns 1 if it took the click. */
int ocg_composer_ftray_click(ocg_window *hwnd, float x, float y);
/* Ask for the description of the image chip `i` (its "Add description"). */
void ocg_composer_ftray_describe(ocg_window *hwnd, int i);
/* Whether chip `c` is an image, which alone carries a description. */
int ocg_composer_ftray_is_image(const ocg_ftray_chip *c);
/* The reminder under the tray, or NULL when there is nothing to remind of. */
const char *ocg_composer_ftray_reminder(void);
ocg_rectf ocg_composer_ftray_reminder_rect(void);

/* Hold the people picker's list back until something is typed (1), or not. */
void ocg_composer_tgt_quiet_set(int v);

/* A DM's waiting proposal to become a private channel, above the composer,
 * with Agree and Decline, or Withdraw for its proposer; and their clicks. */
void ocg_composer_dmconv_draw(ocg_gfx *rt);
int  ocg_composer_dmconv_click(float x, float y);
/* A message only you see (chat.postEphemeral), above the composer, until put away. */
void ocg_composer_ephemeral_draw(ocg_gfx *rt);
int  ocg_composer_ephemeral_click(float x, float y);
/* The option's words: the channel by name, or "this conversation" for a DM. */
void ocg_composer_also_label(const oca_model *m, char *out, size_t cap);
void ocg_composer_draw_composer(ocg_gfx *rt, float x0, float w, float h);

#endif /* OCG_COMPOSER_H */
