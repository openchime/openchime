/* The graphical client's shared state and the hooks main.c sets: the window,
 * the client and its model, the selection and the view, the scale, the
 * preferences' values, the clock, invalidation, and the dispatchers features
 * reach through ocg_ui_command and the trampolines (CLIENT.md, "Components"). */
#ifndef OCG_UI_H
#define OCG_UI_H

#include <SDL3/SDL.h>         /* the window, input, timers, clipboard text (ARCH-80) */
#include "ocs/clock.h"
#include "ocg/platform.h"         /* what the platform supplies (one directory each) */
#include "ocg/keys.h"             /* OCK_* key names, mapped from SDL once */
#include "ocg/a11y.h"             /* the accessibility tree the platform exposes (REQ-269) */
#include <math.h>
#include <signal.h>
#include <stdarg.h>          /* va_list — the crash breadcrumb ring */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include <dirent.h>          /* the crash rings a previous run left */
#include <sys/stat.h>        /* what the attachment tray is handed */
#include "oca/client.h"
#include "oca/net.h"          /* oca_net_probe: how a workspace signs people in */
#include "ocs/thread.h"
#include "oca/signin.h"       /* a browser sign-in resumed from its result (the web client) */
#include "ocp/secret.h"
#include "oca/model.h"
#include "oct/notify.h"
#include "oca/complete.h"   /* shared @user / #channel / :emoji: completion */
#include "ocg/harness.h"    /* the test harness's line to its driver (--harness) */
#include "ocw/scopes.h"     /* the scope catalog an agent's token is minted from */
#include "oct/mention.h"    /* the same @mention scanner the daemon resolves with */
#include "oct/richtext.h"   /* the shared *bold* / _italic_ / `code` parser (ARCH-100) */
#include "oct/lexer.h"      /* the snippet tokenizer (REQ-226) */
#include "oct/todo.h"       /* what a "/todo" message makes */
#include "oca/table.h"      /* a table as a grid: the composer's cards and the table editor (MARKDOWN.md §1a) */
#include "oct/searchq.h"    /* the same query parser the core sends to the daemon */
#include "oca/resolve.h"
#include "oca/store.h"            /* peek a stored session token (skip the sign-in box) */
#include "oca/permalink.h"        /* openchime:// links, both forms (CLIENT.md "Links") */
#include "ocs/port.h"          /* ocs_mkdir, ocs_localtime_r */
#include "ocw/protocol.h"         /* OCW_CHANNEL_KIND_DM, OCW_PRESENCE_* */
#include "ocw/build_id.h"         /* OCW_BUILD_ID: About OpenChime */
#include "oca/releasenotes.h"     /* What's new: this build's release notes */
#include "ocg/theme.h"
#include "ocg/typeface.h"
#include "ocg/motion.h"           /* Reduce motion (REQ-269) */
#include "ocp/osnotify.h"    /* OS notifications, per platform (REQ-138) */
#include "ocp/feedback.h"    /* in-app toasts and banners (REQ-263) */
#include "ocp/icons.h"            /* baked Lucide vector icons (cross-platform) */
#include "ocv/capture.h"       /* video messages: the camera list (REQ-163) */
#include "ocv/recorder.h"      /* ...recording (REQ-162) */
#include "ocv/player.h"        /* ...and playback (REQ-165) */
#include "ocv/audio_dev.h"        /* ...and the microphone list */
#include "ocvo/dictate.h"       /* voice input (REQ-296) */
#include "occ/engine.h"   /* calls (REQ-150, REQ-301-305) */
#include "ocg/gfx.h"              /* portable primitives over the SDL renderer (ARCH-107) */
#include "ocs/env.h"            /* the development inputs */
#include "oca/emoticon.h"       /* typed emoticons (compose.emoticons) */
#include "oca/spoken.h"         /* what a message says to a screen reader (REQ-269) */
#include "st/sdltext.h"          /* portable text layout/hit-testing (ARCH-106) */
#include "stb_image_write.h"    /* the PNG of a copied image (ext_stbiw) */



#define OCG_UIS(x) ((x) * ocg_ui_text_scale())

#define OCG_UISW(x) ((x) * ocg_ui_shell_scale())

#define OCG_RAIL_W      OCG_UISW(70.0f)     /* pixel-matched to the Slack rail reference */

/* The sidebar's width: a person's to drag (ocg_ui_sidebar_pts), in unscaled
 * points, 250 unless changed. */
#define OCG_SIDEBAR_W   OCG_UISW(ocg_ui_sidebar_pts())
#define OCG_SIDEBAR_PTS_DEFAULT 250.0f
#define OCG_SIDEBAR_PTS_MIN     180.0f
#define OCG_SIDEBAR_PTS_MAX     480.0f
#define OCG_CMD_SIDEBAR_RESET   2651   /* the width back to 250, saved */

/* The right-hand CONTEXT pane. It holds what is true about *people* in this
 * conversation — the member list, and a person's card when you open one. Your
 * OWN account (preferences, shortcuts, workspaces, notification settings) is a
 * modal instead: those interrupt, they are not context for what you are reading.
 * 300 rather than the original 220 because a profile does not fit in 220 and
 * will fit less as REQ-240/241 add fields. */
#define OCG_MEMBERS_W   OCG_UISW(300.0f)

#define OCG_VM_UP() (ocg_ui_vm() && !ocg_ui_vm_away())

#define OCG_RAIL_N_ITEMS ((int)(sizeof ocg_ui_rail_items / sizeof ocg_ui_rail_items[0]))

