/* What only the program may do, which the features ask for through ui's entry
 * points and main.c registers: the command dispatch, opening a conversation
 * or a link, changing workspace, the picker and the palette, closing what is
 * open, and the shared drafts. */
#ifndef OCG_DISPATCH_H
#define OCG_DISPATCH_H

#include "ocg/ui.h"
#include "ocg/about.h"
#include "ocg/activity.h"
#include "ocg/admin.h"
#include "ocg/bars.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/crash.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/header.h"
#include "ocg/history.h"
#include "ocg/jumpcal.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/messagemenu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/notify.h"
#include "ocg/palette.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/search.h"
#include "ocg/shortcuts.h"
#include "ocg/sidebar.h"
#include "ocg/status.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"
#include "ocg/transcript.h"
#include "ocg/voice.h"
#include "ocg/workspaces.h"
#include "ocg/wsmgr.h"

/* The summary notices a toast offers to open (View) or ask again (Try again):
 * a toast's action is OCG_FBA_SUMMARY + its slot here. */
#define OCG_FBA_SUMMARY 1000

/* A rail view's right-click menu: hide it (ocg_menu_target() is its act), or open
 * Preferences at the Navigation group. */
enum { OCG_RAIL_CMD_HIDE = 2736, OCG_RAIL_CMD_CUSTOMIZE = 2737 };

/* OCG_MODAL_CANCEL / OCG_MODAL_OK are frame commands: the two every form needs, so a
 * caller does not re-invent them. Anything else is dispatched to the modal. */
enum { OCG_MODAL_CANCEL = -2, OCG_MODAL_OK = -1 };

/* WHAT is in the second column — not merely whether there is one.
 *
 * These were the same question until that column started hosting lists other
 * than the channel sidebar, and conflating them caused the same bug three times:
 * the "Find a conversation" box (a native EDIT then) composited ABOVE the
 * drawn output and showed up as a bare rectangle over whatever was really
 * there. It was patched per-view twice (`!= OCG_VIEW_DMS`, and before that
 * the workspace menu) and would have needed a third for Activity.
 *
 * So anything that depends on the column's CONTENT asks this, and a new tenant
 * has to name itself here rather than silently inheriting the last one's chrome.
 * The painter switches on the same function, so the two cannot disagree. */
enum { OCG_SBK_NONE = 0, OCG_SBK_CHANNELS, OCG_SBK_DMS, OCG_SBK_ACTIVITY, OCG_SBK_FILES, OCG_SBK_LATER };

oca_summary_notice *ocg_dispatch_sum_toasts(void);     /* 8 of them */
/* A URL this process was started FOR, held until there is a session to open it
 * in. Following it before the channels exist selects a conversation the model
 * has never heard of. */
#define OCG_DISPATCH_PENDING_URL_CAP 512
char *ocg_dispatch_pending_url(void);                  /* OCG_DISPATCH_PENDING_URL_CAP bytes */
/* "Can the user see this right now?": the window is in front, shown and not
 * minimised. A hidden window can still hold the focus, which is why visible
 * is asked separately. */
#ifdef OC_HARNESS
void ocg_dispatch_harness_front_set(int on);
#endif
uint64_t ocg_dispatch_dmenu_cid(void);
void     ocg_dispatch_dmenu_cid_set(uint64_t cid);
uint64_t ocg_dispatch_dmenu_root(void);
void     ocg_dispatch_dmenu_root_set(uint64_t root);
void     ocg_dispatch_dmenu_did_set(uint64_t did);       /* a named draft's id (REQ-223), 0 the composer's */
/* Delete a named draft (REQ-223) by its id: the server answers every device. */
void     ocg_dispatch_named_draft_delete(uint64_t cid, uint64_t did);

int ocg_dispatch_sidebar_kind(void);
/* Whether to PAINT the shell chrome. During sign-in that is true only when a
 * workspace is still live behind the card. */
int ocg_dispatch_shell_visible(void);
/* Open conversation `chan` and, where `mid` is not 0, the message `mid` in it:
 * what a link and an audit entry's Go to do. The caller has checked the
 * conversation is one the person can see. */
void ocg_dispatch_main_open_conversation_at(ocg_window *hwnd, uint64_t chan, uint64_t mid);
/* Follow one. Returns 0 with a toast when it cannot, rather than failing quietly:
 * a link that does nothing is indistinguishable from a broken app. */
