/* Keyboard shortcuts: the table, their dispatch, and the shortcuts page. */

#include "ocg/split.h"
#include "ocg/shortcuts.h"
#include "ocg/activity.h"
#include "ocg/admin.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/jumpcal.h"
#include "ocg/menu.h"
#include "ocg/messagemenu.h"
#include "ocg/msgtext.h"
#include "ocg/palette.h"
#include "ocg/prefs.h"
#include "ocg/search.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "ocg/voice.h"
#include "ocg/workspaces.h"

/* ---- shortcuts: one table, dispatched from on_event -----------------------
 *
 * Named SHORTCUTS, not ACCEL: windows.h already defines an ACCEL struct for
 * accelerator tables.
 *
 * This table drives BOTH the sheet (Ctrl+/) and the keys themselves, which the
 * previous version only claimed: the sheet was a display list, while the handlers
 * lived in three separate window procs — and so the sheet advertised chords that
 * did not work.
 *
 * They did not work because they were handled in the MAIN window's WM_KEYDOWN,
 * and the main window almost never has focus: the composer does. A native child
 * consumes what it does not recognise, so Ctrl+K, Ctrl+F and Ctrl+/ were dead
 * whenever the cursor was in the message box — which is to say, always. The find
 * box, search box, palette box, picker and sign-in fields were the same black
 * hole, each having had to re-implement any chord it wanted to let through.
 *
 * So dispatch happens in on_event, before the key reaches any ocg_field or handler.
 * Focus stops being part of the question. Rows with ACC_NONE are documentation for
 * behaviour that is inherently focus-specific — Enter sends only in the composer,
 * Esc means something different in each surface — and those stay in their handlers.
 */
enum { ACC_NONE = 0, ACC_PALETTE, ACC_SEARCH, ACC_KEYS,
       ACC_NAV_PREV, ACC_NAV_NEXT, ACC_NAV_PREV_UNREAD, ACC_NAV_NEXT_UNREAD,
       ACC_FOCUS, ACC_PREFS, ACC_LISTEN, ACC_PTT, ACC_FREETALK, ACC_QUIT, ACC_CALL_MUTE, ACC_CALL_SHARE, ACC_CALL_HAND,
       ACC_MARK_ALL_READ, ACC_TOAST_ACTION, ACC_HIST_BACK, ACC_HIST_FWD, ACC_PREVIEW, ACC_JUMP_DATE,
       ACC_NEW_CALL, ACC_REACT_LAST, ACC_HIST_LIST };

#define AM_CTRL  1u

#define AM_ALT   2u

#define AM_SHIFT 4u

typedef struct {
    uint8_t  mods;        /* AM_* mask; 0 = no modifier */
    uint16_t vk;          /* 0 for a documentation-only row */
    uint8_t  action;      /* ACC_* ; ACC_NONE = documentation only */
    const char *keys, *what;
} shortcuts_entry;

/* Single keys on the message the keyboard is on: a letter, the message-menu
 * command it runs. `e`, `r` and `t` are the terminal client's letters for the
 * same actions, and `m` is Remind me in both. Upper case is the same key. */
typedef struct { int key; int cmd; } kb_msg_keys;

static ocg_rows g_rows[OCG_SHORTCUTS_ROWS_MAX];

static int g_n_rows;