/* ---- the composer: our own editor (ARCH-98) ------------------------
 *
 * It was a native RichEdit, chosen by ARCH-82 for good reasons — editing, IME,
 * selection, clipboard and undo for free. ARCH-98 amends that, and the cost is
 * paid here: all of it is written by hand below. What it buys:
 *
 *   - COLOUR emoji in the field. RichEdit draws through GDI, so the same
 *     character looked washed out in the composer and correct in the picker, on a
 *     reaction chip and in the transcript — three surfaces against one.
 *   - a placeholder that EXISTS in the scene rather than being over-painted with
 *     GDI after the control finished (which was invisible to every capture until
 *     an explicit WM_PRINTCLIENT arm was added for it).
 *   - custom emoji, mention highlighting and eventually rich text (REQ-220) in
 *     the field, all of which need a layout we own.
 *
 * There is no child window: the text is part of the drawn scene and the MAIN
 * window owns the keyboard while `ocg_field_ed_focus()` is set. That is what makes the
 * caret, the selection and the composition string ours to draw — and it is why
 * every native-child rule in ocg_ui_layout_natives no longer applies to the composer.
 *
 * IME is the named risk. The composition string
 * is drawn inline with an underline and the candidate window is positioned at the
 * caret; what cannot be self-verified here is how it behaves for CJK input on a
 * machine whose author does not use it, and that is recorded rather than claimed.
 */
#define OCG_ED_MAX   4000        /* UTF-16 units; a message, not a document */

/* UTF-16 is the composer's unit (the a11y publisher and every IME speak it);
 * sdltext speaks bytes. The type is spelled out so the file is the same on a
 * platform whose ocg_wch is four bytes. */
typedef uint16_t ocg_wch;

/* Integer rectangles and points in device pixels, the unit windows and the
 * accessibility tree are measured in. */
typedef struct { int32_t left, top, right, bottom; } ocg_irect;

/* A window this application draws: the main one, and the small ones a
 * notification, a recording or a share puts up beside it. Every event names
 * the window it is for; every drawing call names the gfx it draws through. */
typedef struct ocg_window {
    SDL_Window   *sdl;
    SDL_Renderer *ren;
    ocg_gfx          *g;
} ocg_window;

enum { OCG_VIEW_HOME = 0, OCG_VIEW_DMS, OCG_VIEW_ACTIVITY, OCG_VIEW_FILES, OCG_VIEW_LATER,
       OCG_VIEW_DRAFTS, OCG_VIEW_NEWMSG, OCG_VIEW_ADMIN, OCG_VIEW_THREADS, OCG_VIEW_DIRECTORY,
       /* Not a rail item either: a call, reached from the Calls section, the
        * header's call button, the in-call strip or an invitation (REQ-303). */
       OCG_VIEW_CALL,
       /* Calls home (CALLS.md §1): running, invited and past calls, and New
        * call; and one call's page -- its people, times, timeline, chat,
        * recording and transcript. Reached from the sidebar's Calls row. */
       OCG_VIEW_CALLS, OCG_VIEW_CALLPAGE,
       /* Not a rail item: a private DM (PRIVATE-DM.md), reached from its row in the
        * Home sidebar, a person's profile or an invitation. */
       OCG_VIEW_COUNT,
       /* Not a rail destination: the sign-in screen, which owns the whole window
        * (no rail, no sidebar, no composer) until there is a session. */
       OCG_VIEW_SIGNIN = 100 };

enum { OCG_DRAFT_TEXT_MAX = 4001 };       /* OCG_ED_MAX + 1, asserted where OCG_ED_MAX is defined */

enum { OCG_SNDV_DEFAULT = 0, OCG_SNDV_IM, OCG_SNDV_MAIL, OCG_SNDV_REMINDER, OCG_SNDV_SILENT, OCG_SNDV_COUNT };
/* The events a sound is chosen for (REQ-138): Preferences owns the choices. */
enum { OCG_OCSND_MESSAGE = 0, OCG_OCSND_PRIORITY, OCG_OCSND_DM, OCG_OCSND_CALL, OCG_OCSND_COUNT };

enum { OCG_TAB_MESSAGES = 0, OCG_TAB_FILES, OCG_TAB_PINS, OCG_TAB_ABOUT, OCG_TAB_COUNT,
       OCG_TAB_LINK = OCG_TAB_COUNT };   /* a bookmark shown as a tab (ocg_ui_tab_link), after the fixed ones */

enum { OCG_MENU_NONE = 0, OCG_MENU_WS, OCG_MENU_PROFILE, OCG_MENU_NEW, OCG_MENU_SWITCHER, OCG_MENU_SECTION,
       OCG_MENU_MSG, OCG_MENU_MEMBER, OCG_MENU_CHANNEL, OCG_MENU_THUMB, OCG_MENU_SCHED, OCG_MENU_THREAD, OCG_MENU_DRAFT,
       OCG_MENU_SUMMARIZE, OCG_MENU_AUDIT, OCG_MENU_RAIL, OCG_MENU_BOOKMARK, OCG_MENU_SPELL, OCG_MENU_HISTORY };

typedef struct { int act; int icon; const char *label; int admin; const char *name; } ocg_rail_items;

/* What the context pane is currently showing. MEMBERS is the resting state; the
 * others are pushed on top of it and pop back with the header's back arrow. */
/* OCG_RP_APPVIEW: an app's modal or Home tab (appviews.h). */
enum { OCG_RP_MEMBERS = 0, OCG_RP_PROFILE, OCG_RP_REACTORS, OCG_RP_SUMMARY, OCG_RP_VOTERS, OCG_RP_APPVIEW };

/* The program's dispatchers (dispatch.c, main.c), which the features reach
 * through the trampolines of the same name in ui.c: main() fills this before
 * anything runs (CLIENT.md, "Components"). */