int ocg_dispatch_main_permalink_follow(ocg_window *hwnd, const char *text);
/* A channel's bookmarks: open the one at `ix` (a link through the labelled-link
 * check, a permalink in the app); ask for a new one (`ix` -1) or edit it; the
 * chip menu, and "+N"'s list, at x, y. */
void ocg_dispatch_bookmark_open(ocg_window *hwnd, int ix);
void ocg_dispatch_bookmark_edit(ocg_window *hwnd, int ix);
void ocg_dispatch_bookmark_menu(ocg_window *hwnd, int ix, float x, float y);
/* The fixed tabs' menu, for those who may change the bookmarks: hide or show Files and Pins. */
void ocg_dispatch_tabs_menu(ocg_window *hwnd, float x, float y);
/* Run a command from a menu row by the menu's KIND. A context menu's numbers are
 * its own, so 21 means Edit on a message and a notification level in a dropdown;
 * the click and the automation invoke both come through here so they cannot mean
 * different things. */
void ocg_dispatch_menu_run_kind(ocg_window *hwnd, int kind, int cmd);
/* Go to a rail view: what a rail button does, and the More flyout's rows and
 * the palette's "Go to" entries with it, so a view hidden from the rail is
 * reached exactly as it would have been. Entering a report view fetches it. */
void ocg_dispatch_view_go(ocg_window *hwnd, int act);
/* A to-do of my own (REQ-231): a new one (`id` 0), or one edited: its text,
 * when it is due and when to remind me, chosen in a dialog. */
void ocg_dispatch_todo_dialog(ocg_window *hwnd, uint64_t id);
/* Read the window's placement into the globals. Returns 1 if it changed.
 * Separate from saving because it runs on every move and resize event
 * (SDL_EVENT_WINDOW_MOVED, on_size), mid-drag included; the save waits for
 * the placement to settle (g_geom_dirty_at, on the tick). */
int ocg_dispatch_geom_capture(ocg_window *hwnd);
void ocg_dispatch_main_contrast_sys_read(void);
/* The scene scale: DPI x user text zoom is applied at the gfx/sdltext seam
 * each frame, so a monitor change is one number changing. */
void ocg_dispatch_main_scene_scale_apply(void);
void ocg_dispatch_main_close_overlays(void);
/* Deleted at once, with Undo on the toast it raises: a draft is writing, and
 * the safeguard against losing one is being able to take the delete back, not a
 * question asked before every delete (feedback.h). */
void ocg_dispatch_draft_delete_ask(ocg_window *hwnd, uint64_t cid, uint64_t root);
void ocg_dispatch_main_select_channel(uint64_t cid);
/* "Leave what I haven't seen unread": each tick, opening at the first unread
 * and moving the read position to what has been on screen; and whether `cid`
 * is still being taken there, when nothing is to be marked read at its end. */
void ocg_dispatch_read_tick(void);
int  ocg_dispatch_read_holding(uint64_t cid);
void ocg_dispatch_main_call_forget(oca_client *c);
/* Ask `uid` for an encrypted DM (New message, with its box ticked), and send
 * `text` into it once it is open. */
void ocg_dispatch_main_pdm_start(uint64_t uid, const char *text);
void ocg_dispatch_menu_dispatch(ocg_window *hwnd, int cmd);
/* Is the MIDDLE column currently a conversation you could type into?
 *
 * Not the same as "this view has a sidebar": the DMs view has one, but its
 * middle column is the index (or the compose picker) until you pick someone. */
int ocg_dispatch_main_main_is_conversation(void);
void ocg_dispatch_main_layout_find(ocg_window *hwnd);
void ocg_dispatch_main_palette_close(ocg_window *hwnd);
void ocg_dispatch_main_layout_signin(ocg_window *hwnd);
/* Re-point the single client at another workspace (true N-hosting is a later
 * phase). Empty cred = silent reconnect via the stored session token. */
/* Switch to `ws`. Already connected -> instant, and the one we leave keeps
 * running. Otherwise connect it as an additional client; only when
 * there is no credential to connect with do we fall back to sign-in. */
void ocg_dispatch_main_switch_workspace(ocg_window *hwnd, const char *ws, const char *cred);
void ocg_dispatch_open_profile_menu(ocg_window *hwnd);
void ocg_dispatch_open_new_menu(ocg_window *hwnd);
/* Every drawn field, made once with the window: its placeholder, its keys and
 * its change hook. */