static const shortcuts_entry g_shortcuts[] = {
    /* The composer's two rows. Their keys follow the Enter preference, so the
     * sheet shows them through compose_key_label(), not from here. */
    { 0,                  0,          ACC_NONE,  "Enter",              "Send the message" },
    { 0,                  0,          ACC_NONE,  "Shift+Enter",        "New line" },
    /* Formatting. Display-only rows: the keys are dispatched inside the
     * composer (ocg_composer_ed_key), not by ocg_shortcuts_accel_dispatch, because they mean nothing when
     * the ocg_field does not have focus — but somebody looking for them looks here. */
    { 0,                  0,          ACC_NONE,  "Ctrl+B / Ctrl+I",    "Bold / italic the selection" },
    { 0,                  0,          ACC_NONE,  "Ctrl+Shift+X / C",   "Strikethrough / code" },
    { 0,                  0,          ACC_NONE,  "Ctrl+Shift+7/8/9",   "Numbered list / bulleted list / blockquote" },
    { 0,                  0,          ACC_NONE,  "Esc",                "Close the open pane, popover or picker" },
    { 0,                  0,          ACC_NONE,  "Tab",                "Insert the highlighted completion" },
    { 0,                  0,          ACC_NONE,  "Up / Down",          "Move through completions" },
    { 0,                  0,          ACC_NONE,  "Up (in an empty message box)", "Edit your last message" },
    { 0,                  0,          ACC_NONE,  "Ctrl+Z (in an empty message box)", "Delete your last message" },
    { AM_ALT,             OCG_KEY_UP,      ACC_NAV_PREV,        "Alt+Up / Alt+Down",   "Previous / next conversation" },
    { AM_ALT,             OCG_KEY_DOWN,    ACC_NAV_NEXT,        NULL, NULL },
    { AM_ALT | AM_SHIFT,  OCG_KEY_UP,      ACC_NAV_PREV_UNREAD, "Alt+Shift+Up / Down", "Previous / next UNREAD conversation" },
    { AM_ALT | AM_SHIFT,  OCG_KEY_DOWN,    ACC_NAV_NEXT_UNREAD, NULL, NULL },
    /* Back and forward through the places you have been, as a browser's. */
    { AM_ALT,             OCG_KEY_LEFT,    ACC_HIST_BACK, "Alt+Left / Alt+Right", "Back / forward to where you were" },
    { AM_ALT,             OCG_KEY_RIGHT,   ACC_HIST_FWD,  NULL, NULL },
    { AM_CTRL | AM_SHIFT, 'Y',        ACC_HIST_LIST, "Ctrl+Shift+Y",     "Recent places" },
    { AM_CTRL,            'K',        ACC_PALETTE, "Ctrl+K",           "Command palette" },
    { AM_CTRL,            'F',        ACC_SEARCH,  "Ctrl+F",           "Search messages" },
    { AM_CTRL,            OCG_KEY_SLASH,   ACC_KEYS,    "Ctrl+/",           "This list" },
    { AM_CTRL,            OCG_KEY_COMMA, ACC_PREFS,  "Ctrl+,",           "Preferences" },
    /* The numeric keypad's +/- are different virtual keys and a user with a full
     * keyboard will reach for them. */
    { AM_CTRL | AM_SHIFT, 'u',        ACC_LISTEN,  "Ctrl+Shift+u",     "Read this conversation aloud, from now on" },
    /* Voice input (REQ-296). The talk key is HELD: ocg_shortcuts_accel_dispatch also sees its
     * key-up, which is what lets go. */
    { AM_CTRL | AM_SHIFT, OCG_KEY_SPACE,   ACC_PTT,     "Ctrl+Shift+Space", "Hold to talk into the message box; in a call, hold to talk while muted" },
    { AM_CTRL | AM_SHIFT, 'M',        ACC_CALL_MUTE, "Ctrl+Shift+M",   "Mute or unmute yourself in a call" },
    { AM_CTRL | AM_SHIFT, 'S',        ACC_CALL_SHARE, "Ctrl+Shift+S",  "Share your screen in a call, or stop sharing" },
    { AM_CTRL | AM_SHIFT, 'H',        ACC_CALL_HAND,  "Ctrl+Shift+H",  "Raise or lower your hand in a call" },
    { AM_CTRL | AM_SHIFT, 'T',        ACC_FREETALK, "Ctrl+Shift+T",    "Free talk: post what you say, piece by piece" },
    /* Shift+Esc, as the reference client binds it. Plain Esc closes whatever is
     * open, so the Esc handler below stands aside while Shift is held. */
    { AM_SHIFT,           OCG_KEY_ESCAPE,  ACC_MARK_ALL_READ, "Shift+Esc",  "Mark every conversation read" },
    /* The newest toast's action -- Undo, most often -- without reaching for the
     * pointer (REQ-290); plain Esc dismisses the newest toast. */
    { AM_CTRL | AM_SHIFT, 'Z',        ACC_TOAST_ACTION, "Ctrl+Shift+Z", "Do what the newest notice offers (Undo)" },
    { AM_CTRL | AM_SHIFT, 'P',        ACC_PREVIEW, "Ctrl+Shift+P",     "Preview the message you are writing, or go back to editing it" },
    { AM_CTRL | AM_SHIFT, 'J',        ACC_JUMP_DATE, "Ctrl+Shift+J",   "Jump to a date in this conversation" },
    { AM_CTRL | AM_SHIFT, 'L',        ACC_NEW_CALL,  "Ctrl+Shift+L",   "New call: from this conversation, its people asked" },
    /* Ctrl+Shift+\, as the reference client binds it: the picker, so the
     * reaction is still the person's choice, for the main transcript's newest
     * message that can take one (REQ-070). */
    { AM_CTRL | AM_SHIFT, OCG_KEY_BACKSLASH, ACC_REACT_LAST, "Ctrl+Shift+\\", "React to the newest message" },
    /* Ctrl and a digit, as the reference client binds it: the digit is the
     * workspace's place in the rail, counting from 1. Handled in the dispatcher
     * below rather than as nine rows, so this one is the documentation. */
    { 0,                  0,          ACC_NONE,    "Ctrl+1 \u2026 Ctrl+9", "Switch to that workspace" },
    { AM_CTRL,            'Q',        ACC_QUIT,    "Ctrl+Q",           "Quit OpenChime" },
    { 0,                  OCG_KEY_F6,      ACC_FOCUS,   "F6",               "Move focus between the composer and the filter box" },
    { 0,                  0,          ACC_NONE,  "Mouse wheel",        "Scroll the transcript, sidebar or open pane" },
    { 0,                  0,          ACC_NONE,  "Right-click",        "Actions for a message, member or channel" },
    /* The same actions without a pointer. Display-only rows: the keys are
     * handled in ocg_shortcuts_accel_dispatch ahead of this table, because what they do
     * depends on what is open. */
    { 0,                  0,          ACC_NONE,  "Ctrl+Up / Ctrl+Down","Move through the messages" },
    { 0,                  0,          ACC_NONE,  "Shift+F10 / Menu",   "Actions for the message you are on, or for this conversation" },
    /* Single keys on the message you are on (kb_msg_cmd), the same items. */
    { 0,                  0,          ACC_NONE,  "E / R / T",          "On the message you are on: edit, react, its thread" },
    { 0,                  0,          ACC_NONE,  "P / F / S",          "...pin or unpin, forward, save for later" },
    { 0,                  0,          ACC_NONE,  "U / M / L",          "...unread from here, remind me, copy link" },
    { 0,                  0,          ACC_NONE,  "Up / Down, Enter",   "Move through an open menu and choose" },
    { 0,                  0,          ACC_NONE,  "Tab, Up / Down, Del", "Custom emoji: the search box, the rows, delete the selected one" },
};