typedef struct {
    void (*dispatch)(ocg_window *hwnd, int cmd);
    void (*run_kind)(ocg_window *hwnd, int kind, int cmd);
    void (*pump)(void);
    void (*confirmed)(ocg_window *hwnd);
    void (*modal_enter)(ocg_window *hwnd, int *flag);
    void (*modal_finish)(int save);
    void (*close_overlays)(void);
    void (*select_channel)(uint64_t cid);
    void (*scene_scale_apply)(void);
    void (*contrast_sys_read)(void);
    void (*picker_open)(ocg_window *hwnd, uint64_t mid);
    void (*picker_close)(ocg_window *hwnd);
    void (*picker_choose)(ocg_window *hwnd, const char *emoji);
    int (*picker_click)(ocg_window *hwnd, int x, int y);
    void (*paint_now)(void);
    void (*layout_natives)(ocg_window *hwnd);
    void (*app_quit)(ocg_window *hwnd);
    int (*main_is_conversation)(void);
    void (*pdm_start)(uint64_t uid, const char *text);
    void (*call_forget)(oca_client *c);
    void (*palette_close)(ocg_window *hwnd);
    void (*open_conversation_at)(ocg_window *hwnd, uint64_t chan, uint64_t mid);
    void (*switch_workspace)(ocg_window *hwnd, const char *ws, const char *cred);
    int (*permalink_follow)(ocg_window *hwnd, const char *text);
    void (*layout_signin)(ocg_window *hwnd);
    void (*toast_action_perform)(char *p2);
    void (*toast_action_run)(int action);
    void (*layout_find)(ocg_window *hwnd);
} ocg_hooks;

static const ocg_rail_items ocg_ui_rail_items[] = {
    { OCG_VIEW_HOME,     OCP_ICON_HOME,     "Home",     0, "home"     },
    { OCG_VIEW_DMS,      OCP_ICON_DMS,      "DMs",      0, "dms"      },
    { OCG_VIEW_ACTIVITY, OCP_ICON_BELL,     "Activity", 0, "activity" },
    { OCG_VIEW_FILES,    OCP_ICON_FILE,     "Files",    0, "files"    },
    { OCG_VIEW_LATER,    OCP_ICON_BOOKMARK, "Later",    0, "later"    },
    /* Drafts is NOT here. It briefly was, and that was wrong: Slack reaches
     * "Drafts & sent" from a row at the top of the HOME SIDEBAR, beside Threads
     * and Directories, not from a sixth rail destination. REQ-223 said so before
     * it was built. See the destinations shelf in ocg_sidebar_draw_sidebar. */
    { OCG_VIEW_ADMIN,    OCP_ICON_SETTINGS, "Admin",    1, "admin"    },
};

/* The window needs painting. Coalesced: the loop paints once when the queue
 * is empty, however many places asked. */
int ocg_ui_dirty(void);
void ocg_ui_dirty_set(int v);
/* THE SCENE STARTS BELOW THE TOP BAR. While the bar is shown, the scene --
 * rail, sidebar, every view, pane, menu, modal and popover -- is drawn this
 * many DIPs down (gfx_set_origin), the pointer is moved up by as much before
 * any handler sees it, and the accessibility tree, the input-method area and
 * the window size the scene is told are moved to match. So the scene keeps its
 * own coordinates, and the bar lives above its zero, at negative y. */
float ocg_ui_scene_dy(void);
void ocg_ui_scene_dy_set(float v);
float ocg_ui_scene_inset(void);
void ocg_ui_scene_inset_set(float v);
unsigned ocg_ui_dpi(void);
void ocg_ui_dpi_set(unsigned v);
/*
 * ARCH-97 scales the FONTS with the text-size preference and the per-window zoom,
 * and deliberately leaves "block margins" alone — which is right for the space
 * BETWEEN messages, since that is what the density setting governs.
 *
 * It was wrong for the boxes that CONTAIN text. A row whose height is a constant
 * while its label grows is a clipping bug waiting for somebody to change a
 * setting, and at Largest text every list in the app clipped its own descenders,
 * the composer's text ran into its own buttons and the channel header lost its
 * name. So: a box that holds text scales with the text; the gap between boxes is
 * still density's business.
 *
 * `g_text_scale` is declared here, ahead of the metrics, because they are macros
 * and every use site expands against it.
 *
 * 1.0 until the first scale_apply, and the initialiser is load-bearing: every
 * metric below expands against this, so a zero here makes every row, header and
 * avatar zero-sized at the first paint — degenerate geometry handed to the
 * renderer rather than nothing drawn. */
float ocg_ui_text_scale(void);
void ocg_ui_text_scale_set(float v);
/* The COLUMN widths scale too — a sidebar that stays 250 while its rows grow
 * reads as cramped beside everything else, and Slack grows its. But a width has
 * a limit a height does not: the rail and the sidebar together must still leave
 * the conversation something to live in, and at 240 DPI with Largest text the
 * unclamped pair took 527 of a 600 DIP window and squeezed the transcript to
 * nothing. So widths use a scale CAPPED against the window — never below 1.0,
 * since that is the design size. */
float ocg_ui_shell_scale(void);
/* The sidebar's width in points: what was chosen, held to 180..480, and
 * narrower still when the conversation would be left under 360 points of the
 * window last painted (ocg_ui_sidebar_window_set). */
float ocg_ui_sidebar_pts(void);
void  ocg_ui_sidebar_pts_set(float pts);
void  ocg_ui_sidebar_window_set(float w, float h);
/* The strip over the sidebar's right edge that resizes it: 6 points across,
 * the window's height below the top bar. 0 while a dialog covers it. */