void ocg_dispatch_fields_create(void);
/* The picker's click handling, one body for both homes (over the composer,
 * over the status card). Returns 1 always — a click during an open picker is
 * the picker's to consume, wherever it lands. */
int ocg_dispatch_main_picker_click(ocg_window *hwnd, int x, int y);
void ocg_dispatch_confirm_run(ocg_window *hwnd);
void ocg_dispatch_draw_modal(ocg_gfx *rt, const oca_model *m, float W, float H);
/* Open a modal through here, so its snapshot is always taken. Forgetting that on
 * one path is how Cancel would silently become a second Save. */
void ocg_dispatch_main_modal_enter(ocg_window *hwnd, int *flag);
/* Close it. `commit` decides which way: Save runs commit, Cancel runs restore. */
void ocg_dispatch_main_modal_finish(int save);
/* Clicks the FRAME owns, tested before any modal's own content. Returns 1 when it
 * consumed the click. */
int ocg_dispatch_modal_frame_click(ocg_window *hwnd, int x, int y);
/* Esc cancels, Enter fires the primary. Both in one place so no modal has to
 * remember, and so the two agree about what dismissal means. */
int ocg_dispatch_modal_key(ocg_window *hwnd, int vk);
/* EVERY drawn field's visibility, decided in one place.
 *
 * A shown ocg_field takes clicks and keys and draws its caret wherever it was last
 * placed. These were native child windows once, which composited above
 * everything drawn -- so a child left visible while the thing it belonged to
 * was not drawn appeared as a bare control floating over whatever WAS drawn.
 * A ocg_field left shown is the same bug in a quieter form: an input that answers
 * where nothing is drawn.
 *
 * Deciding it per-control, at each control's own site, is what made this recur.
 * The find box leaked three times as the second column gained new tenants
 *, and the composer stayed live in the DMs index, where there is no
 * conversation to type into. Every one of those was a different file location
 * asking a slightly different question.
 *
 * So all six are decided here, from the same state the painter uses:
 *
 *   composer     — only where the middle column is a conversation
 *   find box     — only where the second column is the channel list
 *   search box   — only while the search overlay is open
 *   emoji picker — only while the picker is open
 *   palette box  — only while the palette is open (it IS the cover)
 *   sign-in      — only in the sign-in view (it IS the cover)
 *
 * and all but the last two also yield to `ocg_ui_window_is_covered()`. A new view or a
 * new overlay has to be named in one of those predicates; it cannot silently
 * inherit somebody else's fields. */
void ocg_dispatch_main_layout_natives(ocg_window *hwnd);
/* Do what a toast's button asked for, on the UI THREAD.
 *
 * Separate from the message handler because the activator is COM-driven.
 *
 * "verb|workspace|channel|extra\nreply" -- one line for what was pressed, one
 * for what was typed, because a reply may contain anything including the
 * separator the first line uses. */
void ocg_dispatch_main_toast_action_perform(char *p2);
/* A toast's action, by what it is (FBA_*). The draft Delete took is put back as
 * it was, here and on the daemon. */
void ocg_dispatch_main_toast_action_run(int action);
/* Open the picker for the composer (mid == 0) or for reacting to a message. */
/* Says, once each, that the keyring refused this model's workspace's sign-in
 * or trusted certificate (OCA_EV_KEYRING_REFUSED). Called every frame. */
void ocg_dispatch_keyring_tick(const oca_model *m);
/* Someone this person invited has joined: "Dana Lee joined. Say hello?", its
 * Message opening the DM. Once for each (oca_model.invitee_joined_seq). */
void ocg_dispatch_invitee_tick(const oca_model *m);
/* A refused send's text back in its composer, and why said there (DLP.md). */
void ocg_dispatch_refused_tick(const oca_model *m);
#define OCG_FBA_SAY_HELLO 1200
void ocg_dispatch_main_picker_open(ocg_window *hwnd, uint64_t mid);
void ocg_dispatch_main_picker_close(ocg_window *hwnd);
void ocg_dispatch_main_picker_choose(ocg_window *hwnd, const char *emoji);
int ocg_dispatch_win_front(const ocg_window *w);

#endif /* OCG_DISPATCH_H */