static const kb_msg_keys g_kb_msg_keys[] = {
    { 'E', 21 },    /* Edit */
    { 'R', 7 },     /* More reactions: the emoji picker */
    { 'T', 100 },   /* Open thread / Reply in thread */
    { 'P', 103 },   /* Pin to channel / Unpin from channel */
    { 'F', 106 },   /* Forward */
    { 'S', 104 },   /* Save for later */
    { 'U', 107 },   /* Unread from here */
    { 'M', 114 },   /* Remind me... / Reminder... */
    { 'L', 105 },   /* Copy link */
};

/* ---- the keyboard's own route to a context menu (REQ-264) -------------------
 *
 * Every action in the message menu -- pin, save, forward, copy link, edit,
 * delete, mark unread, react -- was reachable only by right-clicking, so with no
 * pointer the richest action set in the app could not be reached at all. These
 * two give it a route: Ctrl+Up / Ctrl+Down put the keyboard ON a message, and
 * Shift+F10 (or the Menu key, which is what a keyboard with one sends) opens that
 * message's actions. The menu that opens is then walked with the arrows and
 * chosen from with Enter, handled where the keys arrive.
 *
 * The rows come from the last paint, which is what the pointer hit-tests against
 * too, so the keyboard and the mouse cannot disagree about where a message is. */
static void kb_row_move(ocg_window *hwnd, int d) {
    (void)hwnd;
    if (ocg_history_n_msgrows() <= 0) { ocg_msgtext_kb_mid_set(0); return; }
    int cur = -1;
    for (int i = 0; i < ocg_history_n_msgrows(); i++)
        if (ocg_history_msgrows()[i].mid == ocg_msgtext_kb_mid()) { cur = i; break; }
    if (cur < 0) {                       /* nothing focused: start at the newest */
        ocg_msgtext_kb_mid_set(ocg_history_msgrows()[ocg_history_n_msgrows() - 1].mid);
        ocg_a11y_focus(OCG_ACC_MESSAGE, ocg_msgtext_kb_mid());
        return;
    }
    int nx = cur + d;
    /* Where the keyboard is, said to the screen reader: it read none of these. */
    if (nx >= 0 && nx < ocg_history_n_msgrows()) {
        ocg_msgtext_kb_mid_set(ocg_history_msgrows()[nx].mid);
        ocg_a11y_focus(OCG_ACC_MESSAGE, ocg_msgtext_kb_mid());
        return;
    }
    /* Off the end of what is drawn: scroll instead, and leave the focus where it
     * is. The next press finds the row that has just come into view -- which is
     * how a keyboard walks a list longer than its window. */
    ocg_history_scroll_set(ocg_history_scroll() + ((d < 0) ? 120.0f : -120.0f));
    if (ocg_history_scroll() < 0) ocg_history_scroll_set(0);
    if (ocg_history_scroll() > ocg_msgtext_scroll_max()) ocg_history_scroll_set(ocg_msgtext_scroll_max());
}