int   ocg_ui_sidebar_strip(float *l, float *t, float *r, float *b);
/* The chosen width as the client setting `sidebar_width`: saved, and read. */
#define OCG_SIDEBAR_SETTING_KEY "sidebar_width"
void  ocg_ui_sidebar_save(void);
int ocg_ui_form_open(void);
int *ocg_ui_form_open_ref(void);
void ocg_ui_form_open_set(int v);
/* The user's skin tone (OC_SKIN_*), applied to every emoji in the catalogue
 * that takes one. A preference rather than a per-insertion choice: nobody wants
 * to re-pick their own skin tone on every reaction, which is why every reference
 * client makes it sticky and puts it on the picker. Persisted in the `gui`
 * settings bucket with the rest of the prefs. */
int ocg_ui_skin_tone(void);
void ocg_ui_skin_tone_set(int v);
oca_client *ocg_ui_client(void);
void ocg_ui_client_set(oca_client *v);
#define OCG_UI_HOST_CAP 256
char *ocg_ui_host(void);                                /* OCG_UI_HOST_CAP bytes */
uint64_t ocg_ui_sel(void);
void ocg_ui_sel_set(uint64_t v);
#define OCG_UI_BACKFILLED_MAX 512
uint64_t *ocg_ui_backfilled(void);                      /* OCG_UI_BACKFILLED_MAX of them, ocg_ui_n_backfilled() set */
int ocg_ui_n_backfilled(void);
void ocg_ui_n_backfilled_set(int v);
/* Preferences (REQ-261). Client-side display choices, synced through the
 * daemon's `gui` settings bucket so they follow the account to another machine —
 * a client writes no files (ARCH-88), so this bucket is the only place they can
 * live. Server-side behaviour (per-channel notification level, DND) stays on its
 * own surfaces; this pane is deliberately only what the client itself decides. */
int ocg_ui_prefs_open(void);
int *ocg_ui_prefs_open_ref(void);
void ocg_ui_prefs_open_set(int v);
/* Profile pane. Viewing a person was impossible from anywhere: clicking
 * a member opened a DM and that was the whole interaction. Richer fields (avatar
 * image, email, timezone, title) are REQ-240; this shows what the
 * roster actually knows today rather than inventing placeholders for them. */
uint64_t ocg_ui_profile_uid(void);
void ocg_ui_profile_uid_set(uint64_t v);
int ocg_ui_pref_time24(void);
void ocg_ui_pref_time24_set(int v);
int ocg_ui_menu(void);
void ocg_ui_menu_set(int v);
/* Remove unused: the dialog that takes the day, over the Workspaces dialog. */
int ocg_ui_wsu_open(void);
int *ocg_ui_wsu_open_ref(void);
void ocg_ui_wsu_open_set(int v);
/* Channel properties: a channel's details and settings in one dialog (chprops.h). */
int ocg_ui_chprops_open(void);
int *ocg_ui_chprops_open_ref(void);
void ocg_ui_chprops_open_set(int v);
/* Reduce motion (REQ-269, motion.h): Off, On, or Follow system, the default.
 * The system's answer is read at start and whenever the window gains focus. */
int ocg_ui_pref_motion(void);
void ocg_ui_pref_motion_set(int v);
/* High contrast (REQ-262, theme.h): Off, On, or Follow system, the default,
 * the same pattern as Reduce motion. The system's answer is read at start,
 * whenever the window gains focus and when the system's theme changes. */
int ocg_ui_pref_contrast(void);
void ocg_ui_pref_contrast_set(int v);
/* Accessibility's "Remind me to describe images" (prefs.c saves it): on unless turned off. */
int ocg_ui_pref_alt_remind(void);
void ocg_ui_pref_alt_remind_set(int v);
void ocg_ui_sys_contrast_set(int v);
ocg_hooks *ocg_ui_main_hooks(void);
oca_client *ocg_ui_call_client(void);
void ocg_ui_call_client_set(oca_client *v);
uint64_t ocg_ui_call_view_ch(void);
void ocg_ui_call_view_ch_set(uint64_t v);
/* The pre-join screen (CALLS.md §2): up, for which call, and how to join. */
int ocg_ui_pj_open(void);
int *ocg_ui_pj_open_ref(void);
void ocg_ui_pj_open_set(int v);
int ocg_ui_cpick_open(void);
int *ocg_ui_cpick_open_ref(void);
void ocg_ui_cpick_open_set(int v);
int ocg_ui_call_chat_hidden(void);
void ocg_ui_call_chat_hidden_set(int v);
int ocg_ui_sch_y(void);
void ocg_ui_sch_y_set(int v);
int ocg_ui_sch_m(void);
void ocg_ui_sch_m_set(int v);
int ocg_ui_sch_d(void);
void ocg_ui_sch_d_set(int v);
int ocg_ui_rp_mode(void);
/* While a key event is handled, the modifiers held when that key was pressed
 * (its own e->key.mod), not the keyboard's state now. The browser hands SDL its
 * keys in batches, between frames: a quick Ctrl+, arrives as Ctrl down, comma
 * down, comma up, Ctrl up in one batch, and by the time the comma is handled
 * SDL_GetModState() already has Ctrl released, so the chord read as a bare
 * comma. -1 outside a key event. */
int ocg_ui_event_mods(void);
void ocg_ui_event_mods_set(int v);
/* The VIEW and the channel Files TAB share one model flag (filelist_open), so
 * whoever opened it has to close it. Leaving the view by any route — rail, More
 * flyout, palette, a menu command, clicking a file — used to leave the flag set,
 * and Home then rendered the FILE LIST where the transcript belongs, with no
 * composer. Recorded here and released in one place (files_view_sync) rather
 * than at each of the two dozen sites that assign g_view. */
int ocg_ui_filelist_from_view(void);
void ocg_ui_filelist_from_view_set(int v);
oca_rail_opts *ocg_ui_rail(void);
uint64_t ocg_ui_lightbox(void);
void ocg_ui_lightbox_set(uint64_t v);
/* The video message overlay (recording card or player) is up; see draw_video_overlay. */
int ocg_ui_vm(void);
void ocg_ui_vm_set(int v);
/* A screen recording is counting down, recording or finishing: the card and its
 * backdrop step aside so the screen can be used, and the recording bar stands in
 * for them. The overlay neither draws nor takes input while this is set. */
int ocg_ui_vm_away(void);
void ocg_ui_vm_away_set(int v);
/* The viewer: which snippet, and its tokens, lexed once when it opened. */
int ocg_ui_sv_open(void);
int *ocg_ui_sv_open_ref(void);
void ocg_ui_sv_open_set(int v);
/* View source: a message's body exactly as stored, unrendered, in a card of its
 * own. A copy of the body, not a pointer into the model, which can be rebuilt
 * while the card is open. */
int ocg_ui_src_open(void);
int *ocg_ui_src_open_ref(void);
void ocg_ui_src_open_set(int v);
int ocg_ui_sessions_open(void);
int *ocg_ui_sessions_open_ref(void);
void ocg_ui_sessions_open_set(int v);
int ocg_ui_confirm_open(void);
int *ocg_ui_confirm_open_ref(void);
void ocg_ui_confirm_open_set(int v);
/* Command palette. Every action on the rail and in the menus is
 * mouse-only today; this is the same catalogue reached by keyboard, plus
 * channel and DM quick-switch so Ctrl+K also answers "take me to X". */
int ocg_ui_pal_open(void);
void ocg_ui_pal_open_set(int v);
/* Workspaces manager. The switcher is for going somewhere; this is for managing
 * what is on the device — including the only way to REMOVE a workspace, which
 * REQ-012 requires and the GUI had no surface for at all (the TUI had one). */
int ocg_ui_wsmgr_open(void);
int *ocg_ui_wsmgr_open_ref(void);
void ocg_ui_wsmgr_open_set(int v);
/* Notification-prefs review + the shortcut sheet. */
int ocg_ui_notify_open(void);
int *ocg_ui_notify_open_ref(void);
void ocg_ui_notify_open_set(int v);
/* Notification-prefs review + the shortcut sheet. */
int ocg_ui_keys_open(void);
int *ocg_ui_keys_open_ref(void);
void ocg_ui_keys_open_set(int v);
/* About OpenChime: which build this client is and which the daemon is, to read
 * off one screen and copy into a report. */
int ocg_ui_about_open(void);
int *ocg_ui_about_open_ref(void);
void ocg_ui_about_open_set(int v);
/* The status dialog (bespoke modal body, not the generic form): its emoji is
 * PICKED, its text suggested, its clear-after chip prefilled from the live
 * expiry. ocg_status_emoji() and ocg_field_status_edit() are declared beside the picker,
 * which fills the one and refocuses the other. */
int ocg_ui_status_open(void);
int *ocg_ui_status_open_ref(void);
void ocg_ui_status_open_set(int v);
int ocg_ui_sch_open(void);
int *ocg_ui_sch_open_ref(void);
void ocg_ui_sch_open_set(int v);
int ocg_ui_sch_insert(void);
void ocg_ui_sch_insert_set(int v);
int ocg_ui_sr_open(void);
int *ocg_ui_sr_open_ref(void);
void ocg_ui_sr_open_set(int v);
int ocg_ui_jc_open(void);
int *ocg_ui_jc_open_ref(void);
void ocg_ui_jc_open_set(int v);
int ocg_ui_pc_open(void);
int *ocg_ui_pc_open_ref(void);
void ocg_ui_pc_open_set(int v);
int ocg_ui_te_open(void);
void ocg_ui_te_open_set(int v);
/* The time dropdown. Slack's is a scrolling list of half-hours, which the action
 * menus cannot be: they are a fixed panel capped at 28 items and 48 would neither
 * fit the array nor the screen. So this is its own small control — the same
 * widget Slack uses, not a different design.
 *
 * `field` is what is being edited: 0/1 the base window's start/end, else
 * 2 + day*2 + (0 start, 1 end). */
int ocg_ui_tp_open(void);
void ocg_ui_tp_open_set(int v);
int ocg_ui_show_members(void);
void ocg_ui_show_members_set(int v);
int ocg_ui_tab(void);
void ocg_ui_tab_set(int v);
/* Emoji picker. One panel serves two callers: with g_pick_mid == 0 it
 * inserts into the composer, otherwise it reacts to that message — the same
 * catalogue either way, so the reaction set is no longer six hardcoded glyphs. */
int ocg_ui_pick_open(void);
void ocg_ui_pick_open_set(int v);
int ocg_ui_view(void);
void ocg_ui_view_set(int v);
/* Overflow "More": items that didn't fit, revealed in a flyout. */
int ocg_ui_more_open(void);
void ocg_ui_more_open_set(int v);

/* Views that show the channel sidebar + transcript + composer.
 *
 * Deliberately 0 during sign-in even when the shell is drawn behind the
 * card (ocg_workspaces_si_overlay()): this gates the composer and the find box, and leaving
 * them live would take input meant for the sign-in card. `ocg_dispatch_shell_visible` is the
 * drawing question; this is the input question. */
/* Activity joins Home and DMs: its list is the second column and the middle one
 * stays the conversation (ARCH-94), so clicking an item shows you the thread
 * from that point rather than replacing the transcript with a page. */
/* Renamed from view_has_sidebar(): once Files grew a column of its own, "has a
 * sidebar" and "is the transcript shell" stopped being the same question, and
 * every caller below means the second one — the channel list, the header
 * buttons, the message rows. Ask ocg_dispatch_sidebar_kind() for the first. */