static void kb_context_menu(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    /* The audit row the keyboard is on: its menu, where a right-click opens it. */
    if (m->audit_open && ocg_admin_audit_focus() >= 0) {
        for (int i = 0; i < ocg_admin_n_audit_rowhits(); i++)
            if (ocg_admin_audit_rowhits()[i].idx == ocg_admin_audit_focus()) {
                if (ocg_admin_audit_menu_open(hwnd, m, ocg_admin_audit_focus(), ocg_admin_audit_rowhits()[i].row.left + OCG_UIS(60),
                                    ocg_admin_audit_rowhits()[i].row.top + OCG_UIS(20)))
                    ocg_menu_move(1);
                return;
            }
        return;
    }
    if (ocg_msgtext_kb_mid()) {
        for (int i = 0; i < ocg_history_n_msgrows(); i++)
            if (ocg_history_msgrows()[i].mid == ocg_msgtext_kb_mid()) {
                ocg_messagemenu_show_msg_menu(hwnd, m, ocg_msgtext_kb_mid(),
                              ocg_history_msgrows()[i].left + OCG_UIS(60), ocg_history_msgrows()[i].top + OCG_UIS(20));
                ocg_menu_move(1);            /* on the first item, ready for Enter */
                return;
            }
        return;
    }
    /* No message focused: the conversation's own menu -- the sidebar row's, got
     * at without the sidebar. Anchored on that row when it is drawn, so it opens
     * where a right-click would have opened it. */
    if (!ocg_ui_sel()) return;
    float cy = 120.0f;
    for (int i = 0; i < g_n_rows; i++)
        if (!g_rows[i].header && g_rows[i].cid == ocg_ui_sel()) { cy = g_rows[i].top + OCG_UIS(8); break; }
    ocg_menu_show_channel_menu(hwnd, m, ocg_ui_sel(), OCG_RAIL_W + OCG_UIS(40), cy);
    ocg_menu_move(1);
}

static int kb_msg_cmd(int key) {
    for (size_t i = 0; i < sizeof g_kb_msg_keys / sizeof g_kb_msg_keys[0]; i++)
        if (g_kb_msg_keys[i].key == key) return g_kb_msg_keys[i].cmd;
    return 0;
}

/* Run a single key's command on the focused message, exactly as its menu item
 * would run. The menu is BUILT (ocg_messagemenu_show_msg_menu, anchored where Shift+F10 opens
 * it) and the command looked up among its items, so a key does only what the
 * menu offers for this message -- no Edit on someone else's, no Pin in an
 * encrypted conversation -- and the two cannot drift apart. Built, not shown:
 * it is closed again before anything is drawn, unless the item opens a menu of
 * its own (Remind me), which then has its first choice highlighted, as Shift+F10
 * leaves its menu. A key whose item is not offered does nothing. */
static void kb_msg_key(ocg_window *hwnd, int key) {
    const oca_model *m = ocg_ui_model();
    int cmd = kb_msg_cmd(key);
    if (!m || !cmd || !ocg_msgtext_kb_mid()) return;
    int row = -1;
    for (int i = 0; i < ocg_history_n_msgrows(); i++)
        if (ocg_history_msgrows()[i].mid == ocg_msgtext_kb_mid()) { row = i; break; }
    if (row < 0) return;
    ocg_messagemenu_show_msg_menu(hwnd, m, ocg_msgtext_kb_mid(), ocg_history_msgrows()[row].left + OCG_UIS(60), ocg_history_msgrows()[row].top + OCG_UIS(20));
    if (ocg_ui_menu() != OCG_MENU_MSG) return;
    int offered = 0;
    for (int i = 0; i < ocg_menu_n_mi(); i++)
        if (ocg_menu_mi()[i].kind == OCG_MK_ITEM && ocg_menu_mi()[i].cmd == cmd) { offered = 1; break; }
    ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
    if (!offered) return;
    ocg_messagemenu_msg_menu_run(hwnd, cmd);
    if (ocg_ui_menu()) ocg_menu_move(1);            /* Remind me's choices, ready for Enter */
}