int ocg_ui_transcript_shell(void);
/* Is the middle column the DM PERSON LIST — the index, or the "New direct
 * message" picker — rather than a conversation?
 *
 * A function because this expression was written out THREE times: twice inline
 * in render_scene and a third time, spelled differently, inside
 * ocg_dispatch_main_main_is_conversation(). ocg_dispatch_sidebar_kind()'s comment above says why that is worse
 * than it looks — an expression repeated is a rule waiting to be applied in one
 * place and not another — and it duly was: the search box asked none of them,
 * so leaving search open and walking to DMs floated the search box (a native
 * EDIT then) over the third person in the picker. Anything that depends on
 * what the middle column HOLDS asks here. */
int ocg_ui_dm_index_view(void);
/* THE CLIENT'S ONE CLOCK. Every age, debounce, blink, animation and "5 min
 * ago" in this file is measured against these two, never the system's directly,
 * so a test harness can set and step them (--harness): with the clock held,
 * nothing on screen changes until the harness says time has passed.
 *
 * ocg_ui_now_ms() is the monotonic clock, ocg_ui_app_time() the wall clock, both the one
 * clock (libs/ocsys/src/ocs/clock.h) the core reads too. Held, both read what the harness
 * set. */
uint64_t ocg_ui_now_ms(void);
time_t   ocg_ui_app_time(void);
void ocg_ui_invalidate(void);
/* UTF-8 <-> UTF-16 (the composer's unit). ocg_ui_to_w returns the unit count without
 * the terminator; ocg_ui_to_u8 the byte count without it. Both always terminate. */
int ocg_ui_to_w(const char *s, ocg_wch *out, int cap);
int ocg_ui_to_u8n(const ocg_wch *w, int wn, char *out, size_t cap);
int ocg_ui_to_u8(const ocg_wch *w, char *out, size_t cap);
int ocg_ui_wlen(const ocg_wch *w);
int ocg_ui_wcmp(const ocg_wch *a, const ocg_wch *b);
void ocg_ui_wcpyn(ocg_wch *d, const ocg_wch *s, int cap);
/* The window's client area in device pixels (what the scene is laid out in,
 * before OCG_DIPF): the window less the top bar, which is not the scene's. */
void ocg_ui_client_rect(ocg_window *w, ocg_irect *rc);
/* UTF-16 units a UTF-8 byte range needs (surrogate pairs count two). */
int ocg_ui_to_w_count(const char *s, int bytes);
void ocg_ui_shell_scale_update(float client_w_dip, float client_h_dip);
/* Copy option `idx` out of a "a|b|c" list. Returns 0 when idx is past the end. */
int ocg_ui_sel_opt(const char *hint, int idx, char *out, size_t cap);
/* ...and back: the id to send for option `idx` ("" for automatic). */
const char *ocg_ui_voice_id_at(const oca_model *m, int idx);
int ocg_ui_sel_count(const char *hint);
/* `e` with the chosen tone applied, into a caller-owned buffer. Falls back to
 * the base character for anything that does not take a tone, so callers need no
 * branch of their own. */
const char *ocg_ui_toned(const oca_emoji *e, char *buf, size_t cap);
void ocg_ui_motion_sys_read(void);
int  ocg_ui_motion_reduced(void);
int  ocg_ui_contrast_on(void);
const oca_model *ocg_ui_model(void);
/* Our own tenant role (for gating admin actions); OCW_ROLE_MEMBER if unknown. */
uint8_t ocg_ui_self_role(const oca_model *m);
/* User groups (REQ-307), as the daemon decides them: owners and admins make and
 * manage any; where the workspace lets members make groups
 * (members_create_groups), a member makes them and manages those they made. */
int ocg_ui_groups_may_create(const oca_model *m);
int ocg_ui_group_may_manage(const oca_model *m, uint64_t created_by);
const char *ocg_ui_role_label(uint8_t role);
int ocg_ui_already_backfilled(uint64_t cid);
/* Something is covering the MIDDLE column. Modals are not here: they cover the
 * whole window and are handled ahead of everything (see ocg_dispatch_draw_modal). Nor is the
 * context pane (profile, reactors) — it sits BESIDE the transcript rather than
 * over it, so the transcript stays live and hoverable while it is open. */
int ocg_ui_any_overlay(const oca_model *m);
/* Is a floating surface between the pointer and the shell? Hover must not track
 * the pointer under a menu, the emoji picker, the palette, a flyout, the time
 * dropdown, the lightbox or a modal — rows lighting up around an open menu was
 * the visible symptom. ocg_ui_window_is_covered() is the whole-window subset of this;
 * it lives later in the file and gates the drawn fields rather than hover. */
int ocg_ui_pointer_blocked(void);
/* Are quiet hours in force RIGHT NOW (REQ-131)? The window is minutes since local
 * midnight and may WRAP past midnight (22:00–07:00), which is the case a naive
 * start<=now<=end gets wrong — and the case people actually configure.
 *
 * The daemon owns the same test for the push decision (ocd_push_dnd_active); this is
 * the client's own read for what to SHOW. They agree because the rule is simple and
 * both are written from the same two fields — if it ever grows, it belongs in
 * libs/octext/ like the mention scanner. */
int ocg_ui_dnd_now(const oca_model *m);
/* A channel's display name into `out` ("# general" / "@ bob"). */
void ocg_ui_channel_label(const oca_model *m, const oca_channel *c, char *out, size_t cap);
/* Pick a sensible default channel once the list arrives. */
void ocg_ui_ensure_selection(const oca_model *m);
/* Set once by main() before anything runs; a feature asks for a command or a
 * turn of the event loop through these. */
/* The preferred microphone checked before voice input, routed to the
 * calls component, which voice input does not include. */
#define OCG_CMD_DEVICE_CHECK_MIC 2656
void ocg_ui_command(ocg_window *w, int cmd);
/* Delete your newest message in the conversation, as its Delete does: Ctrl+Z
 * in an empty message box. */
#define OCG_CMD_UNSEND_LAST 2650

/* Focus mode (oca/focus.h): its state, the app's for as long as it runs, and
 * the commands that start it (asking how long) and end it. */
#include "oca/focus.h"
oca_focus *ocg_ui_focus(void);
#define OCG_CMD_FOCUS      2653
#define OCG_CMD_FOCUS_END  2654

/* Away when idle: whether the away showing was set by hand (never undone by
 * input) or by the app (undone by input). */
int  ocg_ui_away_manual(void);
void ocg_ui_away_manual_set(int on);
int  ocg_ui_away_auto(void);
void ocg_ui_away_auto_set(int on);
void ocg_ui_command_kind(ocg_window *w, int kind, int cmd);
void ocg_ui_pump_once(void);
/* A confirm dialog answered yes: its action, which main.c runs. */
void ocg_ui_confirmed(ocg_window *w);
void ocg_ui_modal_enter(ocg_window *hwnd, int *flag);
void ocg_ui_modal_finish(int save);
void ocg_ui_close_overlays(void);
void ocg_ui_select_channel(uint64_t cid);
void ocg_ui_scene_scale_apply(void);
void ocg_ui_contrast_sys_read(void);
void ocg_ui_picker_open(ocg_window *hwnd, uint64_t mid);
void ocg_ui_picker_close(ocg_window *hwnd);
void ocg_ui_picker_choose(ocg_window *hwnd, const char *emoji);
int ocg_ui_picker_click(ocg_window *hwnd, int x, int y);
void ocg_ui_paint_now(void);
void ocg_ui_layout_natives(ocg_window *hwnd);
void ocg_ui_app_quit(ocg_window *hwnd);
int ocg_ui_main_is_conversation(void);
void ocg_ui_pdm_start(uint64_t uid, const char *text);
void ocg_ui_call_forget(oca_client *c);
void ocg_ui_palette_close(ocg_window *hwnd);
void ocg_ui_open_conversation_at(ocg_window *hwnd, uint64_t chan, uint64_t mid);
void ocg_ui_switch_workspace(ocg_window *hwnd, const char *ws, const char *cred);
int ocg_ui_permalink_follow(ocg_window *hwnd, const char *text);
void ocg_ui_layout_signin(ocg_window *hwnd);
void ocg_ui_toast_action_perform(char *p2);
void ocg_ui_toast_action_run(int action);
void ocg_ui_layout_find(ocg_window *hwnd);
/* "15 mins" / "Yesterday" / "12 Jul" — a DM list is scanned, and an absolute
 * timestamp on every row makes it a table to read rather than a list to skim. */
/* "Today" / "Yesterday" / a date — the grouping Slack's Sent list uses, and the
 * only thing a list spanning days needs to say about when. */
void ocg_ui_rel_day(uint64_t ms, char *out, size_t cap);
void ocg_ui_rel_time(uint64_t ms, char *out, size_t cap);
/* A device remembered by a hash of its id (prefs o:/p:): short enough for the
 * synced settings, and an id another machine does not have simply matches
 * nothing there, which means that machine's default. */
uint32_t ocg_ui_hash32(const char *s);
/* The engine is in a call for the client on screen. */
int ocg_ui_call_here(const oca_model *m);
uint64_t ocg_ui_wall_ms(void);
/* The conversation shown is an encrypted DM: what reads its text on the server
 * (search, previews, summaries, read-aloud, voice input) and what sends a file
 * or quotes it elsewhere is not offered in it. */
int ocg_ui_conv_is_e2e(void);
/* The conversation shown is an encrypted DM that has ended, or whose session is
 * not on this device: what was said in it stands as it is, with no reply,
 * reaction, edit or delete offered (the daemon refuses them too). */
int ocg_ui_conv_e2e_locked(void);
/* Where the call view's conversation panel starts, for a window `W` wide, or 0
 * when it is not shown: folded away, no conversation selected for it, or no
 * room beside the call. Drawn and laid out (ocg_composer_layout_composer) from this alone. */
float ocg_ui_call_chat_left(float W);
/* The reader's local midnight `days_back` days before today, in ms. */
uint64_t ocg_ui_local_day_start(int days_back);
/* "2026-05-03", "3 May" or "May 3 2026": the local midnight of that day, or 0. */
uint64_t ocg_ui_parse_day(const char *s);
/* How wide the members pane is RIGHT NOW — 0 when it is asked for but will not
 * fit. One function because the drawing pass and the composer layout each used
 * to decide this for themselves with the same expression, and an expression
 * repeated in two places is a rule waiting to be applied in one of them. */
float ocg_ui_members_w(float client_w_dip);
/* Does something own the whole window right now? A ocg_field underneath it must be
 * hidden, so it cannot take input meant for the cover — see ocg_ui_layout_natives. */
int ocg_ui_window_is_covered(void);
/* Switch channel tab. Each tab owns the sub-view it names, so entering
 * one closes the others rather than stacking overlays — the state the tab strip
 * displays and the state the transcript renders are the same variable. */
void ocg_ui_select_tab(int t);
/* The bookmark tab `id`: its message shown in place, with its files and replies,
 * or its address on a card (linktab.h). */