static void accel_run(ocg_window *hwnd, int action) {
    switch (action) {
    case ACC_QUIT:    ocg_ui_app_quit(hwnd);     break;
    case ACC_NEW_CALL: {
        /* New Call: from the conversation on screen, filled in from it;
         * anywhere else, empty. */
        const oca_model *cm = ocg_ui_model();
        if (cm && oca_model_calls_available(cm)) {
            if (ocg_ui_main_is_conversation() && ocg_ui_sel() && ocg_ui_view() == OCG_VIEW_HOME && !oca_model_call_from(cm, ocg_ui_sel()))
                ocg_calls_call_start_here(hwnd, ocg_ui_sel());
            else
                ocg_calls_call_cmd(hwnd, OCG_CC_HOME_NEW);
        }
        break;
    }
    case ACC_JUMP_DATE:
        if (ocg_ui_main_is_conversation() && ocg_ui_view() != OCG_VIEW_NEWMSG && ocg_ui_sel()) {
            /* In the thread when one is open: its pane is where you are reading. */
            const oca_model *jm = ocg_ui_model();
            int in_thr = jm && jm->thread_open && jm->thread_channel == ocg_ui_sel();
            ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
            ocg_jumpcal_jump_menu_open(hwnd, ocg_ui_sel(), in_thr ? jm->thread_parent : 0, OCG_DIPF(rc.right) / 2 - 110, 96);
        }
        break;
    case ACC_PALETTE: ocg_palette_open(hwnd); break;
    case ACC_TOAST_ACTION:
        for (int i = ocg_feedback_fb()->n - 1; i >= 0; i--)
            if (ocg_feedback_fb()->t[i].action[0]) {
                int act = ocg_feedback_fb()->t[i].action_id;
                ocp_fb_dismiss(ocg_feedback_fb(), ocg_feedback_fb()->t[i].id);
                ocg_ui_toast_action_run(act);
                break;
            }
        break;
    case ACC_SEARCH:  ocg_search_open(hwnd);  break;
    case ACC_PREVIEW:
        if (ocg_ui_main_is_conversation() && ocg_ui_view() != OCG_VIEW_NEWMSG && ocg_ui_sel()) ocg_composer_preview_set(hwnd, !ocg_draw_preview());
        break;
    case ACC_REACT_LAST:
        /* The same picker the hover strip's kebab and the message menu open, so
         * a pick reacts, or takes back one already yours, by the one path. */
        if (ocg_ui_main_is_conversation() && ocg_ui_view() != OCG_VIEW_NEWMSG && ocg_ui_sel()) {
            const oca_model *rm = ocg_ui_model();
            const oca_msg *last = rm ? oca_model_last_reactable(oca_model_channel((oca_model *)rm, ocg_ui_sel())) : NULL;
            if (last) ocg_ui_picker_open(hwnd, last->message_id);
        }
        break;
    case ACC_KEYS:    if (ocg_ui_keys_open()) ocg_ui_modal_finish(0); else ocg_ui_modal_enter(hwnd, ocg_ui_keys_open_ref()); break;
    case ACC_PREFS:   if (ocg_ui_prefs_open()) ocg_ui_modal_finish(0); else ocg_ui_modal_enter(hwnd, ocg_ui_prefs_open_ref()); break;
    case ACC_LISTEN: {
        const oca_model *lm = ocg_ui_model();
        if (lm && oca_model_tts_available(lm) && ocg_ui_sel())
            ocg_voice_listen_set(hwnd, oca_model_listening_channel(lm) != ocg_ui_sel());
        break; }
    case ACC_PTT:      if (!ocg_app_call_ptt(hwnd, 1)) ocg_composer_dict_ptt_down(hwnd, OCG_DH_KEY); break;
    case ACC_CALL_MUTE: if (ocg_ui_call_here(ocg_ui_model())) ocg_ui_command(hwnd, OCG_CC_MUTE); break;
    case ACC_CALL_HAND: if (ocg_ui_call_here(ocg_ui_model())) ocg_ui_command(hwnd, OCG_CC_HAND); break;
    /* The same command the workspace menu and the palette run (73), so the three
     * ways to it cannot drift. */
    case ACC_MARK_ALL_READ: ocg_ui_command(hwnd, 73); break;
    case ACC_CALL_SHARE:
        if (ocg_ui_call_here(ocg_ui_model())) {
            /* The picker opens under the call's Share button, so the call is shown. */
            if (!ocg_calls_share_on() && !(ocg_ui_view() == OCG_VIEW_CALL && ocg_calls_call_view_id() == ocg_ui_model()->call.call_id)) {
                ocg_calls_call_open_view(hwnd, ocg_ui_model()->call.call_id);
                ocg_calls_share_pick_pending_set(1);
            } else {
                ocg_ui_command(hwnd, ocg_calls_share_on() ? OCG_CC_SHARE_STOP : OCG_CC_SHARE);
            }
        }
        break;
    case ACC_FREETALK: ocg_composer_dict_freetalk_toggle(hwnd);  break;
    case ACC_NAV_PREV:        ocg_prefs_nav_conversation(hwnd, -1, 0); break;
    case ACC_NAV_NEXT:        ocg_prefs_nav_conversation(hwnd,  1, 0); break;
    case ACC_NAV_PREV_UNREAD: ocg_prefs_nav_conversation(hwnd, -1, 1); break;
    case ACC_NAV_NEXT_UNREAD: ocg_prefs_nav_conversation(hwnd,  1, 1); break;
    case ACC_HIST_BACK:       ocg_history_hist_go(-1); break;
    case ACC_HIST_FWD:        ocg_history_hist_go( 1); break;
    case ACC_HIST_LIST:       ocg_history_recent_menu_open_at_button(); break;
    case ACC_FOCUS: {
        /* With a split, between the two panes' message boxes. */
        if (ocg_split_channel() && ocg_ui_main_is_conversation()) {
            if (ocg_split_focused()) ocg_composer_ed_focus(hwnd);
            else ocg_split_focus();
            break;
        }
        /* One toggle rather than an F6 handler in each control, which is how the
         * two ends drifted: the composer sent focus to the filter box even in the
         * views that have no filter box. Admin > Custom emoji has no composer:
         * there it is between the pane and its search box. */
        if (ocg_field_efind() && ocg_field_efind()->visible) ocg_field_focus_set(ocg_field_focus() == ocg_field_efind() ? NULL : ocg_field_efind());
        else if (ocg_composer_ed_focused() && ocg_field_find() && ocg_field_find()->visible) ocg_field_focus_set(ocg_field_find());
        else ocg_composer_ed_focus(hwnd);
        break; }
    default: break;
    }
}

int ocg_shortcuts_accel_dispatch(ocg_window *hwnd, int key, int up, int alt, int rep) {
    (void)alt;
    /* The held talk key. Letting go of Space ends it whichever modifier went
     * first, and while it is held its auto-repeat is claimed rather than typed
     * as spaces into the words being dictated. */
    /* The same held key in a call: letting go stops talking. */
    if (ocg_calls_call_ptt() && key == OCG_KEY_SPACE) {
        if (up) ocg_app_call_ptt(hwnd, 0);
        return 1;
    }
    if (ocg_composer_dict_hold() == OCG_DH_KEY && key == OCG_KEY_SPACE) {
        if (up) {
            ocg_composer_dict_ptt_up(hwnd, OCG_DH_KEY);
            ocg_ui_invalidate();
        }
        return 1;
    }
    if (up) return 0;
    if (OCG_VM_UP() && !alt && ocg_composer_vm_key(hwnd, key)) { ocg_ui_invalidate(); return 1; }
    /* A modal owns the window: shortcuts that open other surfaces behind it would
     * leave two things claiming the screen. Esc and Enter reach it through
     * ocg_dispatch_modal_key, from on_event and on_key_down. */
    if (ocg_ui_modal_open()) return 0;
    /* An OPEN MENU owns the keyboard, as a menu does: the arrows move through it,
     * Enter chooses, Right opens a flyout and Left closes one. Without this the
     * keyboard route to a context menu would end at opening it -- every item in
     * it still needing a pointer, which is the same gap one step later
     * (REQ-264). Ahead of everything below, including the Esc block, which keeps
     * closing it. */
    if (!alt && ocg_ui_menu() && !ocg_ui_modal_open()) {
        int k = key;
        if (k == OCG_KEY_DOWN || k == OCG_KEY_UP) {
            if (ocg_menu_sub_open()) ocg_menu_sub_move(k == OCG_KEY_DOWN ? 1 : -1);
            else            ocg_menu_move(k == OCG_KEY_DOWN ? 1 : -1);
            ocg_ui_invalidate(); return 1;
        }
        if (k == OCG_KEY_HOME || k == OCG_KEY_END) {
            if (!ocg_menu_sub_open()) { ocg_menu_hover_set(-1); ocg_menu_move(k == OCG_KEY_HOME ? 1 : -1); }
            ocg_ui_invalidate(); return 1;
        }
        if (k == OCG_KEY_RIGHT && !ocg_menu_sub_open() && ocg_menu_hover() >= 0 &&
            ocg_menu_mi()[ocg_menu_hover()].kind == OCG_MK_SUB) {
            ocg_menu_sub_open_from_keyboard(); ocg_ui_invalidate(); return 1;
        }
        if (k == OCG_KEY_LEFT && ocg_menu_sub_open()) { ocg_menu_submenu_close(); ocg_ui_invalidate(); return 1; }
        if (k == OCG_KEY_RETURN || k == OCG_KEY_SPACE) {
            if (ocg_menu_sub_open()) {
                if (ocg_menu_sub_hover() >= 0 && ocg_menu_sub_hover() < ocg_menu_n_subrows()) {
                    int cmd = ocg_menu_subrows()[ocg_menu_sub_hover()].cmd;
                    ocg_menu_submenu_close();
                    ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
                    ocg_ui_command(hwnd, cmd);
                }
            } else if (ocg_menu_hover() >= 0 && ocg_menu_hover() < ocg_menu_n_mi()) {
                if (ocg_menu_mi()[ocg_menu_hover()].kind == OCG_MK_SUB) { ocg_menu_sub_open_from_keyboard(); }
                else {
                    int cmd = ocg_menu_mi()[ocg_menu_hover()].cmd, kind = ocg_ui_menu();
                    ocg_menu_submenu_close();
                    ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
                    ocg_ui_command_kind(hwnd, kind, cmd);
                }
            }
            ocg_ui_invalidate(); return 1;
        }
    }
    /* Ctrl+Up / Ctrl+Down walk the transcript, and Shift+F10 or the Menu key open
     * the actions for where they land -- the keyboard route to the context menu
     * (REQ-264). With no message focused the menu is the conversation's own, which
     * is the sidebar row's menu reached without the sidebar. */
    if (!alt && ocg_ui_mod_down(OCG_KEY_CONTROL) && !ocg_ui_mod_down(OCG_KEY_SHIFT) &&
        (key == OCG_KEY_UP || key == OCG_KEY_DOWN) && ocg_ui_transcript_shell() && !ocg_ui_menu()) {
        kb_row_move(hwnd, key == OCG_KEY_DOWN ? 1 : -1);
        ocg_ui_invalidate();
        return 1;
    }
    if (!alt && !ocg_ui_menu() && !ocg_ui_modal_open() &&
        (key == OCG_KEY_APPS || (key == OCG_KEY_F10 && ocg_ui_mod_down(OCG_KEY_SHIFT)))) {
        kb_context_menu(hwnd);
        ocg_ui_invalidate();
        return 1;
    }
    /* A letter on the message the keyboard is on acts on it, as the terminal
     * client's do on a selected message: `e` edits, `r` reacts, `t` the thread,
     * and the rest of kb_msg_cmd's table. Never with Ctrl or Alt held (those are
     * the shortcuts below), and never while anything else takes typing: a menu, a
     * modal, a drawn ocg_field (the palette's, the picker's), or an edit in the
     * composer. A mapped letter is claimed whether or not its item is offered,
     * so it is never typed into the composer instead. */
    if (!alt && ocg_msgtext_kb_mid() && kb_msg_cmd(key) && !ocg_ui_mod_down(OCG_KEY_CONTROL) && !ocg_ui_mod_down(OCG_KEY_ALT) &&
        ocg_ui_transcript_shell() && !ocg_ui_menu() && !ocg_ui_modal_open() && !ocg_field_focus() && !ocg_composer_edit_msg()) {
        kb_msg_key(hwnd, key);
        ocg_ui_invalidate();
        return 1;
    }
    /* Esc dismisses a transient overlay FIRST, whatever has focus. The
     * menu/flyout/lightbox/palette Esc handling lives in on_key_down, which a
     * focused ocg_field never reaches (on_event hands it the key) — the same trap as
     * the chords above. Everything else about Esc is focus-specific (cancel an edit, close the
     * picker, drop a selection) and stays in the control that owns it, so this only
     * claims the key when one of these four is actually up. */
    /* Shift+Esc is a shortcut of its own (marking everything read) and must reach
     * the table below; bare Esc dismisses what is open. */
    /* Waiting on the browser: the fields are hidden, so Ctrl+C has nothing else
     * to copy; it takes the sign-in link. */
    if (!alt && ocg_ui_mod_down(OCG_KEY_CONTROL) && (key == 'c' || key == 'C') &&
        ocg_ui_view() == OCG_VIEW_SIGNIN && ocg_workspaces_si_connecting() && ocg_workspaces_si_browser()) {
        ocg_workspaces_signin_copy_link();
        return 1;
    }
    if (!alt && key == OCG_KEY_ESCAPE && !ocg_ui_mod_down(OCG_KEY_SHIFT)) {
        if (ocg_composer_pch_open()) return 0;     /* the paste chooser's: it pastes nothing */
        /* Waiting on the browser: the fields are hidden, so nothing else hears Esc. */
        if (ocg_ui_view() == OCG_VIEW_SIGNIN && ocg_workspaces_si_connecting() && ocg_workspaces_si_browser() && ocg_workspaces_si_client()) {
            ocg_workspaces_si_cancel_browser();
            return 1;
        }
        if (ocg_ui_tp_open())   { ocg_ui_tp_open_set(0); ocg_ui_invalidate(); return 1; }
        if (ocg_calls_share_full() && !ocg_ui_menu()) { ocg_calls_share_full_set(0); ocg_ui_invalidate(); return 1; }
        if (ocg_menu_sub_open())  { ocg_menu_submenu_close(); ocg_ui_invalidate(); return 1; }
        if (ocg_ui_menu())      { ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1); ocg_ui_invalidate(); return 1; }
        if (ocg_ui_more_open()) { ocg_ui_more_open_set(0);    ocg_ui_invalidate(); return 1; }
        if (ocg_ui_lightbox())  { ocg_ui_lightbox_set(0);     ocg_ui_invalidate(); return 1; }
        /* The emoji picker and the palette float over the transcript: closed
         * before the message under them lets the keyboard go. In the other order
         * one opened with R or F stayed open, and what was typed next went into it. */
        if (ocg_ui_pick_open() && ocg_msgtext_kb_mid()) { ocg_ui_picker_close(hwnd); return 1; }
        if (ocg_ui_pal_open() && ocg_msgtext_kb_mid())  { ocg_ui_palette_close(hwnd); return 1; }   /* F's palette, likewise */
        if (ocg_msgtext_kb_mid())    { ocg_msgtext_kb_mid_set(0);       ocg_ui_invalidate(); return 1; }
        /* Focus-specific Esc (drop the completion list, cancel an edit, clear a
         * selection) stays with the control that owns it — fall through. */
        if (ocg_composer_n_ac() > 0 || ocg_composer_edit_msg() || ocg_msgtext_has_sel()) return 0;
        /* The picker and the transcript-replacing panes are transient overlays
         * too, and the shortcuts sheet promises Esc closes them — but their
         * closing lived only in the procs of children that rarely own focus, so
         * with the caret in the composer (the normal state) Esc did nothing. */
        if (ocg_ui_pick_open()) { ocg_ui_picker_close(hwnd); return 1; }
        {
            const oca_model *pm = ocg_ui_model();
            if (pm && (pm->thread_open || pm->search_open || pm->pinlist_open ||
                       pm->weblist_open || pm->storage_open || pm->audit_open)) {
                ocg_ui_close_overlays();
                ocg_ui_invalidate();
                return 1;
            }
        }
        /* The right pane steps back to the member list before a notice goes:
         * the pane is what was opened; the notice is the last thing Esc reaches.
         * With a toast showing, Esc dismissed it and the profile pane stayed. */
        if (ocg_ui_rp_mode() != OCG_RP_MEMBERS && !ocg_ui_modal_open()) { ocg_ui_rp_pop(); ocg_ui_invalidate(); return 1; }
        /* Then the newest notice: Esc dismisses it, as its close button does. */
        if (ocg_feedback_fb()->n > 0 && !ocg_ui_modal_open()) {
            ocp_fb_dismiss(ocg_feedback_fb(), ocg_feedback_fb()->t[ocg_feedback_fb()->n - 1].id);
            ocg_ui_invalidate();
            return 1;
        }
        return 0;
    }
    unsigned mods = 0;
    if (ocg_ui_mod_down(OCG_KEY_CONTROL)) mods |= AM_CTRL;
    if (ocg_ui_mod_down(OCG_KEY_ALT))    mods |= AM_ALT;
    if (ocg_ui_mod_down(OCG_KEY_SHIFT))   mods |= AM_SHIFT;
    /* Ctrl+<digit>: the workspace at that place in the rail. Claimed whether or
     * not there is one, so Ctrl+4 with three signed in does not fall through to
     * whatever else a bare "4" would do. */
    if (mods == AM_CTRL && key >= '1' && key <= '9') {
        ocg_workspaces_ws_go(hwnd, key - '1');
        return 1;
    }
    for (size_t i = 0; i < sizeof g_shortcuts / sizeof g_shortcuts[0]; i++) {
        if (g_shortcuts[i].action == ACC_NONE || !g_shortcuts[i].vk) continue;
        if (g_shortcuts[i].vk != (uint16_t)key) continue;
        if (g_shortcuts[i].mods != mods) continue;
        /* A held key repeats (bit 30: it was already down). Holding the talk key
         * is one press, so a microphone that failed to open is not retried at
         * the keyboard's repeat rate. */
        if (g_shortcuts[i].action == ACC_PTT && rep) return 1;
        accel_run(hwnd, g_shortcuts[i].action);
        ocg_ui_invalidate();
        return 1;
    }
    return 0;
}