void ocg_ui_select_link_tab(uint64_t id);
uint64_t ocg_ui_tab_link(void);
/* Where the message an address links to is, for this person. */
enum { OCG_LINK_ELSEWHERE = 0, OCG_LINK_HERE, OCG_LINK_UNSEEN };
int ocg_ui_link_where(const char *address);
/* The channel's bookmark `id`, when it is a tab; NULL otherwise. */
const oca_bookmark *ocg_ui_tab_bookmark(const oca_channel *c, uint64_t id);
const oca_msg *ocg_ui_find_msg(const oca_channel *c, uint64_t mid);
void ocg_ui_copy_to_clipboard(ocg_window *hwnd, const char *utf8);
/* Whether a message may be edited from here, the one test both the message
 * menu's Edit and Up in an empty message box ask: your own, not deleted, not a
 * poll (it has Edit poll) or a to-do list (a list is not edited), inside the
 * workspace's edit window (REQ-051), and not in an ended encrypted DM, which
 * stands as it is. */
int ocg_ui_msg_may_edit(const oca_model *m, const oca_msg *msg);
/* Your newest message that may be edited, where the message box posts: the open
 * thread's replies while one is open, the conversation's messages otherwise.
 * NULL when there is none. */
const oca_msg *ocg_ui_newest_editable(const oca_model *m);
/* The reader's local time `days` days from today at hh:mm, in ms; 0 if the
 * clock cannot be read. */
uint64_t ocg_ui_local_at(int days, int hh, int mm);
/* "14:30" today (tomorrow once it has passed), or "2026-05-03 14:30": the
 * moment, or 0 for neither. */
uint64_t ocg_ui_parse_when(const char *s);
/* Local wall-clock time to an instant. tm_isdst = -1 lets the C library decide
 * whether that local time falls in daylight saving, which is the question a
 * person picking "9:00 on the 3rd of November" is actually asking. */
uint64_t ocg_ui_sch_ms(int y, int m, int d, int min);
/* Far enough ahead to be a schedule rather than a send: the daemon's sweep runs
 * every few seconds, so anything nearer would effectively go out at once. */
int ocg_ui_sch_future(uint64_t at);
int ocg_ui_sch_days_in(int y, int m);
/* The first slot on the chosen day that is still ahead, or -1 if none is. */
int ocg_ui_sch_first_future_slot(void);
/* Is `t` (minutes since midnight) inside the DND window? Windows may wrap past
 * midnight, which is why this is not a plain range test. */
/* Minutes east of UTC, right now — ocs_utc_offset_min (libs/ocsys/src/ocs/port.h). This
 * file used to carry its own copy; the app-core needs the same number to refresh
 * the stored offset on connect (ARCH-103), so it moved to the header they share
 * rather than becoming a second implementation to keep in step. */

/* Am I quiet right now? The rule lives in libs/octext/src/oct/notify.c (ARCH-103), because
 * the daemon applies exactly the same one when it decides whether to notify —
 * and this file used to carry TWO divergent copies of the simpler version it
 * replaced, one for the tray and one for the header. */
int ocg_ui_dnd_active(const oca_model *m);
void ocg_ui_rp_push(int mode);
/* Leaving the summary forgets it: it is shown to the asker and kept nowhere. */
void ocg_ui_rp_pop(void);
/* A time as this client shows times everywhere else — the 12/24-hour preference
 * decides, so the schedule cannot disagree with the transcript. */
void ocg_ui_sched_time_label(uint16_t mins, char *out, size_t cap);
int ocg_ui_mod_down(int vk);
int ocg_ui_istrstr(const char *hay, const char *needle);
/* The conversation message `mid` is in: the open thread's when the selected
 * channel does not hold it, as a reaction chip resolves it. */
uint64_t ocg_ui_msg_channel_of(uint64_t mid);
void ocg_ui_rail_names(const char *names[OCG_RAIL_N_ITEMS]);
void ocg_ui_rail_opts_load(const oca_model *m);
/* 1 when it was written; 0 before the account's settings have arrived. */
int ocg_ui_rail_opts_save(const oca_model *m);
/* Workspace display name, or the host's leading label as a fallback. */
void ocg_ui_ws_display_name(const oca_model *m, char *out, size_t cap);
void ocg_ui_ws_mode_line(const oca_model *m, char *out, size_t cap);
int ocg_ui_have_camera(void);
/* A microphone to record from: an audio clip's button shows only then. */
int ocg_ui_have_mic(void);
/* Does this tab exist for this conversation?
 *
 * Pins and Files are genuinely right for a DM — the daemon's pin and file paths
 * require only membership, and a DM's two participants are members. **About is
 * not.** It draws a TOPIC row with a "Set topic…" button, while the daemon rejects
 * every UPDATE_CHANNEL on a DM outright (OCW_ERR_INVALID_CHANNEL, commented "a DM
 * has no name to rename, no topic worth setting"), so that button's only possible
 * outcome was an error. Only the admin block was gated on kind; the topic row was
 * missed. A DM's "about" is the person, and a person is right-side coded already. */
int ocg_ui_tab_applies(const oca_channel *c, int tab);
/* Two messages fall on the same local calendar day? */
int ocg_ui_same_day(uint64_t a_ms, uint64_t b_ms);
/* "Today" / "Yesterday" / "Friday, July 25" for a date divider. */
void ocg_ui_day_label(uint64_t ms, char *out, size_t cap);
void ocg_ui_human_bytes(uint64_t b, char *out, size_t cap);
/* Your-account surfaces are MODALS, not panes (the three-column rule): the left
 * column is navigation, the middle is the conversation, the right is people. Your
 * own preferences, shortcuts, workspaces and notification settings are none of
 * those — they interrupt, they are not context for what you are reading — so they
 * dim the shell and sit in a centred card you dismiss.
 *
 * They used to replace the transcript, which made "change a setting" cost you
 * your place in the conversation. */
int ocg_ui_modal_open(void);
const char *ocg_ui_store_path(void);

#endif /* OCG_UI_H */