/* The key that sends (send = 1) or starts a new line (send = 0) in the
 * composer, as the Enter preference makes it. The shortcuts sheet and the test
 * dump both read it, so they cannot disagree. */
static const char *compose_key_label(int send) {
    if (send) return ocg_composer_pref_enter_newline() ? "Ctrl+Enter" : "Enter";
    return ocg_composer_pref_enter_newline() ? "Enter" : "Shift+Enter";
}

/* A row's keys as the sheet shows them: the composer's two from the preference. */
static const char *shortcut_keys(int i) {
    if (g_shortcuts[i].action == ACC_NONE && g_shortcuts[i].what) {
        if (!strcmp(g_shortcuts[i].what, "Send the message")) return compose_key_label(1);
        if (!strcmp(g_shortcuts[i].what, "New line"))         return compose_key_label(0);
    }
    return g_shortcuts[i].keys;
}

void ocg_shortcuts_draw_keys(ocg_gfx *rt, ocg_rectf reg) {
    ocg_rectf body = reg;   /* the frame drew the title bar (ocg_modal_frame) */
    ocg_draw_ovl_use(OCG_OVL_KEYS);
    int n = (int)(sizeof g_shortcuts / sizeof g_shortcuts[0]);
    int shown = 0;
    for (int i = 0; i < n; i++) if (g_shortcuts[i].keys) shown++;
    float rowh = OCG_UIS(32);
    float y = ocg_draw_ovl_begin(rt, body, (float)shown * rowh + 12);
    for (int i = 0; i < n; i++) {
        if (!g_shortcuts[i].keys) continue;        /* the paired row, described above */
        if (y > body.bottom) break;
        ocg_draw_text(rt, shortcut_keys(i), ocg_draw_ui_b(), ocg_draw_rf(body.left + 24, y, body.left + 200, y + rowh), OCG_COL_TEXT);
        ocg_draw_text(rt, g_shortcuts[i].what, ocg_draw_ui(), ocg_draw_rf(body.left + 210, y, body.right - 24, y + rowh), OCG_COL_MUTED);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

/* This component's state, as the other components reach it. */
ocg_rows *ocg_shortcuts_rows(void) { return g_rows; }
int  ocg_shortcuts_n_rows(void) { return g_n_rows; }
void ocg_shortcuts_n_rows_set(int n) { g_n_rows = n; }
