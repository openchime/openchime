/*
 * OpenChime's graphical client (ARCH-80/82): pure C over the client core
 * (libs/ocapp, ARCH-74), an SDL3 window drawn through gfx and sdltext.
 *
 *   openchime.exe [<workspace>]   (the sign-in the workspace offers, or a stored session)
 *
 * The core owns the network thread and the view model; the client is view and
 * input, ticked from the event loop every TICK_MS (~30 ms): tick -> read the
 * model -> draw -> dispatch intents, all on the UI thread. No product logic
 * lives here.
 *
 * This file is the program's spine: main(), which fills the hook table the
 * features reach the program through, the loop (pump), the one inbox for
 * events, the window's events, the click and key dispatch, paint() and the
 * test harness's step. The window's features are components beside it, one
 * per feature, in layers that depend only downward (CLIENT.md, "Components").
 */

#include <SDL3/SDL_main.h>    /* main() is the entry on every platform */
#include "ocn/tls.h"         /* ocn_tls_set_os_roots: the harness's root */
#ifdef __EMSCRIPTEN__
#include <emscripten.h>      /* emscripten_sleep: the harness's turn for the page */
#endif
#include "ocm/codec.h"
#include "ocs/random.h"
#include "ocg/apps.h"
#include "ocg/appviews.h"
#include "ocg/split.h"
#include "ocg/suggest.h"
#include "ocg/checklist.h"
#include "ocg/tour.h"
#include "ocg/tidy.h"
#include "ocg/versions.h"
#include "ocg/about.h"
#include "ocg/chprops.h"
#include "ocg/access.h"
#include "ocg/activity.h"
#include "ocg/admin.h"
#include "ocg/bars.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/crash.h"
#include "ocg/dispatch.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/header.h"
#include "ocg/history.h"
#include "ocg/jumpcal.h"
#include "ocg/linktab.h"
#include "ocg/lightbox.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/messagemenu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/notify.h"
#include "ocg/palette.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/reminders.h"
#include "ocg/search.h"
#include "ocg/shortcuts.h"
#include "ocg/sidebar.h"
#include "ocg/status.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"
#include "ocg/transcript.h"
#include "ocg/ui.h"
#include "ocg/voice.h"
#include "ocg/workspaces.h"
#include "ocg/wsmgr.h"

/* The tick, in ms: the GUI analogue of the TUI's poll loop. */
#define TICK_MS 30

/* The frame's margin at the scene's right and bottom, and the rounding of the
 * scene's top-left corner: the scene is a panel set into the frame. */
#define FRAME_INSET OCG_UIS(4.0f)

#define FRAME_R     OCG_UIS(8.0f)

#define DRAFT_DEBOUNCE_MS 2000

/* The AppUserModelID. A constant, not a setting: it identifies the application
 * to Windows and must match the installer's shortcut exactly. Changing it
 * orphans every notification setting a user has already made. */
#define AUMID "OpenChime.OpenChime" 

/* A conversation's notification mark: the newest message accounted for, and
 * the newest time the channel list reported when it was first seen. */
typedef struct { int slot; uint64_t cid, seen, listed_at; } notify_hw;

/* ---- openchime:// and one instance (REQ-138, ARCH-96) --------------------
 *
 * Clicking a Windows toast opens its `launch` URL, and the app already speaks
 * openchime:// permalinks -- so the notification's click needs no COM activator,
 * no registered CLSID and no LocalServer32. It reuses the thing that already
 * exists. `activationType="protocol"` is the whole mechanism.
 *
 * That leaves ONE new requirement: a click must reach the RUNNING client rather
 * than starting a second one. A named mutex answers "am I first", and the
 * second process hands its URL to the first through WM_COPYDATA and exits.
 * Worth having on its own account -- two clients on one machine fighting over
 * the same session was always possible and never intended. */
#define URL_SCHEME "openchime"

/* The Drafts row's context menu (on_rclick) and what it acts on. */
enum { DRAFT_CMD_OPEN = 2600, DRAFT_CMD_DELETE = 2601 };

/* The barrier: the daemon answers once everything this client sent before is
 * done, and the answer is folded in after every event ahead of it. What is
 * waited on is that answer, never a time. What the answers bring can prompt
 * the client to ask for more -- on a tick, or when a panel is drawn (a
 * conversation's members) -- so each round is taken in, ticked and drawn, and
 * rounds repeat until one prompted no request: then the screen is what the
 * daemon holds. The rounds draw without showing or counting a frame
 * (paint_rehearse): the command's one frame is harness_step's, after. */

static void handle_event(const SDL_Event *e);
#ifdef OC_HARNESS
static int harness_step(void);
#endif
static void main_paint(ocg_window *hwnd);
static void bar_hover(ocg_window *w, int mx, int my);
static void bar_click(ocg_window *w, int mx, int my);
static void main_app_quit(ocg_window *hwnd);
static void draw_transcript(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);
/* A new channel's cards (draw_transcript): Add people, Add a description, Add a
 * bookmark; empty where not drawn this frame. */
static ocg_rectf g_empty_cards[3];
static void on_rclick(ocg_window *hwnd, int x, int y);

/* A key the handlers claimed, so the text SDL sends for the same press is
 * not typed as well: Space held to talk, a shortcut on a letter. */
static int g_claimed_text;

static uint64_t g_next_tick;

#ifdef OC_HARNESS   /* the driven mode's state (harness.h) */
static uint64_t g_sync_next;

/* The settings the driver chose, kept over whatever a workspace's stored
 * preferences say once it signs in: -1 where it chose none. */
static int g_hs_theme = -1;

static int g_hs_textsize = -1;

static int g_hs_motion = -1;

static int g_hs_density = -1;

#endif
/* One command, answered: the harness's turn of the loop, which pump() takes
 * in place of its own (so a modal form's nested loop is driven by the driver
 * too). -1 when the driver has gone or said quit. */
#ifdef OC_HARNESS
static int *g_hs_open;           /* the command being carried out still owes its answer */
#endif

#ifdef OC_HARNESS
static uint64_t  g_frames;      /* frames shown, which each answer names */
#endif

static int       g_rehearse;    /* paint draws without showing or counting (paint_rehearse) */

#ifdef OC_HARNESS
static uint8_t  *g_shot;

static int       g_shot_w;

static int       g_shot_h;
#endif

/* The URL under the cursor, and the one the press landed on. Two,
 * not one, because a link opens on RELEASE over the same address it was pressed
 * on: opening on press would make dragging a selection that starts inside a URL
 * launch a browser instead, and copying a URL is the second most common thing
 * anyone does with one. */
static char g_link_hover[1024];

static int  g_link_hover_lab;       /* the link under the pointer is labelled */

static int  g_link_hover_x;

static int  g_link_hover_y;

static char g_link_down[1024];

/* The same pair for a #channel reference, which opens a conversation rather
 * than a browser but answers the pointer identically: hand cursor on hover,
 * open on RELEASE over the one the press landed on. */
static uint64_t g_chan_hover;

/* The same pair for a #channel reference, which opens a conversation rather
 * than a browser but answers the pointer identically: hand cursor on hover,
 * open on RELEASE over the one the press landed on. */
static uint64_t g_chan_down;

static int      g_sbar_drag;        /* dragging the scrollbar thumb */

static int      g_side_drag;        /* dragging the sidebar's edge */

static ocg_rectf side_strip(void) {
    ocg_rectf s = { 0, 0, 0, 0 };
    ocg_ui_sidebar_strip(&s.left, &s.top, &s.right, &s.bottom);
    return s;
}

static float    g_sbar_grab;        /* cursor offset within the thumb at grab */

static int   g_sb_settings_pending;   /* waiting for the synced prefs after auth */

static char           g_colors_seen[OCW_SETTING_VALUE_MAX];

static int g_prefs_pending;        /* fold the synced values in once they land */

static int g_geom_applied;         /* only restore once per run */

static uint64_t g_geom_deadline;  /* show anyway if the bucket never lands */

static uint64_t g_geom_dirty_at;  /* geometry changed; save once it settles */

static int         g_fmt_tip_shown;     /* dwell crossed; repainted once */

static int         g_act_tip_shown;

static unsigned g_sum_toast_next;

static float           g_call_chat_px;      /* where the call's chat column began, 0 none */

static uint32_t g_unresolved_seen;

static uint32_t g_unresolved_total_seen;   /* REQ-308: the total that followed it */

static char g_aumid[128];

static int  g_tray_live;

/* Per-channel high-water as of the last tick. A message is "new" when a
 * channel's mark advances, which is the same signal the unread count uses —
 * cheaper and less fragile than trying to intercept events on their way in. */
/* Keyed by (workspace slot, channel) — channel ids are per-workspace, so with
 * several connected they collide and one workspace would mask another's mail. */
static notify_hw g_notify_hw[128];

static int  g_notify_primed;   /* the first tick after auth only records */

/* Set only by app_quit. A close request hides unless this says the close was ASKED
 * for -- one message, two meanings, and the flag is which. */
static int  g_quitting;

static uint64_t g_audit_oldest;     /* the oldest entry paged in, for load-older */

/* Tooltips for those icon-only buttons, drawn BELOW them -- the header is
 * at the top of the window, where the toolbar's above-the-button tips would
 * have no room -- on the toolbar's dwell. 0 none, 1 Add people, 2 Add a group,
 * 3 Back, 4 Forward, 5 the pane's Add person. */
static int         g_chtip = 0;

static uint64_t   g_chtip_since;

static int         g_chtip_shown;

/* The last double-click, for counting a third one. */
static uint64_t g_dbl_ms;

static int g_dbl_x;

static int g_dbl_y;

/* The Drafts pane's tab `i` chosen, by click or by invoke alike. Sent is a
 * SEARCH (REQ-228): "from:<me>", filters only, which the daemon already
 * answers newest-first and access-scoped; no new op, and the results land in
 * the ordinary search model. Issued only by the mouse's path at first, so Sent
 * chosen from the keyboard or a screen reader said "Nothing sent yet". */
static char g_sent_q[96];         /* the Sent tab's query while it is open, else "" */
static void dtab_choose(int i) {
    ocg_thread_dtab_set(i);
    ocg_draw_ovl_scroll_set(0);      /* a new tab starts at its top */
    if (i == OCG_DTAB_SENT && ocg_ui_client()) {
        const oca_model *sm = ocg_ui_model();
        const char *me = sm ? oca_model_user_name((oca_model *)sm, sm->user_id) : NULL;
        if (me && me[0]) {
            char q[96];
            snprintf(q, sizeof q, "from:%s", me);
            oca_client_search(ocg_ui_client(), q, OCW_SEARCH_NEWEST);   /* what you sent, latest first */
            snprintf(g_sent_q, sizeof g_sent_q, "%s", q);
        }
    }
}

/* A half-hour in the notifications sheet's open time list, chosen: 1 when the
 * click was on one of its rows. The row index is not the half-hour index once
 * the list is scrolled -- only the VISIBLE rows are recorded -- so the value
 * comes from the row's position in the list. */
static int tp_click(int x, int y) {
    for (int i = 0; i < ocg_field_n_tp_rows(); i++)
        if (ocg_draw_in_rect(ocg_field_tp_rows()[i], x, y)) {
            float rel = ocg_field_tp_rows()[i].top - (ocg_field_tp_panel().top + 6) + ocg_field_tp_scroll();
            int slot = (int)((rel + 1.0f) / 28.0f);
            if (slot < 0) slot = 0;
            if (slot > 47) slot = 47;
            ocg_prefs_sched_set_field(ocg_field_tp_field(), (uint16_t)(slot * 30));
            ocg_ui_tp_open_set(0);
            return 1;
        }
    return 0;
}

/* A cut message's "Show more", or an edited one's "(edited)" (REQ-051). */
static void morehit_open(int i) {
    const ocg_morehits *h = &ocg_msgtext_morehits()[i];
    if (h->kind == OCG_MORE_EDITED) ocg_versions_open(ocg_bars_main(), ocg_ui_sel(), h->mid);
    else ocg_messagemenu_msg_open_cut(h->mid, h->kind);
}

static int on_click(ocg_window *hwnd, int x, int y) {
    ocg_crash_crumb("click %d %d view=%d", x, y, ocg_ui_view());
    if (y < 0) return ocg_header_topbar_click(hwnd, x, y);
    /* Admin > Agents: each button, as it was drawn -- first, since the
     * transcript's hit-boxes from before Admin opened are still held. */
    if (ocg_ui_view() == OCG_VIEW_ADMIN && (ocg_emoji_adm_tab() == OCG_ADM_AGENTS || ocg_emoji_adm_tab() == OCG_ADM_CONNECTIONS) && !ocg_ui_modal_open())
        for (int i = 0; i < ocg_draw_n_agtbtns(); i++)
            if (ocg_draw_in_rect(ocg_draw_agtbtns()[i].r, x, y)) { ocg_admin_agents_press(hwnd, ocg_draw_agtbtns()[i].kind, ocg_draw_agtbtns()[i].id); return 1; }
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_APPS && !ocg_ui_modal_open())
        for (int i = 0; i < ocg_apps_n_btns(); i++)
            if (ocg_draw_in_rect(ocg_apps_btns()[i].r, x, y)) { ocg_apps_press(hwnd, ocg_apps_btns()[i].kind, ocg_apps_btns()[i].id); return 1; }
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_WEBHOOKS && !ocg_ui_modal_open())
        for (int i = 0; i < ocg_admin_n_whbtns(); i++)
            if (ocg_draw_in_rect(ocg_admin_whbtns()[i].r, x, y)) { ocg_admin_webhooks_press(hwnd, ocg_admin_whbtns()[i].kind, ocg_admin_whbtns()[i].id); return 1; }
    /* A video message's transcript opens, or folds, under it. */
    if (!ocg_ui_modal_open() && ocg_msgtext_transcript_click((float)x, (float)y)) return 1;
    /* A spoiler is revealed, or covered again, by a click on it. */
    if (!ocg_ui_modal_open())
        for (int i = 0; i < ocg_msgtext_n_splhits(); i++)
            if (ocg_draw_in_rect(ocg_msgtext_splhits()[i].r, (float)x, (float)y)) {
                ocg_msgtext_spoiler_toggle(ocg_msgtext_splhits()[i].mid, ocg_msgtext_splhits()[i].k);
                ocg_ui_invalidate();
                return 1;
            }
    if (!ocg_ui_modal_open())
        for (int i = 0; i < ocg_msgtext_n_morehits(); i++)
            if (ocg_draw_in_rect(ocg_msgtext_morehits()[i].r, (float)x, (float)y)) { morehit_open(i); return 1; }
    /* A date divider offers the jump to another date. */
    if (!ocg_ui_modal_open() && !ocg_ui_menu() && ocg_ui_sel())
        for (int i = 0; i < ocg_msgtext_n_sephits(); i++)
            if (ocg_draw_in_rect(ocg_msgtext_sephits()[i].r, (float)x, (float)y)) {
                ocg_jumpcal_jump_menu_open(hwnd, ocg_ui_sel(), 0, (float)x - 110, (float)y + 8);
                ocg_ui_invalidate();
                return 1;
            }
    /* An audio clip's player: play and pause, or a place along it (REQ-273). */
    if (!ocg_ui_modal_open() && !ocg_ui_menu()) {
        uint64_t caid = 0; float cseek = -1;
        if (ocg_msgtext_clip_hit((float)x, (float)y, &caid, &cseek)) { ocg_composer_clip_press(caid, cseek); return 1; }
    }
    /* A snippet's card opens it whole (REQ-226). */
    if (!ocg_ui_modal_open() && !ocg_ui_menu())
        for (int i = 0; i < ocg_msgtext_n_snip_hits(); i++)
            if (ocg_draw_in_rect(ocg_msgtext_snip_hits()[i].r, (float)x, (float)y)) {
                uint64_t mid = ocg_msgtext_snip_hits()[i].mid, aid = ocg_msgtext_snip_hits()[i].aid;
                if (ocg_draw_in_rect(ocg_msgtext_snip_hits()[i].edit, (float)x, (float)y)) { ocg_composer_snippet_edit(hwnd, mid, aid); return 1; }
                const oca_attachment *sa = ocg_msgtext_snip_find(mid, aid, NULL);
                if (sa) { ocg_transcript_snippet_view_open(hwnd, sa, mid); ocg_ui_invalidate(); return 1; }
            }
    /* A to-do list: a task's box marks it, "Add a task" and Rename ask first. */
    if (!ocg_ui_modal_open() && !ocg_ui_menu() && ocg_ui_client())
        for (int i = 0; i < ocg_msgtext_n_todohits(); i++) {
            if (!ocg_draw_in_rect(ocg_msgtext_todohits()[i].r, (float)x, (float)y)) continue;
            uint64_t mid = ocg_msgtext_todohits()[i].mid, cid = ocg_msgtext_todohits()[i].cid;
            int task = ocg_msgtext_todohits()[i].task;
            const oca_model *tm = ocg_ui_model();
            const oca_msg *msg = tm ? ocg_ui_find_msg(oca_model_channel((oca_model *)tm, cid), mid) : NULL;
            for (size_t k = 0; tm && !msg && k < tm->n_thread_msgs; k++)
                if (tm->thread_msgs[k].message_id == mid) msg = &tm->thread_msgs[k];
            if (!msg || !msg->todo) return 1;
            if (task >= 0 && task < msg->todo->total) {
                oca_client_todo_mark(ocg_ui_client(), cid, mid, (uint16_t)task, !msg->todo->tasks[task].done);
            } else if (task == -1) {
                ocg_text_field f[2] = { { OCG_FF_TEXT, "Task", "Its name, unique in the list.", "" },
                                  { OCG_FF_TEXT, "Description", "Optional.", "" } };
                if (ocg_modal_form_dialog(hwnd, "Add a task", f, 2) && f[0].value[0])
                    oca_client_todo_add(ocg_ui_client(), cid, mid, f[0].value, f[1].value);
            } else if (task == -2) {
                ocg_text_field f[1] = { { OCG_FF_TEXT, "Title", "", "" } };
                snprintf(f[0].value, sizeof f[0].value, "%s", msg->todo->title ? msg->todo->title : "");
                if (ocg_modal_form_dialog(hwnd, "Rename list", f, 1) && f[0].value[0])
                    oca_client_todo_rename(ocg_ui_client(), cid, mid, f[0].value);
            }
            ocg_ui_invalidate();
            return 1;
        }
    /* Toasts are painted above everything, a dialog included, so they are
     * hit-tested above everything too -- a toast over the composer or a
     * dialog's card would otherwise pass on a click it appears to own. */
    if (ocg_toasts_toast_click(x, y)) return 1;
    /* A modal owns the window while it is up: a click outside the card dismisses
     * it, and nothing behind it is reachable. Tested first for that reason. */
    /* The frame owns ✕, the footer buttons and the scrim; a modal's own content
     * never sees those clicks. Dismissal by any of the three means CANCEL, so the
     * three cannot disagree. */
    /* The emoji picker first WHEN IT FLOATS OVER A MODAL: the frame's
     * outside-the-card rule would read a click on the panel as scrim-cancel.
     * An outside click closes the picker and is consumed — never the card. */
    if (ocg_ui_pick_open() && ocg_emoji_picker_floats()) {
        ocg_ui_picker_click(hwnd, x, y);
        return 1;
    }
    /* And the notifications sheet's time list, which can hang past the card's
     * edge: the frame took a click on it for one outside the card and closed
     * the sheet, the time unset. */
    if (ocg_ui_notify_open() && ocg_ui_tp_open() && ocg_draw_in_rect(ocg_field_tp_panel(), x, y) &&
        !ocg_draw_in_rect(ocg_modal_card(), x, y)) {
        if (!tp_click(x, y)) ocg_ui_tp_open_set(0);
        return 1;
    }
    if (ocg_composer_vm_click(hwnd, x, y)) return 1;
    if (ocg_dispatch_modal_frame_click(hwnd, x, y)) return 1;
    /* A shared screen full screen covers everything: only its own bar answers. */
    if (ocg_calls_share_full() && !ocg_ui_menu() && !ocg_ui_modal_open()) { ocg_calls_call_click(hwnd, x, y); return 1; }
    if (ocg_ui_lightbox()) {
        /* The arrows page; a video's poster plays; anywhere else closes. */
        if (ocg_draw_in_rect(ocg_lightbox_lb_prev(), (float)x, (float)y)) { ocg_lightbox_lb_step(-1); return 1; }
        if (ocg_draw_in_rect(ocg_lightbox_lb_next(), (float)x, (float)y)) { ocg_lightbox_lb_step(+1); return 1; }
        if (ocg_draw_in_rect(ocg_lightbox_lb_img(), (float)x, (float)y) && ocg_lightbox_lb_i() >= 0) {
            static ocg_lb_item it[512];
            int n = ocg_lightbox_lb_items(it, 512), i = ocg_lightbox_lb_index(it, n);
            if (i >= 0 && it[i].video) { ocg_lightbox_lb_play(hwnd); return 1; }
        }
        if (ocg_lightbox_pdf_click(hwnd, (float)x, (float)y)) return 1;
        ocg_ui_lightbox_set(0); return 1;
    }
    /* A pane's ✕. One test for every pane, because there is one header:
     * they all occupy the middle column and only one can be up. Gated on a pane
     * ACTUALLY being open so a stale rect from the last one cannot swallow a click
     * in the transcript. */
    {
        const oca_model *pm = ocg_ui_model();
        if (pm && ocg_ui_any_overlay(pm) && ocg_draw_in_rect(ocg_draw_pane_close(), x, y)) {
            ocg_ui_close_overlays();
            ocg_composer_layout_composer(hwnd);
            ocg_ui_invalidate();
            return 1;
        }
        /* The thread pane's call: the picker, for this thread (REQ-304). */
        if (pm && pm->thread_open && !ocg_ui_modal_open() && ocg_draw_in_rect(ocg_thread_thr_call_btn(), x, y)) {
            ocg_calls_call_cmd(hwnd, OCG_CC_THREAD);
            return 1;
        }

        /* The thread pane's Summarize thread (REQ-310). */
        if (pm && pm->thread_open && !ocg_ui_modal_open() && ocg_draw_in_rect(ocg_thread_thr_sum_btn(), x, y)) {
            ocg_summary_thread_start(hwnd, pm->thread_channel, pm->thread_parent);
            ocg_ui_invalidate();
            return 1;
        }
        /* The thread pane's Jump to date: the choices, for this thread. */
        if (pm && pm->thread_open && !ocg_ui_modal_open() && ocg_draw_in_rect(ocg_thread_thr_date_btn(), x, y)) {
            ocg_jumpcal_jump_menu_open(hwnd, pm->thread_channel, pm->thread_parent,
                           ocg_thread_thr_date_btn().right - 200, ocg_thread_thr_date_btn().bottom + 4);
            ocg_ui_invalidate();
            return 1;
        }
    }
    if (ocg_ui_pal_open()) {
        for (int i = 0; i < ocg_palette_n_pal_rows(); i++)
            if (ocg_draw_in_rect(ocg_palette_pal_rows()[i].r, x, y)) { ocg_palette_pal_sel_set(i); ocg_palette_accept(hwnd); return 1; }
        if (!ocg_draw_in_rect(ocg_palette_pal_panel(), x, y)) ocg_ui_palette_close(hwnd);
        return 1;
    }
    /* New message borrows the composer's editor, and with it the composer's two
     * popovers, the emoji picker and the mention list: they float over the pane,
     * so they take the clicks inside them first. */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG && !ocg_ui_window_is_covered()) {
        if (ocg_ui_pick_open() && !ocg_emoji_picker_floats() && ocg_ui_picker_click(hwnd, x, y)) return 1;
        if (ocg_composer_n_ac() > 0 && ocg_draw_in_rect(ocg_composer_ac_panel(), x, y)) {
            for (int i = 0; i < ocg_composer_n_ac(); i++)
                if (ocg_draw_in_rect(ocg_composer_ac_rows()[i], x, y)) {
                    ocg_composer_ac_sel_set(i); ocg_composer_ac_accept(); ocg_composer_ed_focus(hwnd); ocg_composer_ed_changed(hwnd);
                    break;
                }
            return 1;
        }
    }
    /* The New Message pane owns the clicks IN IT (REQ-229), like every other pane
     * -- the main region only. Claiming the whole window swallowed the sidebar
     * and the rail, so in this view you could not click your way out of it. */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG && !ocg_ui_window_is_covered() && (float)x > OCG_RAIL_W + OCG_SIDEBAR_W) {
        for (int i = 0; i < ocg_composer_n_tgt_chip(); i++)
            if (ocg_draw_in_rect(ocg_composer_tgt_chip_x()[i], x, y)) {
                for (int k = i; k + 1 < ocg_composer_n_tgt_chip(); k++) ocg_composer_tgt_chip()[k] = ocg_composer_tgt_chip()[k + 1];
                ocg_composer_n_tgt_chip_set(ocg_composer_n_tgt_chip() - 1); ocg_composer_tgt_touch(); ocg_composer_tgt_rebuild(); return 1;
            }
        if (ocg_composer_nm_to_focus())
            for (int i = 0; i < ocg_composer_n_tgt(); i++)
                if (ocg_draw_in_rect(ocg_composer_tgt_rows()[i], x, y)) { ocg_composer_tgt_accept(i); return 1; }
        /* A click in the To: ocg_field puts the CARET where the pointer is, like any
         * text field; clicking it used only to mean "focus", so there was nowhere
         * to type but the end. */
        if (ocg_draw_in_rect(ocg_composer_tgt_box(), x, y)) {
            ocg_composer_nm_to_focus_set(1);
            ocg_composer_tgt_q()->caret = ocg_composer_tgt_q()->anchor = ocg_field_tf_hit(ocg_composer_tgt_q(), ocg_draw_ui(), ocg_composer_tgt_qx(), (float)x);
            ocg_field_tgt_blink_set(ocg_ui_now_ms());
            ocg_composer_tgt_rebuild();
            return 1;
        }
        if (ocg_draw_in_rect(ocg_composer_nm_e2e_r(), x, y)) { ocg_composer_nm_e2e_set(!ocg_composer_nm_e2e()); ocg_composer_newmsg_flush(); ocg_ui_invalidate(); return 1; }
        if (ocg_draw_in_rect(ocg_composer_nm_send(), x, y)) { ocg_composer_newmsg_send_at(hwnd, 0); return 1; }
        if (ocg_draw_in_rect(ocg_composer_nm_sched(), x, y)) {
            if (ocg_composer_n_tgt_chip() && ocg_composer_ed_len()) ocg_composer_sched_menu_open(x, y);
            else ocg_composer_hint("Choose who this is for, and write something to send.", 0);
            return 1;
        }
        if (ocg_draw_in_rect(ocg_composer_nm_emoji(), x, y)) { ocg_composer_nm_to_focus_set(0); ocg_composer_ed_focus(hwnd); ocg_ui_picker_open(hwnd, 0); return 1; }
        if (ocg_draw_in_rect(ocg_composer_nm_at(), x, y))    { ocg_composer_nm_to_focus_set(0); ocg_composer_ed_focus(hwnd); ocg_composer_ed_insert(u"@"); ocg_composer_ac_rebuild(); return 1; }
        if (ocg_draw_in_rect(ocg_composer_nm_attach(), x, y)) {
            ocg_composer_upload_file(hwnd);      /* asks who it is for first, when nobody is chosen */
            return 1;
        }
        if (ocg_composer_ftray_click(hwnd, x, y)) return 1;
        if (ocg_draw_in_rect(ocg_composer_nm_ed(), x, y)) { ocg_composer_nm_to_focus_set(0); ocg_composer_ed_focus(hwnd); ocg_composer_ed_mouse_down(hwnd, (float)x, (float)y); return 1; }
        for (int i = 0; i < OCG_FMT_COUNT; i++)
            if (ocg_draw_in_rect(ocg_composer_fmt_btn()[i], x, y)) {
                /* Acting on the message means being in it: the toolbar formatted
                 * the body while the keys stayed on the To: field. */
                ocg_composer_nm_to_focus_set(0); ocg_composer_ed_focus(hwnd);
                ocg_composer_ed_format(i); ocg_composer_ed_changed(hwnd); return 1;
            }
        /* A click on the pane's own background is not nothing: it dismisses the
         * open suggestion list, the way clicking off any popover does. The list
         * stayed open under a click that appeared to do nothing at all. */
        if (ocg_composer_nm_to_focus() && ocg_composer_n_tgt()) { ocg_composer_nm_to_focus_set(0); ocg_composer_ed_focus(hwnd); return 1; }
        /* THE PANE KEEPS THE CLICK. Below this point are other views' handlers,
         * including the conversation composer's Send -- a fall-through here sent
         * the message to the wrong channel from a button that is not on screen. */
        return 1;
    }
    /* The Drafts pane's tabs, its Cancel buttons and its empty-state button. */
    if (ocg_ui_view() == OCG_VIEW_DRAFTS) {
        for (int i = 0; i < OCG_DTAB_COUNT; i++)
            if (ocg_draw_in_rect(ocg_thread_dtab_hit()[i], x, y)) { dtab_choose(i); return 1; }
        if (ocg_draw_in_rect(ocg_thread_dnew_btn(), x, y)) { ocg_composer_open_new_message(hwnd); return 1; }
        for (int i = 0; i < ocg_activity_n_listrows(); i++) {
            if (ocg_thread_dtab() == OCG_DTAB_SCHEDULED && ocg_draw_in_rect(ocg_activity_listrows()[i].act, x, y)) {
                oca_client_cancel_scheduled(ocg_ui_client(), ocg_activity_listrows()[i].mid);
                return 1;
            }
            if (ocg_thread_dtab() == OCG_DTAB_DRAFTS && ocg_draw_in_rect(ocg_activity_listrows()[i].act, x, y)) {
                if (ocg_activity_listrows()[i].did)
                    ocg_dispatch_named_draft_delete(ocg_activity_listrows()[i].cid, ocg_activity_listrows()[i].did);
                else ocg_dispatch_draft_delete_ask(hwnd, ocg_activity_listrows()[i].cid, ocg_activity_listrows()[i].root);
                return 1;
            }
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, x, y)) {
                /* An unaddressed draft has no conversation to open: it opens the
                 * pane it was written in, which is where it can be finished. The
                 * row used to be dead because the click was gated on a channel id
                 * it does not have. */
                if (!ocg_activity_listrows()[i].cid) { ocg_composer_open_new_message(hwnd); return 1; }
                ocg_ui_select_channel(ocg_activity_listrows()[i].cid);
                ocg_ui_view_set(OCG_VIEW_HOME);
                return 1;
            }
        }
    }
    if (ocg_ui_pick_open() && ocg_ui_picker_click(hwnd, x, y)) return 1;
    {
        const oca_model *om = ocg_ui_model();
        if (om && om->storage_open && ocg_draw_in_rect(ocg_admin_storage_refresh(), x, y)) {
            oca_client_storage_status(ocg_ui_client());
            return 1;
        }
        if (om && om->audit_open) {
            for (int i = 0; i < ocg_admin_n_audit_filters(); i++)
                if (ocg_draw_in_rect(ocg_admin_audit_filters()[i], x, y)) {
                    oca_client_audit_filter(ocg_ui_client(), (uint8_t)i, om->audit_actor, om->audit_action);
                    ocg_draw_ovl_scroll_set(0); return 1;
                }
            if (ocg_draw_in_rect(ocg_admin_audit_clear_actor(), x, y)) {
                oca_client_audit_filter(ocg_ui_client(), om->audit_family, 0, om->audit_action);
                ocg_draw_ovl_scroll_set(0); return 1;
            }
            if (ocg_draw_in_rect(ocg_admin_audit_clear_action(), x, y)) {
                oca_client_audit_filter(ocg_ui_client(), om->audit_family, om->audit_actor, "");
                ocg_draw_ovl_scroll_set(0); return 1;
            }
            for (int i = 0; i < ocg_admin_n_audit_rowhits(); i++) {
                if (ocg_admin_audit_rowhits()[i].actor_id && ocg_draw_in_rect(ocg_admin_audit_rowhits()[i].actor, x, y)) {
                    for (size_t k = 0; k < om->n_audit; k++)
                        if (om->audit[k].actor_id == ocg_admin_audit_rowhits()[i].actor_id) {
                            snprintf(ocg_admin_audit_actor_name(), OCG_ADMIN_AUDIT_ACTOR_NAME_CAP, "%s", om->audit[k].actor_name);
                            break;
                        }
                    oca_client_audit_filter(ocg_ui_client(), om->audit_family, ocg_admin_audit_rowhits()[i].actor_id, om->audit_action);
                    ocg_draw_ovl_scroll_set(0); return 1;
                }
                if (ocg_draw_in_rect(ocg_admin_audit_rowhits()[i].action, x, y)) {
                    char act[48];
                    snprintf(act, sizeof act, "%s", ocg_admin_audit_rowhits()[i].action_name);
                    oca_client_audit_filter(ocg_ui_client(), om->audit_family, om->audit_actor, act);
                    ocg_draw_ovl_scroll_set(0); return 1;
                }
            }
        }
        if (ocg_ui_status_open()) {
            if (ocg_draw_in_rect(ocg_status_emoji_btn(), x, y)) {
                ocg_emoji_picker_open_status(hwnd, ocg_status_emoji_btn());
                ocg_ui_invalidate();
                return 1;
            }
            if (ocg_draw_in_rect(ocg_status_erect(), x, y)) {
                if (ocg_field_status_edit()) ocg_field_focus_set(ocg_field_status_edit());
                return 1;
            }
            for (int i = 0; i < ocg_status_n_status_suggs(); i++)
                if (ocg_draw_in_rect(ocg_status_suggs()[i].r, x, y)) {
                    /* A suggestion fills all three: emoji, text, and its own
                     * default clear time — one click, whole status. */
                    snprintf(ocg_status_emoji(), OCG_STATUS_EMOJI_CAP, "%s",
                             ocg_status_suggs()[i].emoji);
                    if (ocg_field_status_edit()) ocg_field_set(ocg_field_status_edit(), ocg_status_suggs()[i].text);
                    ocg_status_clear_set(ocg_status_suggs()[i].clear);
                    ocg_ui_invalidate();
                    return 1;
                }
            for (int k = 0; k < 5; k++)
                if (ocg_draw_in_rect(ocg_status_chip_hits()[k], x, y)) {
                    ocg_status_clear_set(k);
                    ocg_ui_invalidate();
                    return 1;
                }
            return 1;   /* the card swallows what nothing above claimed */
        }
        if (ocg_ui_sch_open() && ocg_composer_sched_custom_click(hwnd, x, y)) return 1;
        if (ocg_ui_sr_open() && ocg_summary_sumrange_click(hwnd, x, y)) return 1;
        if (ocg_ui_jc_open() && ocg_jumpcal_click(hwnd, x, y)) return 1;
        if ((ocg_ui_cpick_open() || ocg_ui_pj_open()) && ocg_calls_newcall_click(hwnd, x, y)) return 1;
        if (ocg_ui_pc_open() && ocg_composer_poll_compose_click(hwnd, x, y)) return 1;
        if (ocg_ui_te_open() && ocg_composer_te_click(hwnd, x, y)) return 1;
        if (ocg_ui_chprops_open() && !ocg_ui_form_open() && !ocg_ui_confirm_open() && ocg_chprops_click(hwnd, x, y)) return 1;
        if (ocg_ui_notify_open()) {
            /* The time dropdown is above everything else in this overlay, so it
             * gets the click first — otherwise a row underneath it takes one that
             * was aimed at the list. */
            if (ocg_ui_tp_open()) {
                if (tp_click(x, y)) return 1;
                ocg_ui_tp_open_set(0);            /* a click anywhere else closes it */
                if (ocg_draw_in_rect(ocg_field_tp_panel(), x, y)) return 1;
            }
            /* The schedule (REQ-136). Every control applies immediately, as the
             * level chips beside them do — this overlay has no Save button and a
             * setting that waited for one would be the only thing here that did. */
            if (ocg_draw_in_rect(ocg_prefs_sched_default_hit(), x, y)) {
                ocg_prefs_sched_send(OCW_DND_FROM_DEFAULT, 0, 0, NULL);
                return 1;
            }
            if (ocg_draw_in_rect(ocg_prefs_receipts_hit(), x, y)) {
                const oca_model *rm = ocg_ui_model();
                if (rm) oca_client_set_read_receipts(ocg_ui_client(), !rm->share_receipts);
                return 1;
            }
            for (int i = 0; i < 4; i++)
                if (ocg_draw_in_rect(ocg_prefs_sched_mode_hit()[i], x, y)) {
                    const oca_model *sm = ocg_ui_model();
                    if (!sm) return 1;
                    ocw_schedule_day days[7];
                    ocg_prefs_sched_days_from_model(sm, days);
                    uint16_t st = sm->allow_start_min, en = sm->allow_end_min;
                    /* Choosing a mode for the first time needs a window worth
                     * having: an empty one would mean "quiet always", which is
                     * not what picking "Every day" says. */
                    if (st == en) { st = 480; en = 1320; }     /* 08:00 - 22:00 */
                    if (i == OCW_DND_CUSTOM) {
                        int any = 0;
                        for (int d = 0; d < 7; d++) if (days[d].enabled) any = 1;
                        /* And a custom week starts as the working week, which is
                         * what it is for; every day off would be a schedule that
                         * silences everything the moment it is chosen. */
                        if (!any) for (int d = 1; d <= 5; d++) {
                            days[d].enabled = 1; days[d].start_min = 540; days[d].end_min = 1020;
                        }
                    }
                    ocg_prefs_sched_send((uint8_t)i, st, en, days);
                    return 1;
                }
            for (int i = 0; i < 2; i++)
                if (ocg_draw_in_rect(ocg_prefs_sched_base_hit()[i], x, y)) {
                    const oca_model *sm = ocg_ui_model();
                    ocg_field_time_picker_open(i, ocg_prefs_sched_base_hit()[i].left, ocg_prefs_sched_base_hit()[i].bottom + 4,
                                     sm ? (i ? sm->allow_end_min : sm->allow_start_min) : 0);
                    return 1;
                }
            for (int d = 0; d < 7; d++) {
                if (ocg_draw_in_rect(ocg_prefs_sched_day_chk()[d], x, y)) {
                    const oca_model *sm = ocg_ui_model();
                    if (!sm) return 1;
                    ocw_schedule_day days[7];
                    ocg_prefs_sched_days_from_model(sm, days);
                    days[d].enabled = days[d].enabled ? 0 : 1;
                    ocg_prefs_sched_send(sm->dnd_mode, sm->allow_start_min, sm->allow_end_min, days);
                    return 1;
                }
                for (int w = 0; w < 2; w++)
                    if (ocg_draw_in_rect(ocg_prefs_sched_day_hit()[d][w], x, y)) {
                        const oca_model *sm = ocg_ui_model();
                        ocw_schedule_day days[7];
                        ocg_prefs_sched_days_from_model(sm, days);
                        ocg_field_time_picker_open(2 + d * 2 + w, ocg_prefs_sched_day_hit()[d][w].left,
                                         ocg_prefs_sched_day_hit()[d][w].bottom + 4,
                                         w ? days[d].end_min : days[d].start_min);
                        return 1;
                    }
            }
            /* Keywords (REQ-135). Comma-separated, which is Slack's shape and its
             * limitation too — storage is one term per row regardless, so the
             * separator is a property of this box rather than of the setting. */
            if (ocg_draw_in_rect(ocg_prefs_notify_kw_btn(), x, y)) {
                const oca_model *km = ocg_ui_model();
                ocg_text_field f[1] = { { OCG_FF_TEXT, "Keywords",
                                    "Separate with commas. Matched whole and case-insensitively.", "" } };
                if (km) for (uint8_t i = 0; i < km->n_kw_terms; i++) {
                    if (f[0].value[0]) strncat(f[0].value, ", ", sizeof f[0].value - strlen(f[0].value) - 1);
                    strncat(f[0].value, km->kw_terms[i], sizeof f[0].value - strlen(f[0].value) - 1);
                }
                if (!ocg_modal_form_dialog(hwnd, "My keywords", f, 1)) return 1;
                char terms[OCW_MAX_KEYWORDS][OCW_KEYWORD_MAX];
                uint8_t n = 0;
                for (char *p2 = f[0].value; *p2 && n < OCW_MAX_KEYWORDS; ) {
                    while (*p2 == ' ' || *p2 == ',') p2++;
                    char *e = strchr(p2, ',');
                    size_t len = e ? (size_t)(e - p2) : strlen(p2);
                    while (len && p2[len - 1] == ' ') len--;
                    if (len) {
                        if (len > OCW_KEYWORD_MAX - 1) len = OCW_KEYWORD_MAX - 1;
                        memcpy(terms[n], p2, len); terms[n][len] = '\0'; n++;
                    }
                    if (!e) break;
                    p2 = e + 1;
                }
                oca_client_set_keywords(ocg_ui_client(), terms, n);
                ocg_feedback_confirm(n ? "Keywords saved." : "Keywords cleared.");
                return 1;
            }
            /* Priority people, by display name — the roster resolves them, and a
             * name that is nobody is reported rather than silently dropped. */
            if (ocg_draw_in_rect(ocg_prefs_notify_vip_btn(), x, y)) {
                const oca_model *km = ocg_ui_model();
                ocg_text_field f[1] = { { OCG_FF_TEXT, "Priority people",
                                    "Separate with commas. They reach you through a level and a pause, never a mute.", "" } };
                if (km) for (uint8_t i = 0; i < km->n_pri_people; i++) {
                    const char *nm = oca_model_user_name((oca_model *)km, km->pri_people[i]);
                    if (!nm || !nm[0]) continue;
                    if (f[0].value[0]) strncat(f[0].value, ", ", sizeof f[0].value - strlen(f[0].value) - 1);
                    strncat(f[0].value, nm, sizeof f[0].value - strlen(f[0].value) - 1);
                }
                if (!ocg_modal_form_dialog(hwnd, "Priority people", f, 1)) return 1;
                uint64_t ids[OCW_MAX_PRIORITY]; uint8_t n = 0;
                char missing[128] = "";
                for (char *p2 = f[0].value; *p2 && n < OCW_MAX_PRIORITY; ) {
                    while (*p2 == ' ' || *p2 == ',') p2++;
                    char *e = strchr(p2, ',');
                    size_t len = e ? (size_t)(e - p2) : strlen(p2);
                    while (len && p2[len - 1] == ' ') len--;
                    if (len) {
                        char nm[80];
                        if (len > sizeof nm - 1) len = sizeof nm - 1;
                        memcpy(nm, p2, len); nm[len] = '\0';
                        uint64_t uid = km ? oca_model_user_id(km, nm) : 0;
                        if (uid) ids[n++] = uid;
                        else if (strlen(missing) + len + 2 < sizeof missing) {
                            if (missing[0]) strncat(missing, ", ", sizeof missing - strlen(missing) - 1);
                            strncat(missing, nm, sizeof missing - strlen(missing) - 1);
                        }
                    }
                    if (!e) break;
                    p2 = e + 1;
                }
                oca_client_set_priority(ocg_ui_client(), ids, n);
                if (missing[0]) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "No such person: %s", missing);
                    ocg_feedback_failed(msg);
                } else ocg_feedback_confirm(n ? "Priority people saved." : "Priority people cleared.");
                return 1;
            }
            /* Muted people, by display name: a name taken off is unmuted, a name
             * added is muted, each one at a time, as the daemon takes them. */
            /* The daily recap's time and days (REQ-310); its channels are chosen
             * from their menus. */
            if (ocg_draw_in_rect(ocg_prefs_notify_recap_btn(), x, y)) {
                const oca_model *km = ocg_ui_model();
                if (!km) return 1;
                ocg_text_field f[2] = {
                    { OCG_FF_TEXT, "Time", "HH:MM, 24-hour, in your own time.", "" },
                    { OCG_FF_CHOICE, "Days", "Weekdays|Every day|Weekends", "0" },
                };
                snprintf(f[0].value, sizeof f[0].value, "%02u:%02u", (unsigned)(km->recap_time / 60), (unsigned)(km->recap_time % 60));
                f[1].value[0] = km->recap_days == 0x7F ? '1' : km->recap_days == 0x41 ? '2' : '0';
                for (;;) {
                    if (!ocg_modal_form_dialog(hwnd, "Daily recap", f, 2)) return 1;
                    unsigned hh = 0, mm = 0;
                    char extra = 0;
                    if (sscanf(f[0].value, "%u:%u%c", &hh, &mm, &extra) == 2 && hh < 24 && mm < 60) {
                        static const uint8_t DAYS[3] = { 0x3E, 0x7F, 0x41 };
                        int di = atoi(f[1].value);
                        if (di < 0 || di > 2) di = 0;
                        oca_client_recap_set(ocg_ui_client(), (uint16_t)(hh * 60 + mm), DAYS[di], km->recap_ch, km->recap_n);
                        ocg_feedback_confirm("Daily recap saved.");
                        return 1;
                    }
                    ocg_modal_form_err_field_set(0);   /* said at the field; the form comes back for it */
                }
            }
            if (ocg_draw_in_rect(ocg_prefs_notify_mute_btn(), x, y)) {
                const oca_model *km = ocg_ui_model();
                ocg_text_field f[1] = { { OCG_FF_TEXT, "Muted people",
                                    "Separate with commas. Take a name off to hear from them again.", "" } };
                if (km) for (uint16_t i = 0; i < km->n_muted_users; i++) {
                    const char *nm = oca_model_user_name((oca_model *)km, km->muted_users[i]);
                    if (!nm || !nm[0]) continue;
                    if (f[0].value[0]) strncat(f[0].value, ", ", sizeof f[0].value - strlen(f[0].value) - 1);
                    strncat(f[0].value, nm, sizeof f[0].value - strlen(f[0].value) - 1);
                }
                if (!ocg_modal_form_dialog(hwnd, "Muted people", f, 1)) return 1;
                static uint64_t keep[OCW_MAX_MUTED_USERS];
                uint16_t nk = 0;
                char missing[128] = "";
                for (char *p2 = f[0].value; *p2 && nk < OCW_MAX_MUTED_USERS; ) {
                    while (*p2 == ' ' || *p2 == ',') p2++;
                    char *e = strchr(p2, ',');
                    size_t len = e ? (size_t)(e - p2) : strlen(p2);
                    while (len && p2[len - 1] == ' ') len--;
                    if (len) {
                        char nm[80];
                        if (len > sizeof nm - 1) len = sizeof nm - 1;
                        memcpy(nm, p2, len); nm[len] = '\0';
                        uint64_t uid = km ? oca_model_user_id(km, nm) : 0;
                        if (uid) keep[nk++] = uid;
                        else if (strlen(missing) + len + 2 < sizeof missing) {
                            if (missing[0]) strncat(missing, ", ", sizeof missing - strlen(missing) - 1);
                            strncat(missing, nm, sizeof missing - strlen(missing) - 1);
                        }
                    }
                    if (!e) break;
                    p2 = e + 1;
                }
                if (km) {
                    for (uint16_t i = 0; i < km->n_muted_users; i++) {
                        int still = 0;
                        for (uint16_t k = 0; k < nk; k++) if (keep[k] == km->muted_users[i]) still = 1;
                        if (!still) oca_client_set_user_mute(ocg_ui_client(), km->muted_users[i], 0);
                    }
                    for (uint16_t k = 0; k < nk; k++)
                        if (!oca_model_is_muted_user(km, keep[k])) oca_client_set_user_mute(ocg_ui_client(), keep[k], 1);
                }
                if (missing[0]) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "No such person: %s", missing);
                    ocg_feedback_failed(msg);
                } else ocg_feedback_confirm(nk ? "Muted people saved." : "Nobody is muted now.");
                return 1;
            }
            /* Who may start a new direct conversation with me. */
            if (ocg_draw_in_rect(ocg_prefs_notify_dmpriv_btn(), x, y)) {
                const oca_model *km = ocg_ui_model();
                int nobody = !(km && km->dm_privacy == OCW_DM_PRIVACY_NOBODY);
                oca_client_set_dm_privacy(ocg_ui_client(), nobody);
                ocg_feedback_confirm(nobody ? "No one can start a new direct conversation with you now."
                                  : "Anyone can start a direct conversation with you again.");
                return 1;
            }
            /* Blocked people, by display name: a name taken off is unblocked, a
             * name added is blocked, one at a time, as the daemon takes them. */
            if (ocg_draw_in_rect(ocg_prefs_notify_block_btn(), x, y)) {
                const oca_model *km = ocg_ui_model();
                ocg_text_field f[1] = { { OCG_FF_TEXT, "Blocked people",
                                    "Separate with commas. Take a name off to unblock them.", "" } };
                if (km) for (uint16_t i = 0; i < km->n_blocks; i++) {
                    const char *nm = oca_model_user_name((oca_model *)km, km->blocks[i]);
                    if (!nm || !nm[0]) continue;
                    if (f[0].value[0]) strncat(f[0].value, ", ", sizeof f[0].value - strlen(f[0].value) - 1);
                    strncat(f[0].value, nm, sizeof f[0].value - strlen(f[0].value) - 1);
                }
                if (!ocg_modal_form_dialog(hwnd, "Blocked people", f, 1)) return 1;
                static uint64_t keep[OCW_MAX_BLOCKS];
                uint16_t nk = 0;
                char missing[128] = "";
                for (char *p2 = f[0].value; *p2 && nk < OCW_MAX_BLOCKS; ) {
                    while (*p2 == ' ' || *p2 == ',') p2++;
                    char *e = strchr(p2, ',');
                    size_t len = e ? (size_t)(e - p2) : strlen(p2);
                    while (len && p2[len - 1] == ' ') len--;
                    if (len) {
                        char nm[80];
                        if (len > sizeof nm - 1) len = sizeof nm - 1;
                        memcpy(nm, p2, len); nm[len] = '\0';
                        uint64_t uid = km ? oca_model_user_id(km, nm) : 0;
                        if (uid) keep[nk++] = uid;
                        else if (strlen(missing) + len + 2 < sizeof missing) {
                            if (missing[0]) strncat(missing, ", ", sizeof missing - strlen(missing) - 1);
                            strncat(missing, nm, sizeof missing - strlen(missing) - 1);
                        }
                    }
                    if (!e) break;
                    p2 = e + 1;
                }
                if (km) {
                    for (uint16_t i = 0; i < km->n_blocks; i++) {
                        int still = 0;
                        for (uint16_t k = 0; k < nk; k++) if (keep[k] == km->blocks[i]) still = 1;
                        if (!still) oca_client_set_block(ocg_ui_client(), km->blocks[i], 0);
                    }
                    for (uint16_t k = 0; k < nk; k++)
                        if (!oca_model_is_blocked(km, keep[k])) oca_client_set_block(ocg_ui_client(), keep[k], 1);
                }
                if (missing[0]) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "No such person: %s", missing);
                    ocg_feedback_failed(msg);
                } else ocg_feedback_confirm(nk ? "Blocked people saved." : "Nobody is blocked now.");
                return 1;
            }
            for (int i = 0; i < ocg_prefs_n_notify_hits(); i++)
                if (ocg_draw_in_rect(ocg_prefs_notify_hits()[i].r, x, y)) {
                    if (ocg_prefs_notify_hits()[i].cid == 0)      /* REQ-134: the global default */
                        oca_client_set_notify_default(ocg_ui_client(), ocg_prefs_notify_hits()[i].level);
                    else
                        oca_client_set_notify_pref(ocg_ui_client(), ocg_prefs_notify_hits()[i].cid,
                                                  ocg_prefs_notify_hits()[i].level);
                    return 1;
                }
        }
    }
    /* Your card as others see it, and back. */
    if (ocg_ui_profile_uid() && ocg_draw_in_rect(ocg_members_prof_preview_btn(), x, y)) {
        ocg_members_prof_preview_set(1);
        ocg_ui_invalidate();
        return 1;
    }
    if (ocg_ui_profile_uid() && ocg_draw_in_rect(ocg_members_prof_preview_close(), x, y)) {
        ocg_members_prof_preview_set(0);
        ocg_ui_invalidate();
        return 1;
    }
    /* The self card's action buttons — dispatch the moved-off-menu commands. */
    if (ocg_ui_profile_uid() && ocg_ui_model() && ocg_ui_profile_uid() == ocg_ui_model()->user_id)
        for (int i = 0; i < ocg_members_n_selfcard_btn(); i++)
            if (ocg_draw_in_rect(ocg_members_selfcard_btn()[i].r, x, y)) {
                ocg_ui_command(hwnd, ocg_members_selfcard_btn()[i].cmd);
                return 1;
            }
    if (ocg_ui_profile_uid() && ocg_draw_in_rect(ocg_members_prof_mute_btn(), x, y)) {
        const oca_model *pm = ocg_ui_model();
        int on = !(pm && oca_model_is_muted_user(pm, ocg_ui_profile_uid()));
        if (ocg_ui_client()) oca_client_set_user_mute(ocg_ui_client(), ocg_ui_profile_uid(), on);
        ocg_feedback_confirm(on ? "Muted. Their messages stay folded away and no longer notify you." : "Unmuted.");
        ocg_ui_invalidate();
        return 1;
    }
    /* View files: the Files view, their files only. */
    if (ocg_ui_profile_uid() && ocg_draw_in_rect(ocg_members_prof_files_btn(), x, y)) {
        ocg_files_from_next_set(ocg_ui_profile_uid());
        ocg_dispatch_view_go(hwnd, OCG_VIEW_FILES);
        ocg_ui_invalidate();
        return 1;
    }
    if (ocg_ui_profile_uid() && ocg_draw_in_rect(ocg_members_prof_block_btn(), x, y)) {
        const oca_model *pm = ocg_ui_model();
        int on = !(pm && oca_model_is_blocked(pm, ocg_ui_profile_uid()));
        if (ocg_ui_client()) oca_client_set_block(ocg_ui_client(), ocg_ui_profile_uid(), on);
        ocg_feedback_confirm(on ? "Blocked. They can't start a conversation with you, and you won't get their direct messages."
                      : "Unblocked.");
        ocg_ui_invalidate();
        return 1;
    }
    /* A link a workspace ocg_field holds: shown as its address, so opened at once. */
    if (ocg_ui_profile_uid() && ocg_ui_model())
        for (int i = 0; i < ocg_members_n_prof_link(); i++)
            if (ocg_draw_in_rect(ocg_members_prof_link()[i].r, x, y)) {
                /* A person field opens that person's profile; a link, the address. */
                if (ocg_members_prof_link()[i].uid) { ocg_members_profile_open(ocg_members_prof_link()[i].uid); ocg_ui_invalidate(); }
                else ocg_transcript_link_open(oca_model_profile_value(ocg_ui_model(), ocg_ui_profile_uid(), ocg_members_prof_link()[i].field_id));
                return 1;
            }
    if (ocg_ui_profile_uid() && ocg_draw_in_rect(ocg_members_prof_say_btn(), x, y)) {
        ocg_voice_name_say(ocg_ui_profile_uid());   /* how the name is said, in their voice */
        return 1;
    }
    if (ocg_ui_profile_uid() && ocg_draw_in_rect(ocg_members_prof_dm_btn(), x, y)) {
        uint64_t uid = ocg_ui_profile_uid();
        ocg_ui_close_overlays();
        /* ocg_ui_close_overlays() clears ocg_ui_profile_uid(), and the pane was still in PROFILE
         * mode — so it carried on drawing a profile for id 0 and rendered the
         * fallbacks as if they were data: a "U" avatar, the literal name "user",
         * "Offline", and this very button, now pointing at nobody. Pop the pane back
         * to the member list: the profile has done its job, we are leaving for the
         * conversation. */
        ocg_ui_rp_pop();
        ocg_dms_open_dm_go(uid);
        return 1;
    }
    /* What's new: an item's link, or the card's own, opens in the browser. */
    if (ocg_ui_about_open() && ocg_about_whatsnew()) {
        for (int i = 0; i < ocg_about_n_wn_links(); i++)
            if (ocg_draw_in_rect(ocg_about_wn_links()[i].r, x, y) && ocg_about_wn_links()[i].url[0]) { ocg_workspaces_signin_open_url(ocg_about_wn_links()[i].url); return 1; }
    }
    if (ocg_ui_wsmgr_open()) {
        for (int i = 0; i < ocg_wsmgr_n_wsmgr_hits(); i++) {
            /* Inside the LIST as well as inside the button: a row scrolled under
             * the footer still has a hit-box, and it is not there to be clicked. */
            if (!ocg_draw_in_rect(ocg_wsmgr_list(), x, y) || !ocg_draw_in_rect(ocg_wsmgr_hits()[i].r, x, y)) continue;
            ocg_wsmgr_act(hwnd, ocg_wsmgr_hits()[i].row, ocg_wsmgr_hits()[i].act);
            return 1;
        }
        return 1;
    }
    /* Revoke, in the Admin > Invites tab. Confirmed: the invite stops
     * working immediately and cannot be un-revoked, only re-minted. */
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_GROUPS && ocg_ui_model() &&
        ocg_ui_groups_may_create(ocg_ui_model()) &&            /* admins, and members where allowed (REQ-307) */
        ocg_admin_groups_click(hwnd, ocg_ui_model(), x, y))
        return 1;
    /* Acknowledge, in Admin > Alerts (REQ-263): no confirmation -- it hides
     * nothing and changes nothing but who has seen it. */
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_ALERTS)
        for (int i = 0; i < ocg_admin_n_alertrows(); i++)
            if (ocg_draw_in_rect(ocg_admin_alertrows()[i].r, x, y)) {
                if (ocg_ui_client()) oca_client_srvalert_ack(ocg_ui_client(), ocg_admin_alertrows()[i].id);
                return 1;
            }
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_EMOJI)
        for (int i = 0; i < ocg_admin_n_emojirows(); i++)
            if (ocg_draw_in_rect(ocg_admin_emojirows()[i].r, x, y)) { ocg_admin_emoji_delete_ask(hwnd, ocg_admin_emojirows()[i].name); return 1; }
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_LINKIFIERS && ocg_ui_model() &&
        ocg_ui_self_role(ocg_ui_model()) >= OCW_ROLE_ADMIN && ocg_admin_linkifiers_click(hwnd, ocg_ui_model(), x, y))
        return 1;
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_PFIELDS && ocg_ui_model() && ocg_ui_self_role(ocg_ui_model()) >= OCW_ROLE_ADMIN &&
        ocg_admin_pfields_click(hwnd, ocg_ui_model(), x, y))
        return 1;
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_EMOJI)
        for (int i = 0; i < ocg_admin_n_emojiren(); i++)
            if (ocg_draw_in_rect(ocg_admin_emojiren()[i].r, x, y)) { ocg_admin_emoji_rename_ask(hwnd, ocg_admin_emojiren()[i].name); return 1; }
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_INVITES)
        for (int i = 0; i < ocg_admin_n_invrows(); i++)
            if (ocg_draw_in_rect(ocg_admin_invrows()[i].r, x, y)) {
                ocg_modal_confirm_open(hwnd, OCG_CONF_INVITE_REVOKE, ocg_admin_invrows()[i].id, "Revoke invite?",
                             "Anyone holding this invite's token will no longer be able to "
                             "use it. It cannot be un-revoked. Mint a new one instead.",
                             "Revoke");
                return 1;
            }
    if (ocg_ui_sessions_open())
        for (int i = 0; i < ocg_admin_n_sess_rows(); i++)
            if (ocg_draw_in_rect(ocg_admin_sess_rows()[i].r, x, y)) {
                oca_client_revoke_session(ocg_ui_client(), ocg_admin_sess_rows()[i].sid);
                return 1;
            }
    if (ocg_ui_form_open()) {
        /* An open list claims EVERY click while it is up, exactly as the emoji
         * picker does over the status card: a row picks, and anything else
         * closes it. Without the catch-all, a click meant to dismiss the list
         * would fall through and also hit whatever is behind it. */
        if (ocg_modal_form_sel_field() >= 0) {
            for (int i = 0; i < ocg_modal_n_form_sel_rows(); i++)
                if (ocg_draw_in_rect(ocg_modal_form_sel_rows()[i].r, x, y)) {
                    snprintf(ocg_modal_form_f()[ocg_modal_form_sel_field()].value,
                             sizeof ocg_modal_form_f()[ocg_modal_form_sel_field()].value, "%d",
                             ocg_modal_form_sel_rows()[i].val);
                    ocg_modal_form_picked(ocg_modal_form_sel_field(), ocg_modal_form_sel_rows()[i].val);
                    ocg_modal_form_sel_field_set(-1);
                    ocg_ui_invalidate();
                    return 1;
                }
            ocg_modal_form_sel_field_set(-1);
            ocg_ui_invalidate();
            return 1;
        }
        for (int i = 0; i < ocg_modal_form_n(); i++)
            if (ocg_modal_form_sel_box()[i].right > ocg_modal_form_sel_box()[i].left &&
                ocg_draw_in_rect(ocg_modal_form_sel_box()[i], x, y)) {
                ocg_modal_form_sel_field_set(i);
                /* Open ON the current value rather than at the top: a list of
                 * thirty that always opens at row one makes the setting you
                 * already have the hardest one to see. */
                ocg_modal_form_sel_scroll_set(atoi(ocg_modal_form_f()[i].value) - OCG_FORM_SEL_VISIBLE / 2);
                if (ocg_modal_form_sel_scroll() < 0) ocg_modal_form_sel_scroll_set(0);
                ocg_ui_invalidate();
                return 1;
            }
        /* The action beside a field, before the ocg_field itself: it is drawn inside
         * the field's row and would otherwise be read as a click on the row. */
        if (ocg_modal_form_has_action() && ocg_modal_form_action_field() >= 0 && !ocg_modal_form_action_busy() &&
            ocg_draw_in_rect(ocg_modal_form_action_btn(), x, y)) {
            ocg_modal_form_act(ocg_modal_form_action_field());
            ocg_ui_invalidate();
            return 1;
        }
        for (int i = 0; i < ocg_modal_n_form_hits(); i++)
            if (ocg_draw_in_rect(ocg_modal_form_hits()[i].r, x, y)) {
                if (ocg_modal_form_hits()[i].val >= OCG_FORM_SUGGEST_BASE) {   /* a suggestion: into the text */
                    ocg_modal_form_suggest(ocg_modal_form_hits()[i].field, ocg_modal_form_hits()[i].val - OCG_FORM_SUGGEST_BASE);
                    ocg_ui_invalidate();
                    return 1;
                }
                snprintf(ocg_modal_form_f()[ocg_modal_form_hits()[i].field].value,
                         sizeof ocg_modal_form_f()[ocg_modal_form_hits()[i].field].value, "%d", ocg_modal_form_hits()[i].val);
                ocg_modal_form_picked(ocg_modal_form_hits()[i].field, ocg_modal_form_hits()[i].val);
                ocg_ui_invalidate();
                return 1;
            }
        /* Clicking a field's box focuses it — the visible target is the rounded
         * box the ocg_field is drawn in. */
        for (int i = 0; i < ocg_modal_form_n(); i++)
            if (ocg_field_form_edit()[i] && ocg_draw_in_rect(ocg_modal_form_erect()[i], x, y)) {
                ocg_field_focus_set(ocg_field_form_edit()[i]);
                return 1;
            }
        if (ocg_modal_form_side()->on) {
            int cmd = ocg_draw_in_rect(ocg_modal_form_side()->up_btn, x, y) ? ocg_modal_form_side()->upload_cmd
                    : ocg_draw_in_rect(ocg_modal_form_side()->rm_btn, x, y) ? ocg_modal_form_side()->remove_cmd : 0;
            if (cmd) { ocg_ui_command(hwnd, cmd); return 1; }
        }
        if (ocg_draw_in_rect(ocg_modal_card(), x, y)) return 1;
    }
    if (ocg_ui_prefs_open()) {
        /* A slot's clear badge overlaps its tile's corner, so it is tested first. */
        for (int i = 0; i < OCG_QUICK_SLOTS; i++) {
            if (ocg_draw_in_rect(ocg_prefs_quick_clear()[i], x, y)) {
                if (ocg_reactions_quick_slots_filled() > 1) ocg_reactions_quick_slot_set(i, "");
                ocg_ui_invalidate();
                return 1;
            }
            if (ocg_draw_in_rect(ocg_prefs_quick_tile()[i], x, y)) {
                ocg_emoji_picker_open_quick(hwnd, i, ocg_prefs_quick_tile()[i]);
                return 1;
            }
        }
        for (int j = 0; ocg_prefs_pref_cat() == OCG_PC_APPEARANCE && j < OCA_RAIL_MAX; j++) {
            if (ocg_draw_in_rect(ocg_prefs_nav_show()[j], x, y)) { ocg_prefs_nav_pref_act(j, 0); return 1; }
            if (ocg_draw_in_rect(ocg_prefs_nav_up()[j], x, y))   { ocg_prefs_nav_pref_act(j, 1); return 1; }
            if (ocg_draw_in_rect(ocg_prefs_nav_dn()[j], x, y))   { ocg_prefs_nav_pref_act(j, 2); return 1; }
        }
        for (int i = 0; i < OCG_PC_COUNT; i++)
            if (ocg_draw_in_rect(ocg_prefs_pref_cats()[i], x, y)) { ocg_prefs_pref_cat_select(i); ocg_ui_invalidate(); return 1; }
        if (ocg_prefs_pref_cat() == OCG_PC_AICLIENTS)
            for (int i = 0; i < ocg_draw_n_agtbtns(); i++)
                if (ocg_draw_in_rect(ocg_draw_agtbtns()[i].r, x, y)) { ocg_admin_agents_press(hwnd, ocg_draw_agtbtns()[i].kind, ocg_draw_agtbtns()[i].id); return 1; }
        if (ocg_prefs_snd_play_click(x, y)) return 1;   /* a sound row's Play */
        for (int i = 0; i < ocg_prefs_n_pref_hits(); i++) {
            if (!ocg_draw_in_rect(ocg_prefs_pref_hits()[i].r, x, y)) continue;
            ocg_prefs_pref_choose(hwnd, ocg_prefs_pref_hits()[i].row, ocg_prefs_pref_hits()[i].val);
            /* No ocg_prefs_save() here. The footer's Save commits (ocg_ui_modal_finish ->
             * spec->commit) and Cancel restores the snapshot; persisting on every
             * click is live-apply wearing a Save button, which is how Cancel
             * became a lie in the first place. */
            return 1;
        }
        /* A click inside the card that matched no control STOPS here. It used to
         * fall through to the shell underneath — the sidebar, the transcript, the
         * autocomplete — which is how a stray click in a modal's empty space could
         * change channel behind the dimmed card. */
        if (ocg_draw_in_rect(ocg_modal_card(), x, y)) return 1;
    }
    /* The autocomplete popover floats over the transcript, so it claims clicks
     * inside it before anything underneath sees them. */
    if (ocg_composer_n_ac() > 0) {
        if (ocg_draw_in_rect(ocg_composer_ac_panel(), x, y)) {
            for (int i = 0; i < ocg_composer_n_ac(); i++)
                if (ocg_draw_in_rect(ocg_composer_ac_rows()[i], x, y)) {
                    /* As Enter and Tab do: the draft changed, so it is saved and measured again. */
                    ocg_composer_ac_sel_set(i); ocg_composer_ac_accept(); ocg_composer_ed_focus(hwnd); ocg_composer_ed_changed(hwnd);
                    break;
                }
            return 1;
        }
        ocg_composer_ac_close();     /* a click anywhere else dismisses it, then falls through */
    }
    /* The sign-in view owns the window; nothing else is on screen. */
    if (ocg_ui_view() == OCG_VIEW_SIGNIN) {
        if (ocg_workspaces_si_connecting()) {
            if (ocg_transcript_pt_in(ocg_workspaces_si_wait_cancel(), x, y))
                ocg_workspaces_si_cancel_wait(hwnd);
            else if (ocg_workspaces_si_browser() && ocg_transcript_pt_in(ocg_workspaces_si_wait_copy(), x, y))
                ocg_workspaces_signin_copy_link();
            return 1;
        }
        if (ocg_transcript_pt_in(ocg_workspaces_si_btn(), x, y))           { ocg_workspaces_signin_submit(hwnd); return 1; }
        if (ocg_workspaces_si_step() == 1 && ocg_transcript_pt_in(ocg_workspaces_si_ws_box(), x, y) && ocg_field_si_e_ws()) {
            ocg_field_focus_set(ocg_field_si_e_ws());
            return 1;
        }
        for (int i = 0; i < ocg_workspaces_si_nsrc() && i < 8; i++)
            if (ocg_transcript_pt_in(ocg_workspaces_si_browser_btn()[i], x, y)) { ocg_workspaces_signin_start_browser(hwnd, ocg_workspaces_si_src()[i].id, NULL); return 1; }
        if (ocg_transcript_pt_in(ocg_workspaces_si_cancel(), x, y))        { ocg_workspaces_signin_cancel(hwnd); return 1; }
        if (ocg_transcript_pt_in(ocg_workspaces_si_back(), x, y))          { ocg_workspaces_signin_back(hwnd);   return 1; }
        if (ocg_transcript_pt_in(ocg_workspaces_si_adv_link(), x, y))      { ocg_workspaces_signin_set_advanced(hwnd, !ocg_workspaces_si_advanced()); return 1; }
        if (ocg_transcript_pt_in(ocg_workspaces_si_invite_link(), x, y)) {
            /* The account is made on the workspace's sign-up page, in the
             * browser (AUTH.md §8.10); only the invitation is asked for here, to
             * fill that page in -- and it can be pasted there instead. */
            ocg_text_field f[1] = {
                { OCG_FF_TEXT, "Invitation", "The one-time token you were sent, if you have it to paste.", "" },
            };
            if (!ocg_modal_form_dialog(hwnd, "Create your account", f, 1)) return 1;
            snprintf(ocg_workspaces_si_invite(), OCG_WORKSPACES_SI_INVITE_CAP, "%s", f[0].value);
            ocg_workspaces_signin_start_browser(hwnd, OCW_SOURCE_ID_LOCAL, ocg_workspaces_si_invite()[0] ? ocg_workspaces_si_invite() : NULL);
            ocg_workspaces_si_invite()[0] = '\0';
            return 1;
        }
        if (ocg_transcript_pt_in(ocg_workspaces_si_reset_link(), x, y)) {
            ocg_text_field f[1] = {
                { OCG_FF_TEXT, "Reset code", "The code your administrator sent you. It works once, for a day.", "" },
            };
            if (!ocg_modal_form_dialog(hwnd, "Set a new password", f, 1)) return 1;
            char code[80]; size_t n = 0;
            for (const char *q = f[0].value; *q && n + 1 < sizeof code; q++)
                if (!isspace((unsigned char)*q)) code[n++] = (char)tolower((unsigned char)*q);
            code[n] = '\0';
            int hex = n == 64;
            for (size_t i = 0; hex && i < n; i++) hex = isxdigit((unsigned char)code[i]) != 0;
            if (!hex) {
                snprintf(ocg_workspaces_si_err(), OCG_WORKSPACES_SI_ERR_CAP, "that isn't a reset code: it is 64 letters and digits");
                ocg_ui_invalidate();
                return 1;
            }
            ocg_workspaces_signin_start_reset(hwnd, code);
            return 1;
        }
        if (ocg_transcript_pt_in(ocg_workspaces_si_remember_box(), x, y) ||
            (ocg_workspaces_si_step() == 2 && y >= (int)ocg_workspaces_si_remember_box().top &&
             y <= (int)ocg_workspaces_si_remember_box().bottom &&
             x >= (int)ocg_workspaces_si_remember_box().left && x < (int)ocg_workspaces_si_remember_box().left + 140)) {
            ocg_workspaces_si_remember_set(!ocg_workspaces_si_remember()); ocg_ui_invalidate(); return 1;
        }
        return 1;
    }
    /* The banner's button: for the connection, cut short the net thread's
     * backoff sleep. The banner itself says what happens next. */
    if (ocg_header_banner_on() && ocg_transcript_pt_in(ocg_header_retry_btn(), x, y)) {
        if (ocg_header_banner_action() == OCG_FBA_RETRY && ocg_ui_client()) oca_client_reconnect(ocg_ui_client());
        return 1;
    }
    /* An open dropdown menu takes clicks first: a row runs its command; a click
     * anywhere else dismisses it. */
    if (ocg_ui_menu()) {
        if (ocg_ui_menu() != OCG_MENU_THREAD) ocg_thread_menu_root_set(0);
        /* The flyout FIRST: the fall-through below dismisses on any unmatched
         * click, which would eat a click aimed at the second panel. */
        if (ocg_menu_sub_open()) {
            if (ocg_draw_in_rect(ocg_menu_sub_panel(), x, y)) {
                for (int i = 0; i < ocg_menu_n_subrows(); i++)
                    if ((float)y >= ocg_menu_subrows()[i].top && (float)y < ocg_menu_subrows()[i].bot) {
                        int cmd = ocg_menu_subrows()[i].cmd;
                        ocg_menu_submenu_close();
                        ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
                        ocg_ui_command(hwnd, cmd);
                        return 1;
                    }
                return 1;   /* panel but no row: consumed, stays open */
            }
        }
        for (int i = 0; i < ocg_menu_n_mirows(); i++)
            if (ocg_menu_in_view((float)y) && (float)y >= ocg_menu_mirows()[i].top && (float)y < ocg_menu_mirows()[i].bot &&
                (float)x >= ocg_menu_x() && (float)x < ocg_menu_x() + ocg_menu_w()) {
                /* A submenu parent toggles its flyout and keeps the menu up. */
                if (ocg_menu_mirows()[i].kind == OCG_MK_SUB) {
                    if (ocg_menu_sub_open()) ocg_menu_submenu_close();
                    else { ocg_menu_sub_open_set(ocg_menu_mirows()[i].cmd); ocg_menu_sub_anchor_top_set(ocg_menu_mirows()[i].top); }
                    ocg_ui_invalidate();
                    return 1;
                }
                int cmd = ocg_menu_mirows()[i].cmd, kind = ocg_ui_menu();
                ocg_menu_submenu_close();
                ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
                ocg_dispatch_menu_run_kind(hwnd, kind, cmd);
                return 1;
            }
        /* The quick-reaction row is not a command row, so it is tested separately. */
        if (ocg_ui_menu() == OCG_MENU_MSG)
            for (int i = 0; i < ocg_menu_n_menu_emoji(); i++)
                if (ocg_menu_in_view((float)y) && ocg_draw_in_rect(ocg_menu_emoji()[i], x, y)) {
                    ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
                    ocg_messagemenu_msg_menu_react(i);
                    return 1;
                }
        ocg_menu_submenu_close();
        ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1); return 1;
    }
    /* A call's controls, wherever they are drawn -- the call view, the in-call
     * strip, the Calls section, the header's call button (REQ-301-303). */
    if (!ocg_ui_more_open() && !ocg_ui_modal_open() && ocg_calls_call_click(hwnd, x, y)) return 1;
    /* The "More" overflow flyout takes clicks next. */
    if (ocg_ui_more_open()) {
        for (int i = 0; i < ocg_sidebar_n_moreflyrows(); i++)
            if ((float)y >= ocg_sidebar_moreflyrows()[i].top && (float)y < ocg_sidebar_moreflyrows()[i].bot &&
                (float)x >= OCG_RAIL_W && (float)x < OCG_RAIL_W + 6 + 196) {
                ocg_ui_more_open_set(0);
                ocg_dispatch_view_go(hwnd, ocg_sidebar_moreflyrows()[i].act);
                return 1;
            }
        ocg_ui_more_open_set(0);
        return 1;
    }
    /* Left-nav rail: switch the primary view (VIEW_*), or open a dropdown for the
     * special icons (switcher / new / profile) / the More overflow. */
    if ((float)x < OCG_RAIL_W) {
        for (int i = 0; i < ocg_sidebar_n_navrows(); i++)
            if ((float)y >= ocg_sidebar_navrows()[i].top && (float)y < ocg_sidebar_navrows()[i].bot) {
                int act = ocg_sidebar_navrows()[i].act;
                if (act >= 0)                  ocg_dispatch_view_go(hwnd, act);
                else if (act == OCG_NAV_MORE)      { ocg_ui_more_open_set(!ocg_ui_more_open()); }
                else if (act == OCG_NAV_SWITCHER)  { ocg_workspaces_open_switcher(hwnd); }
                else if (act == OCG_NAV_NEW)       { ocg_dispatch_open_new_menu(hwnd); }
                else if (act == OCG_NAV_PROFILE)   { ocg_dispatch_open_profile_menu(hwnd); }
                return 1;
            }
        return 1;   /* clicks in the rail gutter do nothing, but are swallowed */
    }
    if (ocg_ui_view() == OCG_VIEW_ADMIN)
        for (int i = 0; i < OCG_ADM_COUNT; i++)
            if (ocg_draw_in_rect(ocg_admin_adm_tabs()[i], x, y)) { ocg_admin_select(i); return 1; }
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_USAGE && ocg_admin_usage_click(x, y)) return 1;
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_MEMBERS && ocg_admin_members_click(x, y)) return 1;
    /* The Files view has no sidebar, so its clicks must be served before the
     * transcript-only guard below. */
    if (ocg_ui_view() == OCG_VIEW_FILES && ocg_files_click(hwnd, x, y)) return 1;
    /* Scoped to the pane's own column: empty pane space must swallow a click
     * (the modal-background rule), but the SIDEBAR is not this pane — it is
     * drawn, hoverable, and its shelf/conversation handlers live further down.
     * The unscoped swallow made the whole sidebar dead in this view. */
    if (ocg_ui_view() == OCG_VIEW_DIRECTORY && (float)x > OCG_RAIL_W + OCG_SIDEBAR_W) {
        if (ocg_members_dir_click(hwnd, (float)x, (float)y)) return 1;
        for (int i = 0; i < ocg_activity_n_listrows(); i++)
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, x, y)) {
                ocg_members_profile_open(ocg_activity_listrows()[i].mid);
                return 1;
            }
        return 1;
    }
    /* Scoped exactly as the Directory block above, for the same reason. */
    if (ocg_ui_view() == OCG_VIEW_THREADS && (float)x > OCG_RAIL_W + OCG_SIDEBAR_W) {
        if (ocg_draw_in_rect(ocg_thread_threads_unread_btn(), x, y)) {
            /* Re-asks rather than filtering what is loaded: "unread" is the
             * server's answer, and a client-side filter would go stale the
             * moment a reply arrived. */
            ocg_thread_threads_unread_set(!ocg_thread_threads_unread());
            oca_client_list_threads(ocg_ui_client(),
                ocg_thread_threads_unread() ? OCW_THREADF_UNREAD : OCW_THREADF_ALL);
            return 1;
        }
        {
            const oca_model *tm = ocg_ui_model();
            for (int i = 0; tm && i < (int)tm->n_threads && i < 32; i++)
                if (ocg_draw_in_rect(ocg_thread_follow_hit()[i], x, y)) {
                    ocg_thread_menu_root_set(tm->threads[i].root_id);
                    ocg_menu_target_set(tm->threads[i].root_id);
                    ocg_menu_target2_set(tm->threads[i].channel_id);
                    ocg_menu_n_mi_set(0);
                    OCG_MI_ITEM(700, "Turn off replies");
                    OCG_MI_ITEM(701, "Mark as read");
                    ocg_ui_menu_set(OCG_MENU_THREAD); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
                    ocg_menu_w_set(200);
                    ocg_menu_x_set(ocg_thread_follow_hit()[i].left - 160);
                    ocg_menu_y_set(ocg_thread_follow_hit()[i].bottom + 4);
                    return 1;
                }
        }
        for (int i = 0; i < ocg_activity_n_listrows(); i++)
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, x, y)) {
                /* Opening it IS reading it (REQ-062): the unread count is about
                 * replies you have not seen, and you are about to see them. */
                uint64_t root = ocg_activity_listrows()[i].mid, cid = ocg_activity_listrows()[i].cid;
                oca_client_mark_thread_read(ocg_ui_client(), root, 0);
                ocg_ui_select_channel(cid);
                ocg_ui_view_set(OCG_VIEW_HOME);
                oca_client_open_thread(ocg_ui_client(), cid, root);
                return 1;
            }
        return 1;
    }
    if (ocg_ui_view() == OCG_VIEW_ACTIVITY) {
        /* From: a filter over what is listed, so nothing is asked again. */
        for (int i = 0; i < OCA_ACT_FROM_COUNT; i++)
            if (ocg_draw_in_rect(ocg_activity_act_from_r()[i], x, y)) { ocg_activity_act_from_set(i); ocg_ui_invalidate(); return 1; }
        for (int i = 0; i < OCG_AF_COUNT; i++)
            if (ocg_draw_in_rect(ocg_activity_act_filters()[i], x, y)) {
                uint8_t was = ocg_activity_act_wire_filter();
                ocg_activity_act_filter_set(i);
                /* Only the tabs that ask a DIFFERENT question re-fetch; moving
                 * between the four involved-me tabs is a local filter. */
                if (ocg_activity_act_wire_filter() != was)
                    oca_client_list_activity(ocg_ui_client(), ocg_activity_act_wire_filter());
                return 1;
            }
        for (int i = 0; i < ocg_activity_n_listrows(); i++)
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, x, y)) {
                /* Stay in Activity: the list is navigation, so you can walk it.
                 * The conversation opens beside it, jumped to that message —
                 * fetch-around (ARCH-96) reaches it even years back. */
                ocg_activity_act_selected_set(ocg_activity_listrows()[i].mid);
                if (ocg_activity_listrows()[i].mid & OCG_ACT_TODO_BIT) {   /* a to-do's reminder: To-do */
                    ocg_dispatch_view_go(hwnd, OCG_VIEW_LATER);
                    return 1;
                }
                if (ocg_activity_listrows()[i].mid & OCG_ACT_NOTICE_BIT) {
                    /* A summary notice: opened beside its conversation. */
                    uint64_t id = ocg_activity_listrows()[i].mid & ~OCG_ACT_NOTICE_BIT;
                    uint8_t scope = OCW_SUM_RANGE;
                    const oca_model *am = ocg_ui_model();
                    for (size_t k = 0; am && k < am->n_activity; k++)
                        if (am->activity[k].kind == OCW_ACT_SUMMARY && am->activity[k].message_id == id)
                            scope = (uint8_t)atoi(am->activity[k].text ? am->activity[k].text : "");
                    ocg_summary_open_notice(hwnd, id, ocg_activity_listrows()[i].cid, scope);
                    return 1;
                }
                if (ocg_activity_listrows()[i].cid) ocg_ui_select_channel(ocg_activity_listrows()[i].cid);
                ocg_history_jump_mid_set(ocg_activity_listrows()[i].mid);
                ocg_history_jump_deadline_set(ocg_ui_now_ms() + 1500);
                ocg_history_hist_jump(ocg_ui_sel(), ocg_history_jump_mid());
                return 1;
            }
    }
    /* Later's channel column. A client-side filter, not a refetch:
     * LIST_SAVED carries no channel argument, unlike LIST_FILES. The scroll offset
     * resets with the filter, or a short list inherits a long one's offset and
     * renders empty. */
    if (ocg_ui_view() == OCG_VIEW_LATER)
        for (int i = 0; i < ocg_sidebar_n_lchan_rows(); i++)
            if (ocg_draw_in_rect(ocg_sidebar_lchan_rows()[i], x, y)) {
                uint64_t want = (i == 0) ? 0 : ocg_sidebar_lchan()[i - 1].id;
                if (want != ocg_thread_later_chan()) { ocg_thread_later_chan_set(want); ocg_draw_ovl_scroll_set(0); }
                return 1;
            }
    /* To-do (REQ-231): New to-do, a checkbox, a to-do's Edit and Delete. */
    if (ocg_ui_view() == OCG_VIEW_LATER) {
        if (ocg_draw_in_rect(ocg_thread_todo_new_btn(), x, y)) { ocg_dispatch_todo_dialog(hwnd, 0); return 1; }
        for (int i = 0; i < ocg_thread_n_todo_hits(); i++) {
            const ocg_todo_hit *th = &ocg_thread_todo_hits()[i];
            if (!ocg_draw_in_rect(th->r, x, y)) continue;
            if (th->what == OCG_TODO_HIT_CHECK && !th->task) oca_client_saved_done(ocg_ui_client(), th->id, !th->done);
            else if (th->what == OCG_TODO_HIT_CHECK)  oca_client_set_todo(ocg_ui_client(), th->done ? OCW_TODO_UNDONE : OCW_TODO_DONE, th->id, NULL, 0, 0);
            else if (th->what == OCG_TODO_HIT_EDIT)   ocg_dispatch_todo_dialog(hwnd, th->id);
            else if (th->what == OCG_TODO_HIT_DELETE) oca_client_set_todo(ocg_ui_client(), OCW_TODO_DELETE, th->id, NULL, 0, 0);
            ocg_ui_invalidate();
            return 1;
        }
    }
    /* A Later row's reminder: its menu (REQ-283). */
    if (ocg_ui_view() == OCG_VIEW_LATER && ocg_reminders_click(hwnd, x, y)) {   /* Later's Reminders (REQ-283) */
        if (ocg_ui_view() != OCG_VIEW_LATER) ocg_dispatch_view_go(hwnd, OCG_VIEW_LATER);   /* back to the list, after its form */
        return 1;
    }
    if (ocg_ui_view() == OCG_VIEW_LATER)
        for (int i = 0; i < ocg_thread_n_remhits(); i++)
            if (ocg_draw_in_rect(ocg_thread_remhits()[i].r, x, y)) {
                ocg_reminders_menu_open(hwnd, ocg_thread_remhits()[i].mid, ocg_thread_remhits()[i].cid,
                                 ocg_thread_remhits()[i].r.left, ocg_thread_remhits()[i].r.bottom + 4, ocg_thread_remhits()[i].at);
                return 1;
            }
    /* Later rows: the action button first, then the row itself. */
    if (ocg_ui_view() == OCG_VIEW_LATER)
        for (int i = 0; i < ocg_activity_n_listrows(); i++) {
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].act, x, y)) {
                oca_client_save_item(ocg_ui_client(), ocg_activity_listrows()[i].mid, OCW_SAVE_REMOVE);
                return 1;
            }
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, x, y)) {
                ocg_ui_view_set(OCG_VIEW_HOME);
                if (ocg_activity_listrows()[i].cid) ocg_ui_select_channel(ocg_activity_listrows()[i].cid);
                ocg_history_jump_mid_set(ocg_activity_listrows()[i].mid);
            ocg_history_jump_deadline_set(ocg_ui_now_ms() + 1500);
                ocg_history_hist_jump(ocg_ui_sel(), ocg_history_jump_mid());
                ocg_ui_select_tab(OCG_TAB_MESSAGES);
                ocg_composer_layout_composer(hwnd);
                return 1;
            }
        }
    if (ocg_ui_view() == OCG_VIEW_DMS) {
        /* The pencil opens the PANE now (REQ-229), not the old card. */
        if (ocg_draw_in_rect(ocg_sidebar_dm_compose_btn(), x, y)) { ocg_composer_open_new_message(hwnd); return 1; }
        for (int i = 0; i < ocg_sidebar_n_dmrows(); i++)
            if (ocg_draw_in_rect(ocg_sidebar_dmrows()[i].r, x, y)) {
                ocg_ui_select_channel(ocg_sidebar_dmrows()[i].cid);
                return 1;
            }
    }
    /* Everything below is only meaningful in the transcript views — EXCEPT
     * the sidebar column, which the Threads, People, Drafts and New Message
     * panes keep (ocg_dispatch_sidebar_kind() == OCG_SBK_CHANNELS) and whose handlers live
     * below: the workspace header, the destinations shelf, the channel rows.
     * Swallowing the whole window here left that column drawn, hoverable and
     * dead in every pane view — this guard is about the MIDDLE column. Middle-
     * column rects below cannot misfire on a sidebar click: every one of them
     * lives right of OCG_RAIL_W + OCG_SIDEBAR_W. */
    if (!ocg_ui_transcript_shell() &&
        !(ocg_dispatch_sidebar_kind() == OCG_SBK_CHANNELS &&
          (float)x >= OCG_RAIL_W && (float)x < OCG_RAIL_W + OCG_SIDEBAR_W))
        return 1;

    /* Header buttons + workspace header. */
    if (ocg_draw_in_rect(ocg_sidebar_hdr_compose(), x, y)) { ocg_composer_open_new_message(hwnd); return 1; }
    /* The dot sits inside the workspace-header button, so it must be tested
     * first or the menu swallows it. It only exists while retrying is
     * meaningful — see ocg_sidebar_draw_sidebar. */
    if (ocg_draw_in_rect(ocg_sidebar_ws_dot(), x, y)) {
        oca_client_reconnect(ocg_ui_client());      /* the connection banner says what happens next */
        return 1;
    }
    if (ocg_draw_in_rect(ocg_sidebar_ws_hdr_btn(), x, y))  { ocg_workspaces_open_ws_menu(hwnd); return 1; }
    /* Section kebab -> that section's Filter/Sort menu. Slack's placement, and
     * the right one: these are PER-SECTION settings, so a single header gear
     * would have to ask which section you meant. */
    if (ocg_sidebar_sb_hover_sec() >= 0 && ocg_draw_in_rect(ocg_sidebar_sb_kebab(), x, y)) {
        ocg_sidebar_open_section_menu(hwnd, ocg_sidebar_sb_hover_sec());
        return 1;
    }
    /* The channel tabs. Selecting a tab re-asks the server rather than
     * showing a cached list: pins and files change from other clients, and a
     * stale list is worse than a moment's load. */
    for (int t = 0; t < OCG_TAB_COUNT; t++)
        if (ocg_draw_in_rect(ocg_header_tab_r()[t], x, y)) { ocg_ui_select_tab(t); return 1; }
    {   /* ...and the bookmarks shown as tabs. */
        int nl = 0;
        const ocg_bm_chip *lt = ocg_header_link_tabs(&nl);
        const oca_model *lm = ocg_ui_model();
        const oca_channel *lc = lm && ocg_ui_sel() ? oca_model_channel((oca_model *)lm, ocg_ui_sel()) : NULL;
        for (int i = 0; lc && i < nl; i++)
            if (ocg_draw_in_rect(lt[i].r, x, y) && lt[i].ix < lc->n_bookmarks) {
                ocg_ui_select_link_tab(lc->bookmarks[lt[i].ix].id);
                ocg_composer_layout_composer(hwnd);
                return 1;
            }
        if (ocg_ui_tab() == OCG_TAB_LINK && lm && !lm->thread_open && ocg_linktab_click(hwnd, x, y)) return 1;
    }
    {   /* The channel's bookmarks: a chip opens; "+N" lists the rest; + adds. */
        int nb = 0;
        const ocg_bm_chip *bc = ocg_header_bm_chips(&nb);
        for (int i = 0; i < nb; i++)
            if (ocg_draw_in_rect(bc[i].r, x, y)) { ocg_dispatch_bookmark_open(hwnd, bc[i].ix); return 1; }
        if (ocg_draw_in_rect(ocg_header_bm_more(), x, y)) {
            ocg_dispatch_bookmark_menu(hwnd, -1, ocg_header_bm_more().left, ocg_header_bm_more().bottom + 4);
            return 1;
        }
        if (ocg_draw_in_rect(ocg_header_bm_add(), x, y)) { ocg_dispatch_bookmark_edit(hwnd, -1); return 1; }
    }
    /* The header's Summarize: its spans, in a menu under it (REQ-310). */
    if (ocg_draw_in_rect(ocg_header_sum_hdr_btn(), x, y) && ocg_ui_sel()) {
        ocg_summary_sum_menu_open(ocg_header_sum_hdr_btn(), ocg_ui_sel());
        ocg_ui_invalidate();
        return 1;
    }
    /* Talking mode on or off for the conversation on screen (REQ-291). */
    if (ocg_draw_in_rect(ocg_header_listen_btn(), x, y)) {
        const oca_model *lm = ocg_ui_model();
        int on = lm && oca_model_listening_channel(lm) == ocg_ui_sel();
        ocg_voice_listen_set(hwnd, on ? 0 : 1);
        return 1;
    }
    if (ocg_draw_in_rect(ocg_header_dms_new_btn(), x, y)) { ocg_composer_open_new_message(hwnd); return 1; }
    if (ocg_draw_in_rect(ocg_header_hist_back_btn(), x, y)) { ocg_history_hist_go(-1); return 1; }
    if (ocg_draw_in_rect(ocg_header_hist_fwd_btn(), x, y))  { ocg_history_hist_go( 1); return 1; }
    /* Add people, beside the count: the pane, with the people picker. */
    if (ocg_draw_in_rect(ocg_header_addppl_btn(), x, y) && ocg_ui_sel()) {
        ocg_members_open(hwnd, ocg_ui_sel(), 1);
        return 1;
    }
    /* A new channel's cards, each the action it names. */
    if (ocg_ui_sel() && ocg_ui_main_is_conversation()) {
        const oca_model *em = ocg_ui_model();
        const oca_channel *ec = em ? oca_model_channel((oca_model *)em, ocg_ui_sel()) : NULL;
        if (ec && ec->n_msgs == 0) {
            if (ocg_draw_in_rect(g_empty_cards[0], x, y)) { ocg_members_open(hwnd, ocg_ui_sel(), 1); return 1; }
            if (ocg_draw_in_rect(g_empty_cards[1], x, y)) { ocg_about_act(hwnd, ec, OCG_ABOUT_ACT_DESC); return 1; }
            if (ocg_draw_in_rect(g_empty_cards[2], x, y)) { ocg_dispatch_bookmark_edit(hwnd, -1); return 1; }
        }
    }
    /* The member chip toggles the roster pane. */
    if (ocg_draw_in_rect(ocg_header_memchip(), x, y)) {
        ocg_ui_show_members_set(!ocg_ui_show_members());
        ocg_composer_layout_composer(hwnd);
        return 1;
    }
    /* About-tab actions (REQ-034/035/036). */
    if (ocg_ui_tab() == OCG_TAB_ABOUT && ocg_ui_sel()) {
        const oca_model *am = ocg_ui_model();
        const oca_channel *ac = am ? oca_model_channel((oca_model *)am, ocg_ui_sel()) : NULL;
        if (ac && ocg_draw_in_rect(ocg_about_topic(), x, y))      { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_TOPIC); return 1; }
        if (ac && ocg_draw_in_rect(ocg_about_desc(), x, y))       { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_DESC); return 1; }
        if (ac && ac->kind == OCW_CHANNEL_KIND_SEARCH && ocg_draw_in_rect(ocg_about_rename(), x, y)) {
            /* A search channel's creator changes what it searches (SEARCH-CHANNELS.md). */
            ocg_text_field f[1] = { { OCG_FF_TEXT, "Search", "Everyone in the channel sees what the new search finds, and is told it changed.", "" } };
            snprintf(f[0].value, sizeof f[0].value, "%s", ac->sc_query);
            if (ocg_modal_form_dialog(hwnd, "Edit search", f, 1) && f[0].value[0])
                oca_client_set_search_query(ocg_ui_client(), ocg_ui_sel(), f[0].value);
            return 1;
        }
        if (ac && ocg_draw_in_rect(ocg_about_rename(), x, y))     { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_RENAME); return 1; }
        if (ac && ocg_draw_in_rect(ocg_about_hooks(), x, y))      { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_HOOKS); return 1; }
        if (ac && ocg_draw_in_rect(ocg_about_visibility(), x, y)) { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_VISIBILITY); return 1; }
        if (ac && ocg_draw_in_rect(ocg_about_post_policy(), x, y)) { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_POST_POLICY); return 1; }
        if (ac && ocg_draw_in_rect(ocg_about_call_policy(), x, y)) { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_CALL_POLICY); return 1; }
        if (ac && ocg_draw_in_rect(ocg_about_feed_add(), x, y))   { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_FEED_ADD); return 1; }
        if (ac && ocg_about_feed_remove_at(ac, x, y)) return 1;
        if (ac && ocg_about_mail_at(hwnd, ac, x, y)) return 1;
        if (ac && ocg_draw_in_rect(ocg_about_archive(), x, y))    { ocg_about_act(hwnd, ac, OCG_ABOUT_ACT_ARCHIVE); return 1; }
        if (ac && ocg_draw_in_rect(ocg_about_props(), x, y))      { ocg_chprops_open(hwnd, ac->channel_id, OCG_CHP_ABOUT); return 1; }
    }
    /* A muted person's reaction in the who-reacted pane: Show, this one (SET_USER_MUTE). */
    {
        const oca_model *rxm = ocg_ui_model();
        if (rxm && rxm->reactlist_open && !ocg_ui_modal_open())
            for (int i = 0; i < ocg_reactions_n_rx_show_hits(); i++)
                if (ocg_draw_in_rect(ocg_reactions_rx_show_hits()[i].r, x, y)) { ocg_reactions_rx_reveal(i); ocg_ui_invalidate(); return 1; }
    }
    /* The replies row under a thread's parent opens the thread (REQ-060).
     * Tested before the message rows, which cover the same pixels. */
    for (int i = 0; i < ocg_msgtext_n_rephits(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_rephits()[i].r, x, y)) {
            if (ocg_ui_client()) { ocg_history_scroll_set(0); oca_client_open_thread(ocg_ui_client(), ocg_ui_sel(), ocg_msgtext_rephits()[i].mid); }
            return 1;
        }
    /* An app's blocks: a button, a menu, a picker, an input; and the pane's
     * Submit and Cancel (APPS.md §7.2). Before the message rows. */
    if (!ocg_ui_modal_open() && ocg_appviews_click(hwnd, (float)x, (float)y)) return 1;
    /* A poll's option: vote for it, or take the vote back (REQ-225); and its
     * "See who voted". Before the message rows, which cover the same pixels. */
    for (int i = 0; i < ocg_msgtext_n_pollhits(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_pollhits()[i].r, x, y)) { ocg_transcript_poll_toggle(ocg_msgtext_pollhits()[i].mid, ocg_msgtext_pollhits()[i].idx); return 1; }
    for (int i = 0; i < ocg_msgtext_n_pollwho(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_pollwho()[i].r, x, y)) { ocg_thread_poll_voters_open(ocg_msgtext_pollwho()[i].mid); return 1; }
    for (int i = 0; i < ocg_msgtext_n_polledit(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_polledit()[i].r, x, y)) {
            ocg_composer_poll_compose_open(hwnd, ocg_ui_msg_channel_of(ocg_msgtext_polledit()[i].mid), ocg_msgtext_polledit()[i].mid);
            return 1;
        }
    /* A reaction chip: +1 it, or undo it if it is already yours (REQ-070).
     * Tested before the message rows, which cover the same pixels. */
    for (int i = 0; i < ocg_reactions_n_chips() && !ocg_ui_conv_e2e_locked(); i++)
        if (ocg_draw_in_rect(ocg_reactions_chips()[i].r, x, y)) {
            /* A reply's chips belong to the thread's channel, not the selected
             * one — the same lookup the message menu does. */
            const oca_model *rm = ocg_ui_model();
            uint64_t rch = ocg_ui_sel();
            if (rm && rm->thread_open && !ocg_ui_find_msg(oca_model_channel((oca_model *)rm, ocg_ui_sel()),
                                                   ocg_reactions_chips()[i].mid))
                rch = rm->thread_channel;
            oca_client_react(ocg_ui_client(), rch, ocg_reactions_chips()[i].mid, ocg_reactions_chips()[i].emoji,
                            ocg_reactions_chips()[i].mine ? OCW_REACT_REMOVE : OCW_REACT_ADD);
            /* The who-reacted pane is a snapshot the server sent, not something
             * the reaction events update, so a chip pressed THERE has to ask for
             * it again or the pane keeps showing what was true a moment ago. */
            if (rm && rm->reactlist_open && rm->reactlist_message == ocg_reactions_chips()[i].mid)
                oca_client_list_reactions(ocg_ui_client(), rch, ocg_reactions_chips()[i].mid);
            return 1;
        }
    if (ocg_files_click(hwnd, x, y)) return 1;
    /* The summary pane: a chevron shows or hides a topic's details; a citation
     * goes to its message, the pane staying open. */
    if (ocg_ui_show_members() && ocg_ui_rp_mode() == OCG_RP_SUMMARY)
        for (int i = 0; i < ocg_summary_n_sumhits(); i++)
            if (ocg_draw_in_rect(ocg_summary_sumhits()[i].r, x, y)) {
                ocg_summary_hit_run(hwnd, i);
                return 1;
            }
    /* Rows of the open pins overlay. */
    for (int i = 0; i < ocg_thread_n_pinrows(); i++) {
        if (ocg_draw_in_rect(ocg_thread_pinrows()[i].unpin, x, y)) {
            oca_client_pin(ocg_ui_client(), ocg_ui_sel(), ocg_thread_pinrows()[i].mid, OCW_PIN_REMOVE);
            return 1;
        }
        if (ocg_draw_in_rect(ocg_thread_pinrows()[i].row, x, y)) {
            /* Jump to it in the transcript — a pin is a pointer into the
             * conversation, so landing on it in context is the point. */
            ocg_history_jump_mid_set(ocg_thread_pinrows()[i].mid);
            ocg_history_jump_deadline_set(ocg_ui_now_ms() + 1500);
            ocg_history_hist_jump(ocg_ui_sel(), ocg_history_jump_mid());
            oca_client_close_pins(ocg_ui_client());
            return 1;
        }
    }
    /* Members toggle. */
    if (ocg_draw_in_rect(ocg_header_name_btn(), x, y) && ocg_ui_sel()) { ocg_chprops_open(hwnd, ocg_ui_sel(), OCG_CHP_ABOUT); return 1; }
    if (ocg_draw_in_rect(ocg_header_members_btn(), x, y)) {
        ocg_ui_show_members_set(!ocg_ui_show_members());
        ocg_composer_layout_composer(hwnd);
        return 1;
    }
    /* Composer attach (+) and send buttons. */
    /* The hover toolbar is inside the image, so it must be tested first or the
     * image's own click (expand) swallows it. */
    for (int i = 0; i < ocg_msgtext_n_thumb_dl(); i++) {
        if (!ocg_draw_in_rect(ocg_msgtext_thumb_dl()[i].r, x, y)) continue;
        const oca_model *tm = ocg_ui_model();
        const oca_channel *tc = tm ? oca_model_channel((oca_model *)tm, ocg_ui_sel()) : NULL;
        const oca_msg *tmsg = ocg_ui_find_msg(tc, ocg_msgtext_thumb_dl()[i].mid);
        int ix = ocg_msgtext_thumb_dl()[i].attach_ix;
        int kebab = ix < 0;
        if (kebab) ix = -ix - 1;
        if (!tmsg || ix < 0 || ix >= tmsg->n_attach) return 1;
        const oca_attachment *at = &tmsg->attach[ix];
        if (!kebab) { ocg_draw_download_attachment(hwnd, at); return 1; }

        /* Slack's menu here also offers copy-link, save-for-later and share.
         * Those map to REQ-232, REQ-231 and REQ-057, none of which exist yet —
         * offering them greyed out would be four dead entries, so the menu is
         * only what actually works. */
        /* The image kebab, on the app's own menu now. */
        ocg_menu_n_mi_set(0);
        OCG_MI_ITEM(1, "View full size");
        OCG_MI_ITEM(2, "Save image as");
        OCG_MI_SEP();
        OCG_MI_ITEM(3, "Copy filename");
        OCG_MI_ITEM(5, oca_model_file_starred(tm, at->id) ? "Unstar" : "Star");
        if (tm && tmsg->author_id == tm->user_id) OCG_MI_ITEM(4, "Edit description");   /* its uploader's */
        ocg_ui_menu_set(OCG_MENU_THUMB); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(220);
        ocg_menu_target_set(at->id); ocg_menu_target2_set(0);
        ocg_menu_x_set((float)x); ocg_menu_y_set((float)y);
        {
            float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
            ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
            float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
            if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
            if (ocg_menu_y() < 8) ocg_menu_y_set(8);
            if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
        }
        return 1;
    }
    for (int i = 0; i < ocg_msgtext_n_thumb_hits(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_thumb_hits()[i].r, x, y)) {
            if (ocg_msgtext_thumb_hits()[i].ix >= 0) {                /* a video message: play it */
                const oca_model *vmm = ocg_ui_model();
                const oca_channel *vc = vmm ? oca_model_channel((oca_model *)vmm, ocg_ui_sel()) : NULL;
                const oca_msg *vmsg = ocg_ui_find_msg(vc, ocg_msgtext_thumb_hits()[i].mid);
                if (vmsg && ocg_msgtext_thumb_hits()[i].ix < vmsg->n_attach)
                    ocg_composer_vm_open_player(hwnd, &vmsg->attach[ocg_msgtext_thumb_hits()[i].ix]);
                return 1;
            }
            ocg_ui_lightbox_set(ocg_msgtext_thumb_hits()[i].id);
            oca_client_file_opened(ocg_ui_client(), ocg_msgtext_thumb_hits()[i].id);
            return 1;
        }
    /* A forward card goes to the message it quotes (REQ-057), through the same
     * arming a permalink uses: if the original is outside the loaded window the
     * tick fetches around it (ARCH-96) and the flash lands when it arrives. */
    for (int i = 0; i < ocg_msgtext_n_fwd_hits(); i++)
        if (ocg_draw_in_rect(ocg_msgtext_fwd_hits()[i].r, x, y)) {
            const oca_model *fm = ocg_ui_model();
            if (!fm || !oca_model_channel((oca_model *)fm, ocg_msgtext_fwd_hits()[i].chan)) {
                ocg_feedback_failed("That conversation is not one you can see.");
                return 1;
            }
            ocg_ui_view_set(OCG_VIEW_HOME);
            ocg_ui_close_overlays();
            ocg_ui_select_channel(ocg_msgtext_fwd_hits()[i].chan);
            ocg_history_jump_mid_set(ocg_msgtext_fwd_hits()[i].mid);
            ocg_history_jump_deadline_set(ocg_ui_now_ms() + 4000);
            ocg_history_hist_jump(ocg_ui_sel(), ocg_history_jump_mid());
            ocg_ui_select_tab(OCG_TAB_MESSAGES);
            ocg_composer_layout_composer(hwnd);
            ocg_ui_invalidate();
            return 1;
        }
    if (ocg_draw_in_rect(ocg_header_unread_jump(), x, y)) {
        /* Jump to the first message past the marker, reusing the search-hit
         * machinery: same scroll-into-view and flash. */
        const oca_model *jm = ocg_ui_model();
        const oca_channel *jc = jm ? oca_model_channel((oca_model *)jm, ocg_ui_sel()) : NULL;
        if (jc) for (size_t i = 0; i < jc->n_msgs; i++)
            if (jc->msgs[i].message_id > ocg_msgtext_unread_from()) {
                ocg_history_jump_mid_set(jc->msgs[i].message_id);
                ocg_history_jump_deadline_set(ocg_ui_now_ms() + 2000);
                break;
            }
        return 1;
    }
    if (ocg_composer_ftray_click(hwnd, x, y)) return 1;
    if (ocg_composer_dmconv_click(x, y)) return 1;
    if (ocg_composer_ephemeral_click(x, y)) return 1;   /* a message only you see: Dismiss */   /* a DM's proposal: Agree, Decline, Withdraw */
    if (ocg_draw_in_rect(ocg_composer_attach_btn(), x, y)) { ocg_composer_upload_file(hwnd); return 1; }
    if (ocg_draw_in_rect(ocg_composer_video_btn(), x, y)) { ocg_composer_vm_command(hwnd, OCG_VMC_OPEN); return 1; }
    if (ocg_draw_in_rect(ocg_composer_audio_btn(), x, y)) { ocg_composer_vm_command(hwnd, OCG_VMC_OPEN_AUDIO); return 1; }
    /* Hold the microphone to talk: the press opens it, the release closes it.
     * SDL captures the mouse while a button is down, so the release arrives here
     * wherever the pointer has gone; capturing it again ourselves fought that. */
    if (ocg_draw_in_rect(ocg_composer_mic_btn(), x, y)) { ocg_composer_dict_ptt_down(hwnd, OCG_DH_MOUSE); return 1; }
    if (ocg_draw_in_rect(ocg_composer_freetalk_btn(), x, y)) { ocg_composer_dict_freetalk_toggle(hwnd); return 1; }
    /* The Home sidebar's destinations shelf (REQ-228) — before the conversation
     * rows below it, which start where the shelf ends. */
    /* ocg_dispatch_sidebar_kind(), not ocg_ui_transcript_shell(): the shelf is drawn in the Drafts
     * and New Message panes too (they keep this sidebar), and gating on the
     * transcript left the row you came from drawn but dead once you arrived. */
    if (ocg_dispatch_sidebar_kind() == OCG_SBK_CHANNELS &&
        x >= OCG_RAIL_W && x < OCG_RAIL_W + OCG_SIDEBAR_W) {
        for (int i = 0; i < ocg_sidebar_n_shelf(); i++)
            if (y >= ocg_sidebar_shelf_rows()[i].top && y < ocg_sidebar_shelf_rows()[i].bot) {
                ocg_ui_view_set(ocg_sidebar_shelf_rows()[i].view);
                /* A destination that lists server state asks for it on arrival,
                 * as the rail's Activity row does — otherwise the pane shows
                 * whatever was last fetched, which for a first visit is nothing. */
                if (ocg_ui_view() == OCG_VIEW_THREADS)
                    oca_client_list_threads(ocg_ui_client(),
                        ocg_thread_threads_unread() ? OCW_THREADF_UNREAD : OCW_THREADF_ALL);
                if (ocg_ui_view() == OCG_VIEW_DRAFTS && ocg_ui_client()) {
                    oca_client_list_drafts(ocg_ui_client());
                    oca_client_list_scheduled(ocg_ui_client());
                }
                ocg_composer_layout_composer(hwnd);
                return 1;
            }
    }
    if (ocg_draw_in_rect(ocg_composer_emoji_btn(), x, y))  { ocg_ui_picker_open(hwnd, 0); return 1; }
    if (ocg_draw_in_rect(ocg_composer_preview_btn(), x, y)) { ocg_composer_preview_set(hwnd, !ocg_draw_preview()); return 1; }
    if (ocg_draw_in_rect(ocg_composer_also_btn(), x, y)) { ocg_composer_also_chan_set(!ocg_composer_also_chan()); ocg_ui_invalidate(); return 1; }
    /* The formatting toolbar. Focus first: the button acts on the
     * field's selection, and clicking chrome must not be what takes the caret
     * away from the text it is about to wrap. */
    for (int i = 0; i < OCG_FMT_COUNT; i++)
        if (ocg_draw_in_rect(ocg_composer_fmt_btn()[i], x, y)) {
            ocg_composer_ed_focus(hwnd);
            ocg_composer_ed_format(i);
            ocg_composer_ed_changed(hwnd);
            return 1;
        }
    if (ocg_draw_in_rect(ocg_composer_time_btn(), x, y)) { ocg_composer_time_insert_open(hwnd); return 1; }
    if (ocg_draw_in_rect(ocg_composer_at_btn(), x, y)) {
        /* Insert the trigger at the caret and let the normal completion path
         * take over, so the button and typing "@" behave identically. */
        {
            ocg_composer_ed_focus(hwnd);
            ocg_composer_ed_insert(u"@");
            ocg_composer_ac_rebuild();
            ocg_ui_invalidate();
        }
        return 1;
    }
    /* A disabled half still CONSUMES the click — it is a button, and a button
     * you can see is not a hole through to whatever is behind it. */
    if (ocg_draw_in_rect(ocg_composer_sched_btn(), x, y)) { if (ocg_composer_ready() || ocg_composer_named_here()) ocg_composer_sched_menu_open(x, y); return 1; }
    if (ocg_draw_in_rect(ocg_composer_send_btn(), x, y))   { ocg_composer_send(); return 1; }
    /* Overlay row clicks (main area only). */
    {
        const oca_model *mm = ocg_ui_model();
        if (mm && x > OCG_RAIL_W + OCG_SIDEBAR_W) {
            for (int k = 0; mm->search_open && k < OCG_SF_AFTER; k++)   /* the filters panel */
                if (ocg_draw_in_rect(ocg_search_sf_r()[k], x, y)) { ocg_search_sf_activate(hwnd, k); return 1; }
            if (mm->search_open && ocg_draw_in_rect(ocg_search_excluded_btn(), x, y)) {
                ocg_search_excluded_open(hwnd);
                return 1;
            }
            if (mm->search_open && ocg_draw_in_rect(ocg_search_srch_more_btn(), x, y)) {
                /* The next page continues from the last hit shown, in the order
                 * the hits are in (the core keeps the cursor). */
                oca_client_search_more(ocg_ui_client());
                return 1;
            }
            /* A different order starts the search again in it: a keyset in one
             * order is no cursor in another. */
            for (int k = 0; mm->search_open && k < 3; k++)
                if (ocg_draw_in_rect(ocg_search_srch_sort_btn()[k], x, y)) {
                    if (ocg_search_sort() != (uint8_t)k) {
                        ocg_search_sort_set((uint8_t)k);
                        char q[128];
                        snprintf(q, sizeof q, "%s", mm->search_query);
                        ocg_search_srch_scroll_set(0);
                        if (q[0]) oca_client_search_in(ocg_ui_client(), q, ocg_search_sort(), mm->search_scope);
                        ocg_ui_invalidate();
                    }
                    return 1;
                }
            /* The query saved as a search channel (SEARCH-CHANNELS.md). */
            for (int k = 0; mm->search_open && mm->search_query[0] && k < 2; k++)
                if (ocg_draw_in_rect(ocg_search_srch_save(k), x, y)) {
                    oca_client_create_search_channel(ocg_ui_client(), "", mm->search_query,
                                                     k ? OCW_SEARCH_SCOPE_PERSONAL : OCW_SEARCH_SCOPE_PUBLIC);
                    ocg_feedback_confirm(k ? "Saved for you: it is in your channels." : "Saved as a channel: it is in your channels.");
                    return 1;
                }
            /* "Search everywhere": the same query, no longer limited. */
            if (mm->search_open && ocg_draw_in_rect(ocg_search_srch_widen(), x, y)) {
                char q[128];
                snprintf(q, sizeof q, "%s", mm->search_query);
                ocg_search_srch_scroll_set(0);
                if (q[0]) oca_client_search_in(ocg_ui_client(), q, ocg_search_sort(), 0);
                ocg_ui_invalidate();
                return 1;
            }
            if (mm->search_open && ocg_search_click(hwnd, x, y)) return 1;   /* its tabs, and the other kinds' rows */
            if (mm->search_open && ocg_search_tab() == OCG_STAB_MESSAGES)
                for (int i = 0; i < ocg_search_n_searchrows(); i++)
                    if ((float)y >= ocg_search_searchrows()[i].top && (float)y < ocg_search_searchrows()[i].bot) {
                        /* Arm the jump BEFORE selecting: ocg_ui_select_channel closes the
                         * overlay and may fire the backfill this jump waits on. */
                        ocg_history_jump_mid_set(ocg_search_searchrows()[i].mid);
                        ocg_history_jump_deadline_set(ocg_ui_now_ms() + 4000);
                        ocg_ui_select_channel(ocg_search_searchrows()[i].cid);   /* also closes the overlay */
                        ocg_history_hist_jump(ocg_ui_sel(), ocg_history_jump_mid());
                        return 1;
                    }
            if (mm->weblist_open)
                for (int i = 0; i < ocg_admin_n_webacts(); i++)
                    if (ocg_draw_in_rect(ocg_admin_webacts()[i].r, x, y)) {
                        uint64_t wid = ocg_admin_webacts()[i].wid;
                        if (ocg_admin_webacts()[i].act == 1) {
                            oca_client_set_webhook_state(ocg_ui_client(), wid, !ocg_admin_webacts()[i].disabled);
                        } else if (ocg_admin_webacts()[i].act == 2) {
                            /* Rotating invalidates the old token immediately, so it is
                             * confirmed like a delete rather than done on one click. */
                            ocg_modal_confirm_open(hwnd, OCG_CONF_WEBHOOK_ROTATE, wid,
                                         "Rotate this token?",
                                         "The current token stops working immediately and "
                                         "cannot be recovered. The new one is shown once.",
                                         "Rotate");
                        } else {
                            ocg_modal_confirm_open(hwnd, OCG_CONF_WEBHOOK_DELETE, wid, "Delete webhook?",
                                         "Anything posting through this token stops working.",
                                         "Delete");
                        }
                        return 1;
                    }
            if (mm->weblist_open)
                for (int i = 0; i < ocg_admin_n_webrows(); i++)
                    if ((float)y >= ocg_admin_webrows()[i].top && (float)y < ocg_admin_webrows()[i].bot) {
                        ocg_modal_confirm_open(hwnd, OCG_CONF_WEBHOOK_DELETE, ocg_admin_webrows()[i].wid,
                                     "Delete webhook?",
                                     "Anything posting through this token stops working.",
                                     "Delete");
                        return 1;
                    }
        }
    }
    if (ocg_draw_in_rect(ocg_sidebar_sb_unread_chip(), x, y)) { ocg_ui_command(hwnd, 85); return 1; }
    if (ocg_checklist_click((float)x, (float)y)) return 1;   /* the setup checklist put away */
    if (ocg_suggest_click((float)x, (float)y)) return 1;     /* the sidebar's suggestions */
    /* Sidebar channel rows. */
    if (x >= OCG_RAIL_W && x <= OCG_RAIL_W + OCG_SIDEBAR_W) {
        for (int i = 0; i < ocg_shortcuts_n_rows(); i++)
            if ((float)y >= ocg_shortcuts_rows()[i].top && (float)y < ocg_shortcuts_rows()[i].bot) {
                if (ocg_shortcuts_rows()[i].header) {
                    oca_sb_set_collapsed(ocg_menu_sb(), ocg_shortcuts_rows()[i].sec,
                                        (uint8_t)!oca_sb_collapsed_of(ocg_menu_sb(), ocg_shortcuts_rows()[i].sec));
                    ocg_sidebar_opts_save();
                } else if (ocg_ui_mod_down(OCG_KEY_ALT)) {
                    /* Alt+click: beside the one open now, in a split (split.h). */
                    ocg_split_open(hwnd, ocg_shortcuts_rows()[i].cid);
                    ocg_composer_layout_composer(hwnd);
                } else if (ocg_ui_mod_down(OCG_KEY_CONTROL) || ocg_ui_mod_down(OCG_KEY_SHIFT)) {
                    /* Several at once: Ctrl in or out, Shift a range. */
                    ocg_sidebar_sel_click(ocg_shortcuts_rows()[i].cid, ocg_ui_mod_down(OCG_KEY_CONTROL), ocg_ui_mod_down(OCG_KEY_SHIFT));
                    ocg_ui_invalidate();
                } else {
                    ocg_sidebar_sel_clear();
                    if (ocg_shortcuts_rows()[i].cid != ocg_ui_sel()) ocg_ui_select_channel(ocg_shortcuts_rows()[i].cid);
                    /* From a pane view (Threads, People, Drafts, New Message)
                     * choosing a conversation must also LEAVE the pane:
                     * selecting a channel the middle column then refuses to
                     * show reads as a dead click — which is how it was
                     * reported. Includes re-choosing the current channel,
                     * which is the "take me back to it" gesture. */
                    if (!ocg_ui_transcript_shell()) { ocg_ui_view_set(OCG_VIEW_HOME); ocg_composer_layout_composer(hwnd); }
                }
                return 1;
            }
        return 1;
    }
    /* Context-pane header: back pops to the member list, close hides the pane. */
    if (ocg_ui_show_members() && ocg_draw_in_rect(ocg_members_rp_back(), x, y))  { ocg_ui_rp_pop(); return 1; }
    if (ocg_ui_show_members() && ocg_draw_in_rect(ocg_members_rp_close(), x, y)) {
        ocg_ui_rp_pop(); ocg_ui_show_members_set(0); ocg_composer_layout_composer(hwnd); return 1;
    }
    /* The pane's group actions and Removes (REQ-309), before the rows they sit
     * on: a click on a row's Remove is not a click to open the profile. */
    {
        const oca_model *pm = ocg_ui_model();
        if (pm && ocg_ui_show_members()) {
            /* The picker first: its list floats over the rows below. */
            if (ocg_composer_chan_pick_click(x, y)) return 1;
            if (ocg_draw_in_rect(ocg_members_mem_addppl(), x, y)) { ocg_members_open(hwnd, ocg_ui_sel(), 1); return 1; }
            if (ocg_draw_in_rect(ocg_members_grp_plus(), x, y)) { ocg_admin_channel_group_pick(hwnd, pm, ocg_ui_sel(), 1); return 1; }
            for (int i = 0; i < ocg_members_n_memgrprows(); i++)
                if (ocg_draw_in_rect(ocg_members_memgrprows()[i].rm, x, y)) {
                    ocg_admin_channel_group_remove_ask(hwnd, pm, ocg_ui_sel(), ocg_members_memgrprows()[i].gid);
                    return 1;
                }
            /* A row's Remove: the hovered row's, or any row's while removing. */
            for (int i = 0; i < ocg_members_n_memrows(); i++) {
                if (!ocg_draw_in_rect(ocg_members_memrows()[i].rm, x, y)) continue;
                uint64_t uid = ocg_members_memrows()[i].uid;
                const oca_group_view *vg = oca_model_group(pm, oca_model_via_group(pm, ocg_ui_sel(), uid));
                if (vg) {
                    char why[200];
                    const char *nm = oca_model_user_name((oca_model *)pm, uid);
                    ocg_admin_via_group_reason(why, sizeof why, nm && nm[0] ? nm : "They", vg->handle);
                    ocg_feedback_failed(why);
                } else {
                    oca_client_channel_kick(ocg_ui_client(), ocg_ui_sel(), uid);
                }
                return 1;
            }
        }
    }
    /* Members-pane rows: click opens the person's profile, which is
     * where "Message" now lives. Jumping straight into a DM made viewing someone
     * impossible, and it is the more destructive of the two actions. */
    for (int i = 0; i < ocg_members_n_memrows(); i++)
        if (ocg_draw_in_rect(ocg_members_memrows()[i].r, x, y)) {
            ocg_members_profile_open(ocg_members_memrows()[i].uid);
            return 1;
        }
    return 0;
}

/* The tick (every TICK_MS): every client is ticked, the model is read, and
 * whatever changed is asked to paint. */
/* Each workspace's settings not stored yet, kept by the platform where the
 * process can be ended before they are sent, under the workspace and the account. */
static void settings_keep(void) {
    for (int i = 0; i < ocg_workspaces_n_wss(); i++) {
        oca_client *c = ocg_workspaces_wss()[i].client;
        const oca_model *m = c ? oca_client_model(c) : NULL;
        if (!m || !m->authed || oca_client_keeps_unsaved(c)) continue;
        char key[300], name[340], *kept = NULL;
        ocg_workspaces_ws_key(ocg_workspaces_wss()[i].ws, key, sizeof key);
        snprintf(name, sizeof name, "settings.%s.%llu", key, (unsigned long long)m->user_id);
        if (!ocg_plat_kept(name, &kept)) return;
        oca_client_keep_unsaved(c, name, kept, ocg_plat_keep);
        free(kept);
    }
}

static int on_tick(ocg_window *hwnd) {
    /* The Sent tab's search is the tab's: once you leave the tab or the pane,
     * it is closed, or the next conversation opened showed its "No matches"
     * (or your sent messages) in place of the conversation. A search you have
     * since started yourself is yours and stays. */
    if (g_sent_q[0] && !(ocg_ui_view() == OCG_VIEW_DRAFTS && ocg_thread_dtab() == OCG_DTAB_SENT)) {
        const oca_model *sm = ocg_ui_model();
        if (sm && sm->search_open && !strcmp(sm->search_query, g_sent_q) && ocg_ui_client())
            oca_client_close_search(ocg_ui_client());
        g_sent_q[0] = '\0';
    }
        {
            /* Every workspace is ticked, not just the one on screen — that is
             * the whole point of multi-workspace. A background workspace drains its
             * events, accrues unread, and can raise a notification. */
            for (int wi = 0; wi < ocg_workspaces_n_wss(); wi++)
                if (ocg_workspaces_wss()[wi].client && ocg_workspaces_wss()[wi].client != ocg_ui_client())
                    oca_client_tick(ocg_workspaces_wss()[wi].client);
            /* And the sign-in attempt, which is not in a slot yet. */
            if (ocg_workspaces_si_client()) oca_client_tick(ocg_workspaces_si_client());
            ocg_workspaces_found_tick(hwnd);
            ocg_workspaces_wsp_tick(hwnd);
            /* The toolbar tooltip's dwell: nothing repaints while the pointer
             * rests, so the tick fires the one paint that reveals it. */
            if (ocg_composer_fmt_hover() >= 0 && !g_fmt_tip_shown &&
                ocg_ui_now_ms() - ocg_composer_fmt_hover_since() >= OCG_FMT_TIP_MS) {
                g_fmt_tip_shown = 1;
                ocg_ui_invalidate();
            }
            if (ocg_composer_act_hover() >= 0 && !g_act_tip_shown &&
                ocg_ui_now_ms() - ocg_composer_act_hover_since() >= OCG_FMT_TIP_MS) {
                g_act_tip_shown = 1;
                ocg_ui_invalidate();
            }
            if (g_chtip && !g_chtip_shown && ocg_ui_now_ms() - g_chtip_since >= OCG_FMT_TIP_MS) {
                g_chtip_shown = 1;
                ocg_ui_invalidate();
            }
            /* Poll the attempt's outcome HERE, not only in the client-gated
             * block below: signing in from the signed-out state has no client,
             * and gating the poll on one left that sign-in on "Signing in…"
             * forever — success and failure both unread. */
            if (!ocg_ui_client() && ocg_ui_view() == OCG_VIEW_SIGNIN && ocg_workspaces_si_connecting()) ocg_workspaces_signin_poll(hwnd);
            /* The window is created hidden when connecting, so the settings can
             * place it where it was left. Shown here if they never arrive --
             * OUTSIDE the client gate below, because the case that needs it
             * most is the one where there is no client: a workspace that did not
             * resolve left the window hidden for ever. */
            if (!g_geom_applied && g_geom_deadline && ocg_ui_now_ms() > g_geom_deadline) {
                g_geom_applied = 1;
                ocg_field_show_and_focus(hwnd);
            }
            /* Signing out of the last workspace leaves no client, so the tick
             * below — which owns the badge — never runs again, and an overlay
             * advertising unread mail in a session that no longer exists would
             * sit over the sign-in view for good. Cleared from here instead. */
            if (!ocg_ui_client() && ocg_notify_badge_shown() != 0) ocg_notify_taskbar_badge_apply(hwnd, 0);
        }
        if (ocg_ui_client()) {
            oca_client_tick(ocg_ui_client());
            settings_keep();
            ocg_appviews_tick(hwnd);                 /* an external select's options, come */
            ocg_messagemenu_downloads_tick(ocg_ui_model());
            /* The conversation on screen, scrolled to its end, in the window
             * the user is looking at, is read: what the badge counted has been
             * seen. Opening a channel marks it read before its history has
             * arrived (nothing is loaded yet), so without this the history then
             * counted itself unread under the reader's eyes, and the row went
             * bold with a number while they were in it. */
            if (ocg_msgtext_unread_hold() && ocg_msgtext_unread_hold() != ocg_ui_sel()) ocg_msgtext_unread_hold_set(0);   /* left it */
            if (ocg_dispatch_win_front(hwnd)) ocg_dispatch_read_tick();   /* what has been on screen, read */
            if (ocg_ui_sel() && ocg_ui_transcript_shell() && ocg_history_scroll() == 0 && !ocg_composer_edit_msg() && !ocg_draw_preview() &&
                ocg_msgtext_unread_hold() != ocg_ui_sel() && !ocg_dispatch_read_holding(ocg_ui_sel()) && ocg_dispatch_win_front(hwnd)) {
                const oca_model *vm = ocg_ui_model();
                const oca_channel *vc = vm && vm->authed ? oca_model_channel((oca_model *)vm, ocg_ui_sel()) : NULL;
                if (vc && vc->unread > 0)   /* the server's count too, when it comes after what it counts was read */
                    oca_client_mark_read(ocg_ui_client(), ocg_ui_sel());
            }
            ocg_composer_ftray_tick(hwnd);        /* uploads in the composer's tray */
            ocg_members_created_tick(hwnd);       /* a channel just made: opened, adding people */
            ocg_members_dm_exists_tick(ocg_ui_model());
            ocg_admin_members_tick();             /* a bulk change's next member */
            ocg_toasts_nt_tick();               /* the notification window expires on this tick too */
            ocg_calls_call_tick(hwnd);         /* a start waiting on a member list */
            if (oca_focus_expired(ocg_ui_focus(), ocg_ui_wall_ms())) ocg_ui_command(hwnd, OCG_CMD_FOCUS_END);   /* focus's time up */
            {   /* Away when idle, and back on the next input (oca_idle_presence). */
                const oca_model *im = ocg_ui_model();
                if (im && im->authed) {
                    int act = oca_idle_presence(ocg_plat_idle_ms(), ocg_prefs_away_idle_min(),
                                                ocg_ui_away_manual(), ocg_ui_away_auto());
                    if (act == OCA_IDLE_AWAY) { oca_client_set_presence(ocg_ui_client(), OCW_PRESENCE_AWAY); ocg_ui_away_auto_set(1); }
                    else if (act == OCA_IDLE_ONLINE) { oca_client_set_presence(ocg_ui_client(), OCW_PRESENCE_ONLINE); ocg_ui_away_auto_set(0); }
                }
            }
            ocg_composer_bc_tick();               /* and a broadcast send (REQ-221) */
            ocg_about_whatsnew_tick();         /* What's new: the release notes, once they are in */
            ocg_calls_pdm_tick(hwnd);          /* private DMs: invitations, arrivals, endings */
            ocg_tidy_tick(hwnd);               /* channels not visited in a while: offered once */
            /* The call view's duration, levels and speaking rings move without
             * any event to repaint on. */
            if (ocg_ui_view() == OCG_VIEW_CALL || ocg_ui_call_here(ocg_ui_model())) ocg_ui_invalidate();
            /* A URL this process was launched for, followed once there is
             * something to follow it into: selecting a channel before the model
             * knows any is a no-op that looks like the link failing. */
            const oca_model *pm = ocg_ui_model();
            /* Keep the workspace's audience beside its book entry, so an email
             * link naming it finds it later even while it is not the one open. */
            if (pm && pm->authed && ocg_composer_ws_active() >= 0) {
                ocg_wslot *ws = &ocg_workspaces_wss()[ocg_composer_ws_active()];
                const char *aud = oca_model_workspace_audience(pm);
                if (strcmp(ws->aud, aud) != 0) {
                    const char *sp = ocg_ui_store_path();
                    oca_store *st = sp ? oca_store_open(sp) : NULL;
                    if (st) {
                        oca_store_set_secret(st, ocg_workspaces_secret());
                        oca_store_workspace_note_audience(st, ws->ws, aud);
                        oca_store_close(st);
                    }
                    snprintf(ws->aud, sizeof ws->aud, "%s", aud);
                }
            }
            if (ocg_dispatch_pending_url()[0] && pm && pm->authed && pm->n_channels) {
                char u[512]; snprintf(u, sizeof u, "%s", ocg_dispatch_pending_url());
                ocg_dispatch_pending_url()[0] = '\0';
                ocg_ui_permalink_follow(hwnd, u);
            }
            ocg_files_view_sync();
            /* One owner, enforced: the pane can be left by 40 different lines
             * that only set view. Whichever it was, the editor comes back to
             * the conversation here rather than carrying an unaddressed message
             * into a composer that would send it somewhere else. */
            if (ocg_composer_ed_is_newmsg() && ocg_ui_view() != OCG_VIEW_NEWMSG) {
                ocg_composer_nm_editor_release();
                ocg_composer_layout_composer(hwnd);
                ocg_ui_invalidate();
            } else if (!ocg_composer_ed_is_newmsg() && ocg_ui_view() == OCG_VIEW_NEWMSG) {
                /* And the way IN: arriving by a route that only sets the view
                 * left the pane holding the previous conversation's draft, with
                 * the keys wherever they happened to be -- so the first thing
                 * typed went into someone else's message. */
                ocg_composer_nm_editor_take();
                ocg_composer_nm_to_focus_set(1);
                ocg_composer_tgt_clear();
                ocg_composer_newmsg_restore();
                ocg_composer_layout_composer(hwnd);
                ocg_ui_invalidate();
            }
            /* The debounced draft write. On this tick rather than a
             * timer of its own: there is already one heartbeat driving the
             * client, and a second would be a second thing to start, stop and
             * forget on every path that opens or closes a window. */
            if (ocg_composer_draft_dirty() && ocg_ui_view() == OCG_VIEW_NEWMSG &&
                ocg_ui_now_ms() - ocg_composer_draft_touch_ms() >= DRAFT_DEBOUNCE_MS) {
                ocg_composer_newmsg_flush();
                ocg_composer_draft_dirty_set(0);
                ocg_ui_invalidate();   /* the header says "Saved" */
            }
            /* Not while previewing, which sends nothing: it is still dirty after. */
            if (ocg_composer_draft_dirty() && ocg_ui_sel() && !ocg_composer_edit_msg() && ocg_ui_view() != OCG_VIEW_NEWMSG && !ocg_draw_preview() &&
                ocg_ui_now_ms() - ocg_composer_draft_touch_ms() >= DRAFT_DEBOUNCE_MS) {
                ocg_composer_draft_flush(ocg_ui_sel());
                ocg_ui_invalidate();   /* the marker is model-drawn */
            }
            /* A draft written on ANOTHER device lands in the model; show it here
             * only if this ocg_field is empty and has not been touched since it was
             * opened (ARCH-101). Never over live typing: being briefly out of
             * date is a smaller harm than deleting a sentence somebody is in the
             * middle of. Polled on the tick rather than hooked to the event
             * because the condition is about the FIELD, not about the arrival. */
            /* NOT in the New Message pane (REQ-229): the ocg_field there belongs to
             * a message with no conversation yet, and this rule would keep
             * refilling it with the SELECTED CHANNEL's draft — which is why
             * clearing that pane appeared to do nothing at all. */
            /* ...and not while the ocg_field has FOCUS. Clicking into an empty
             * composer is claiming it: filling it underneath you a moment later
             * puts the restored text and what you then type into each other,
             * which is exactly what it did — "thitthis goes out laterhis goes
             * out later". If you are in the box, it is yours. */
            if (ocg_ui_sel() && ocg_ui_view() != OCG_VIEW_NEWMSG && !ocg_field_ed_focus() &&
                !ocg_composer_edit_msg() && !ocg_composer_draft_dirty() && ocg_composer_ed_len() == 0 && !ocg_composer_ed_comp_len()) {
                const oca_model *dm = ocg_ui_model();
                const char *rd = dm ? oca_model_draft(dm, ocg_ui_sel(), 0) : NULL;
                if (rd && rd[0]) ocg_composer_draft_restore(ocg_ui_sel());
            }
            const oca_model *m = oca_client_model(ocg_ui_client());
            /* A sign-in failure belongs in the card, not a toast — suppress the
             * toast channel while the sign-in view owns the window. */
            if (ocg_ui_view() == OCG_VIEW_SIGNIN) {
                if (ocg_workspaces_si_connecting()) ocg_workspaces_signin_poll(hwnd);
                /* A sign-in that finished put its client in front: what follows is its. */
                m = oca_client_model(ocg_ui_client());
            }
            else ocg_toasts_toast_tick(m);
            {   /* The workspace on screen met a certificate to judge (ARCH-10). */
                static oca_client *cert_for;
                static uint32_t cert_seen;
                if (cert_for != ocg_ui_client()) { cert_for = ocg_ui_client(); cert_seen = 0; }
                ocg_workspaces_cert_tick(hwnd, ocg_ui_client(), ocg_workspaces_cur_ws(), &cert_seen);
            }
            ocg_workspaces_moved_tick(m);
            ocg_workspaces_remember_tick(m);
            if (m) ocg_admin_groups_roster_tick(m);
            ocg_workspaces_osn_withdraw_read();
            /* The muted list changed (MUTED_USERS): repaint, so their messages fold
             * or open, and ask the daemon for the channel list again, whose unread
             * counts are its to redo. The first list, at sign-in, asks nothing. */
            {
                static uint32_t seen_muted;
                static oca_client *muted_for;
                if (muted_for != ocg_ui_client()) { muted_for = ocg_ui_client(); seen_muted = m ? m->muted_seq : 0; }
                if (m && m->muted_seq != seen_muted) {
                    if (seen_muted && ocg_ui_client()) oca_client_list_channels(ocg_ui_client());
                    seen_muted = m->muted_seq;
                    ocg_ui_invalidate();
                }
            }
            /* The daemon's alerts (REQ-263): repaint on any change, and fetch the
             * list again when the counts move while it is on screen. */
            {
                static uint32_t seen_seq, seen_u = UINT32_MAX, seen_c = UINT32_MAX;
                if (m && m->srvalerts_seq != seen_seq) { seen_seq = m->srvalerts_seq; ocg_ui_invalidate(); }
                if (m && (m->srvalerts_unacked != seen_u || m->srvalerts_current != seen_c)) {
                    seen_u = m->srvalerts_unacked; seen_c = m->srvalerts_current;
                    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_ALERTS && ocg_ui_client()) oca_client_srvalerts_list(ocg_ui_client());
                }
            }
            /* You named somebody who is not in this channel (REQ-287). Driven off
             * `seq` rather than a changed name: mention the same absent colleague
             * in two messages and the second must not be swallowed as a repeat of
             * the first — the same rule `error_seq` exists for. */
            if (m && m->unresolved.seq != g_unresolved_seen) {
                g_unresolved_seen = m->unresolved.seq;
                g_unresolved_total_seen = m->unresolved.total_seq;
                ocg_messagemenu_unresolved_notice(hwnd, m, 0);
            } else if (m && m->unresolved.total_seq != g_unresolved_total_seen) {
                g_unresolved_total_seen = m->unresolved.total_seq;
                ocg_messagemenu_unresolved_notice(hwnd, m, 1);
            }
            /* A DM we asked for has arrived — select it. Picking someone should
             * land you IN the conversation, not back at the list with a new row
             * somewhere in the sidebar. */
            /* ...unless a New Message is waiting to be SENT into it (REQ-229).
             * This block clears the pending set, so it consumed the arrival and
             * the message never went. */
            ocg_composer_newmsg_email_tick(m);
            if (ocg_composer_n_group_pending() && !ocg_composer_nm_pending()) {
                const oca_channel *ng = ocg_dms_group_dm_with(m, ocg_composer_group_pending(), ocg_composer_n_group_pending());
                if (ng) {
                    ocg_composer_n_group_pending_set(0);
                    ocg_ui_view_set(OCG_VIEW_HOME);
                    ocg_ui_select_channel(ng->channel_id);
                    ocg_composer_layout_composer(hwnd);
                }
            }
            if (ocg_dms_dm_pending()) {
                const oca_channel *nd = ocg_dms_dm_with(m, ocg_dms_dm_pending());
                if (nd) { ocg_dms_dm_pending_set(0); ocg_ui_select_channel(nd->channel_id);
                          ocg_ui_invalidate(); }
            }
            /* A New Message addressed to people had to wait for the DM to be
             * created (REQ-229). It exists now, so the message goes. */
            /* A HELD MESSAGE HAS A DEADLINE. It waits for a conversation the
             * daemon has to create, and if that never arrives -- refused, offline,
             * a user who has been removed -- the old code waited forever with the
             * composer already emptied, which looks exactly like a message that
             * was sent. The text comes back into the pane instead, with the
             * reason, so it can be sent again. */
            if (ocg_composer_nm_pending() && ocg_ui_now_ms() - ocg_composer_nm_pending_at() > 15000) {
                char *back = ocg_composer_nm_pending();
                ocg_composer_nm_pending_set(NULL);
                ocg_composer_nm_wait_uid_set(0); ocg_composer_n_group_pending_set(0);
                ocg_composer_open_new_message(hwnd);
                ocg_composer_ftray_nm_back(0, 0);
                ocg_composer_ed_set_md(back);
                free(back);
                ocg_composer_ed_changed(hwnd);
                ocg_feedback_failed("That conversation could not be opened. Your message is back here.");
                ocg_ui_invalidate();
            }
            if (ocg_composer_nm_pending()) {
                const oca_channel *nc = NULL;
                if (ocg_composer_nm_wait_uid()) nc = ocg_dms_dm_with(m, ocg_composer_nm_wait_uid());
                else if (ocg_composer_n_group_pending()) nc = ocg_dms_group_dm_with(m, ocg_composer_group_pending(), ocg_composer_n_group_pending());
                if (nc) {
                    uint64_t ncid = nc->channel_id, when = ocg_composer_nm_pending_when();
                    char *text = ocg_composer_nm_pending();
                    ocg_composer_nm_pending_set(NULL);
                    ocg_composer_nm_pending_when_set(0);
                    ocg_composer_nm_wait_uid_set(0); ocg_composer_n_group_pending_set(0);
                    ocg_composer_ftray_nm_opened(ncid);
                    /* Follow the message into its conversation only if the user
                     * is still where they pressed send. Doing it unconditionally
                     * yanked them out of whatever they had started reading in the
                     * second the daemon took to answer. */
                    if (!when && (ocg_ui_view() == OCG_VIEW_NEWMSG || ocg_ui_view() == OCG_VIEW_HOME)) {
                        ocg_ui_view_set(OCG_VIEW_HOME);
                        ocg_ui_select_channel(ncid);
                        ocg_composer_layout_composer(hwnd);
                    }
                    /* Checked now that the conversation is there to be checked,
                     * against its own member list, as a send into one that
                     * already existed is (ocg_composer_bc_gate, REQ-221). Held, it goes from
                     * ocg_composer_bc_resume, or comes back to a box (bc_opened_back). */
                    if (ocg_composer_bc_gate(OCG_BCS_OPENED, ncid, when, text)) ocg_composer_newmsg_deliver(ncid, text, when);
                    free(text);
                    ocg_ui_invalidate();
                }
            }
            /* Persist a settled move. Every move and resize event marks the
             * geometry dirty, mid-drag included, and nothing covers being
             * killed — a debounce means the placement survives without
             * waiting for a clean exit. */
            if (g_geom_dirty_at && g_geom_applied &&
                ocg_ui_now_ms() - g_geom_dirty_at > 1200) {
                g_geom_dirty_at = 0;
                ocg_prefs_save();
            }

            /* OS notifications. Raised for messages that arrive while
             * the window is not in front; whether one is warranted is the
             * shared evaluator's call (oct_notify_decide). The first pass after
             * connecting only records the marks: the backfill is not "new
             * mail".
             *
             * The loop runs regardless of the toast preference: it advances
             * the per-channel seen marks and feeds TWO signals that gate
             * themselves — the toast (Off/Count/Preview) and the taskbar
             * flash (Never/When idle/Always). It used to sit behind the toast
             * preference whole, which froze the marks while toasts were Off
             * and replayed the accrued delta as a burst the moment they came
             * back on. */
            {
                /* "Can the user see this right now?", which is what every use
                 * of `fg` below actually means -- the toast is skipped for a
                 * message you are looking at, and the flash for a window you are
                 * already in.
                 *
                 * GetForegroundWindow alone does not answer it. A HIDDEN window
                 * can still be the foreground window: SW_HIDE does not hand the
                 * foreground to anyone else, so after closing to the tray this
                 * read stayed true and every toast was suppressed as "you are
                 * reading it" while the window was not even on screen. Minimising
                 * activates another window, which is why that path looked fine
                 * and this one did not. */
                int fg = ocg_dispatch_win_front(hwnd);
                /* Every workspace, not just the visible one — a background
                 * workspace's mail is exactly what you cannot otherwise see. */
                for (int wi = 0; wi < (ocg_workspaces_n_wss() > 0 ? ocg_workspaces_n_wss() : 1); wi++) {
                  oca_client *wc = (ocg_workspaces_n_wss() > 0) ? ocg_workspaces_wss()[wi].client : ocg_ui_client();
                  const oca_model *wm = (ocg_workspaces_n_wss() > 0)
                      ? (ocg_workspaces_wss()[wi].client ? oca_client_model(ocg_workspaces_wss()[wi].client) : NULL) : m;
                  if (!wm || !wm->authed) continue;
                  int is_active = (ocg_workspaces_n_wss() == 0) || (wi == ocg_composer_ws_active());
                  /* THIS workspace's schedule and pause, not the visible
                   * one's: each account keeps its own quiet hours, exactly as
                   * the daemon evaluates each recipient's own (REQ-136,
                   * REQ-278). The pause's end is compared to NOW rather than
                   * read as a flag, because its passing is nobody's event:
                   * the daemon checks the instant at decision time and never
                   * announces expiry, so a bare "is set" test would keep
                   * silencing toasts after a lapsed pause until the next
                   * reconnect. The rail's dot may lag; the gate must not. */
                  int ws_quiet  = ocg_ui_dnd_active(wm);
                  int ws_paused = wm->snooze_until_ms != 0 &&
                                  wm->snooze_until_ms > (uint64_t)ocg_ui_app_time() * 1000ull;
                  for (size_t ci = 0; ci < wm->n_channels; ci++) {
                    const oca_channel *c = &wm->channels[ci];
                    int slot = -1;
                    for (int k = 0; k < ocg_workspaces_n_notify_hw(); k++)
                        if (g_notify_hw[k].slot == wi && g_notify_hw[k].cid == c->channel_id) { slot = k; break; }
                    if (slot < 0) {
                        if (ocg_workspaces_n_notify_hw() >= 128) continue;
                        slot = ocg_workspaces_n_notify_hw(); ocg_workspaces_n_notify_hw_set(slot + 1);
                        g_notify_hw[slot].slot = wi;
                        g_notify_hw[slot].cid = c->channel_id;
                        g_notify_hw[slot].seen = c->high_water;
                        g_notify_hw[slot].listed_at = c->last_message_at;
                        continue;                      /* first sighting: record only */
                    }
                    uint64_t prev = g_notify_hw[slot].seen;
                    g_notify_hw[slot].seen = c->high_water;
                    if (!g_notify_primed || c->high_water <= prev) continue;
                    /* What the list had counted, loaded late, was there before. */
                    prev = oca_model_notify_mark(c, prev, g_notify_hw[slot].listed_at);
                    if (c->high_water <= prev) continue;

                    /* ANNOUNCE FIRST, and deliberately BEFORE the "you are
                     * reading it" test below (ARCH-99). That test is right for a
                     * toast — a message you can see does not need one — and
                     * exactly wrong here: a screen-reader user sitting in the
                     * channel cannot see it either, and the arrival is precisely
                     * what they need told. Skipping it would make the client
                     * silent in the one conversation being used.
                     *
                     * Muted conversations still say nothing: mute means "do not
                     * interrupt me about this", which is a statement about
                     * attention, not about eyesight. */
                    /* And not at all when the person has turned arrivals off
                     * (Preferences > Accessibility, "Announce new messages"). */
                    if (ocg_prefs_pref_notify() != OCG_NOTIFY_OFF && ocg_prefs_pref_announce_new() &&
                        is_active && !c->muted && ocg_a11y_available()) {
                        const oca_msg *lm = c->n_msgs ? &c->msgs[c->n_msgs - 1] : NULL;
                        /* Not your own — you just sent it, and being read your
                         * own words back is noise, not information. The toast
                         * path draws the same conclusion further down. */
                        if (lm && !lm->deleted && lm->author_id != wm->user_id) {
                            const char *who = lm->author_name[0] ? lm->author_name
                                            : oca_model_user_name(wm, lm->author_id);
                            char say[OCG_ACC_NAME_MAX], said[OCG_ACC_NAME_MAX];
                            oca_model_msg_preview(wm, lm, said, sizeof said);   /* REQ-058 */
                            snprintf(say, sizeof say, "%s in %s: %s",
                                     who ? who : "someone",
                                     c->name ? c->name : "a conversation", said);
                            ocg_a11y_announce(say);
                        }
                    }

                    if (fg && is_active && c->channel_id == ocg_ui_sel()) continue;   /* you are reading it */
                    /* Whether this notifies is the shared evaluator's answer
                     * (oct_notify_decide), under the same precedence the push
                     * path applies (ARCH-89, ARCH-103): mute wins, a priority
                     * person pierces the level, the schedule and the pause,
                     * and MENTIONS counts a keyword hit as it counts an
                     * @-mention (REQ-135). This loop only computes the inputs,
                     * with the scanners the daemon resolves with (REQ-221), so
                     * toast and push agree on what a mention and a keyword hit
                     * are by construction. */
                    /* Whether any of this interrupts you is the shared
                     * rule's answer, asked through the shared scan
                     * (oca_model_notify_scan -> oct_notify_decide), which is the
                     * same function the daemon's push query asks (ARCH-89,
                     * ARCH-103): mute wins, a priority person pierces the
                     * level, the schedule and the pause, and MENTIONS counts a
                     * keyword hit as it counts an @-mention (REQ-135).
                     *
                     * It scans EVERY message this tick brought, not just the
                     * newest in the channel. This loop runs on the tick, so a
                     * batch landing between two ticks arrives together:
                     * sampling only the last row meant a mention went silent
                     * whenever an ordinary message happened to follow it, and
                     * the toast named whoever spoke last rather than whoever
                     * needed you. Deleted messages are skipped there too — the
                     * announce path above already skipped them, this one did
                     * not, so a message deleted before the tick still raised a
                     * toast with an empty body. */
                    int mentioned = 0, kw_hit = 0, vip = 0;
                    const oca_msg *last = oca_model_notify_scan(wm, c, prev,
                                                              ws_quiet, ws_paused,
                                                              &mentioned, &kw_hit, &vip);
                    if (!last) continue;
                    if (ocg_prefs_pref_notify() != OCG_NOTIFY_OFF) {
                        char label[96], title[160], body[256];
                        ocg_ui_channel_label(wm, c, label, sizeof label);
                        /* Name the workspace when it is not the one on screen,
                         * or "#general" alone is ambiguous across several. */
                        /* WHO said it, WHAT they said, and WHERE — in that
                         * order, which is the documented shape for a chat
                         * notification and not the shape a sidebar row wants.
                         * ocg_ui_channel_label writes "@ alice", right in a list of
                         * conversations and a typo in a toast.
                         *
                         * The person leads because that is what you recognise
                         * first; the channel is attribution, which the shell
                         * renders smaller and below, because it only matters
                         * when the name and the message leave it ambiguous. A
                         * direct message has no source at all — the person IS
                         * the conversation, and naming them twice tells you
                         * one thing in two places. */
                        int one_to_one = (c->kind == OCW_CHANNEL_KIND_DM && c->n_peers <= 2);
                        const char *who = (last && last->author_name[0])
                                        ? last->author_name
                                        : (last ? oca_model_user_name(wm, last->author_id) : NULL);
                        char source[128] = "";
                        if (!one_to_one) snprintf(source, sizeof source, "%s", label);
                        /* Several workspaces: say which, or "#general" is
                         * ambiguous across them. */
                        if (!is_active) {
                            char wsn[96];
                            snprintf(wsn, sizeof wsn, "%s", oca_model_workspace_name(wm));
                            if (source[0]) {
                                char both[128];
                                snprintf(both, sizeof both, "%s: %s", wsn, source);
                                snprintf(source, sizeof source, "%s", both);
                            } else snprintf(source, sizeof source, "%s", wsn);
                        }
                        snprintf(title, sizeof title, "%s",
                                 (who && who[0]) ? who : (one_to_one ? "Direct message" : label));
                        char lprev[160] = "";
                        if (last) oca_model_msg_preview(wm, last, lprev, sizeof lprev);
                        if (ocg_prefs_pref_notify() == OCG_NOTIFY_FULL && lprev[0])
                            snprintf(body, sizeof body, "%s", lprev);
                        else
                            snprintf(body, sizeof body, "%d new message%s",
                                     c->unread, c->unread == 1 ? "" : "s");
                        ocg_notify_deliver(title, body, source, (uint64_t)wi, c->channel_id,
                                       ocg_notify_sound_choice_for(mentioned || kw_hit || vip,
                                                        c->kind == OCW_CHANNEL_KIND_DM));
                    }
                    /* The flash is for a message that names you — a mention, a
                     * keyword hit, a priority person, or a DM, which is
                     * addressed to you by existing — never for every message a
                     * level happens to let through: a taskbar that flashes for
                     * everything is one you train yourself to ignore. Not while
                     * the window is foreground; you are already looking. */
                    if (!fg && (mentioned || kw_hit || vip ||
                                c->kind == OCW_CHANNEL_KIND_DM))
                        ocg_notify_taskbar_flash(hwnd);
                  }

                  /* Thread replies (REQ-061). A separate pass because a reply is
                   * deliberately not in the main scroll (REQ-060): it never
                   * moves a channel's high-water mark, so the loop above cannot
                   * see one however carefully it looks. The model queued the
                   * ones the daemon said are mine (ARCH-104); the verdict is
                   * still oct_notify_decide's, asked inside the take.
                   *
                   * Drained even before priming, and even with toasts off, so
                   * the queue cannot accrue a backlog and replay it as a burst —
                   * the same reason the loop above advances its marks
                   * unconditionally. */
                  {
                    oca_thread_notice tn[OCA_MAX_THREAD_NOTICES];
                    size_t ntn = oca_client_thread_notify_take(wc, ws_quiet, ws_paused,
                                                              tn, OCA_MAX_THREAD_NOTICES);
                    if (!g_notify_primed) ntn = 0;   /* the first pass is not new mail */
                    for (size_t ti = 0; ti < ntn; ti++) {
                        const oca_thread_notice *n = &tn[ti];
                        const oca_channel *c = NULL;
                        for (size_t ci = 0; ci < wm->n_channels; ci++)
                            if (wm->channels[ci].channel_id == n->channel_id) { c = &wm->channels[ci]; break; }
                        if (!c) continue;
                        /* "You are looking at it" is the OPEN THREAD here, not
                         * merely the channel: a reply lands in a pane the
                         * channel's scroll does not show, so being in the
                         * channel is not having seen it. */
                        int reading = fg && is_active && wm->thread_open &&
                                      wm->thread_parent == n->parent_id;
                        if (reading) continue;
                        if (ocg_prefs_pref_notify() != OCG_NOTIFY_OFF) {
                            char label[96], title[160], body[256], source[128];
                            ocg_ui_channel_label(wm, c, label, sizeof label);
                            const char *who = oca_model_user_name(wm, n->author_id);
                            /* The thread is the point — a reply in one reads as
                             * a different place from the channel it lives in,
                             * and a source that said only "#general" would send
                             * you looking down a scroll it is not in. */
                            snprintf(source, sizeof source, "%s: thread", label);
                            if (!is_active) {
                                char both[128];
                                snprintf(both, sizeof both, "%s: %s",
                                         oca_model_workspace_name(wm), source);
                                snprintf(source, sizeof source, "%s", both);
                            }
                            snprintf(title, sizeof title, "%s", (who && who[0]) ? who : label);
                            if (ocg_prefs_pref_notify() == OCG_NOTIFY_FULL && n->body[0])
                                /* A reply that is an action reads "<name>
                                 * <text>" (REQ-058). */
                                oca_model_line(wm, n->author_id, NULL, n->action, n->body, body, sizeof body);
                            else
                                snprintf(body, sizeof body, "New reply");
                            ocg_notify_deliver(title, body, source, (uint64_t)wi, c->channel_id,
                                           ocg_notify_sound_choice_for(n->mentioned || n->keyword_hit ||
                                                            oca_model_is_priority(wm, n->author_id),
                                                            c->kind == OCW_CHANNEL_KIND_DM));
                        }
                        /* Flashed unconditionally, unlike a channel message: a
                         * reply reaching here already means a thread of YOURS,
                         * which is the same "this is addressed to me" the
                         * channel gate spells out as mention-or-DM. */
                        if (!fg) ocg_notify_taskbar_flash(hwnd);
                    }
                  }

                  /* Call invitations (REQ-302): a toast with Join and Decline,
                   * as a mention would notify -- the verdict oct_notify_decide's,
                   * asked inside the take. Drained before priming too, for the
                   * reason the replies above are. */
                  {
                    oca_call_notice cn[OCA_MAX_CALL_NOTICES];
                    size_t ncn = oca_client_call_notify_take(wc, ws_quiet, ws_paused, cn, OCA_MAX_CALL_NOTICES);
                    if (!g_notify_primed) ncn = 0;
                    for (size_t ci = 0; ci < ncn && ocg_prefs_pref_notify() != OCG_NOTIFY_OFF; ci++) {
                        char label[96], title[160], body[200], source[128] = "";
                        ocg_calls_call_conv_label(wm, cn[ci].channel_id, label, sizeof label);
                        const char *who = oca_model_user_name(wm, cn[ci].starter);
                        snprintf(title, sizeof title, "%s", (who && who[0]) ? who : "A call");
                        snprintf(body, sizeof body, "is calling in %s", label);
                        if (!is_active) snprintf(source, sizeof source, "%s", oca_model_workspace_name(wm));
                        ocg_calls_notify_call(title, body, source[0] ? source : NULL, (uint64_t)wi, cn[ci].channel_id);
                        if (!fg) ocg_notify_taskbar_flash(hwnd);
                    }
                  }
                }
                g_notify_primed = 1;
            }
            /* Summaries made while their asker was not watching (REQ-310): a
             * toast each, in the app -- View opens it, or for one not made,
             * Try again asks for its span anew. Told at sign-in too: that is
             * how someone who closed the app hears of it. */
            if (ocg_ui_client()) {
                oca_model *sm = (oca_model *)ocg_ui_model();
                oca_summary_notice sn;
                while (sm && oca_model_summary_notice_take(sm, &sn)) {
                    unsigned slot = g_sum_toast_next++ % 8;
                    ocg_dispatch_sum_toasts()[slot] = sn;
                    char where[96], title[200];
                    ocg_summary_conv_where(sm, sn.channel_id, where, sizeof where);
                    oca_summary_notice_title(sn.status, sn.scope, sn.start_ms, sn.end_ms, where, title, sizeof title);
                    ocp_fb_show(ocg_feedback_fb(), sn.status == OCW_SUM_OK ? OCP_FB_NOTICE : OCP_FB_FAILED, title,
                               sn.status == OCW_SUM_OK ? "View" : "Try again", OCG_FBA_SUMMARY + (int)slot, ocg_feedback_now());
                }
            }
            /* The overlay badge, deliberately OUTSIDE the toast preference:
             * turning toasts off says "do not interrupt me", not "tell me
             * nothing" — and the badge is the channel that still works when
             * the OS suppresses the balloons. Recomputed every tick, applied
             * only on change. */
            {
                int total = 0, any_unread = 0;
                for (int wi = 0; wi < (ocg_workspaces_n_wss() > 0 ? ocg_workspaces_n_wss() : 1); wi++) {
                    const oca_model *wm = (ocg_workspaces_n_wss() > 0)
                        ? (ocg_workspaces_wss()[wi].client ? oca_client_model(ocg_workspaces_wss()[wi].client) : NULL) : m;
                    if (!wm || !wm->authed) continue;
                    /* The same rule the rail badge uses (ocg_workspaces_ws_unread_of): mute
                     * excluded, thread replies included. They were two sums
                     * and disagreed. */
                    total += ocg_workspaces_ws_unread_of(wm);
                    any_unread |= ocg_workspaces_ws_any_unread(wm);
                }
                if (total > 10) total = 10;         /* rendered as "9+" */
                if (!total && any_unread) total = -1;   /* a dot: unread, none of it about you */
                if (total != ocg_notify_badge_shown()) ocg_notify_taskbar_badge_apply(hwnd, total);
            }
            /* A token minted: shown once, in Admin > Agents. */
            if (m->agent_token[0]) { ocg_admin_agents_take_token(); ocg_ui_invalidate(); }
            /* Something asked for waits for the server's memory: said once each time. */
            {
                static uint32_t heavy_seen;
                if (m->heavy_queued_seq != heavy_seen) {
                    heavy_seen = m->heavy_queued_seq;
                    ocp_fb_show(ocg_feedback_fb(), OCP_FB_NOTICE, m->heavy_queued_kind == OCW_HEAVY_KIND_EXPORT
                                ? "The server is busy: the compatible copy will be made when there is room."
                                : "The server is busy: reading aloud will start when there is room.",
                                NULL, 0, ocg_feedback_now());
                    ocg_ui_invalidate();
                }
            }
            /* A webhook's secret: shown once, in Admin > Webhooks. */
            if (m->outwh_secret[0]) { ocg_admin_webhooks_take_secret(); ocg_ui_invalidate(); }
            if (m->app_secrets_install || m->app_refusal[0]) ocg_apps_tick();
            ocg_lightbox_watch();
            /* An inline image arrived: decode and cache it. */
            {
                uint64_t fid = 0; size_t flen = 0;
                uint8_t frung = 0;
                uint8_t *fd;
                while ((fd = oca_model_take_image((oca_model *)m, &fid, &flen, &frung)) != NULL) {
                if (!frung && ocg_composer_vm_take_bytes(fid, fd, flen)) {
                    ocg_ui_invalidate();   /* a video, now owned by the cache */
                } else if (!frung && fid == ocg_msgtext_snip_pending()) {
                    ocg_msgtext_snip_store(fid, fd, flen);   /* a snippet's text (REQ-226) */
                    ocg_msgtext_snip_pending_set(0);
                    ocg_ui_invalidate();
                } else {
                    /* An image at the rung it was asked for (ARCH-137), or an
                     * original: cached under the key it was asked by. */
                    uint64_t key = frung ? OCG_IMG_KEY(fid, frung) : fid;
                    ocg_draw_thumb_decode(key, fd, flen);
                    free(fd);
                    if (ocg_draw_thumb_pending() == key) ocg_draw_thumb_pending_set(0);
                    ocg_ui_invalidate();
                }
                }
            }
            {   /* A fetch that ended with nothing to show -- a file reclaimed, refused
                 * or damaged: marked, so nothing asks again on every frame. The core
                 * answers every fetch, so this is never guessed at from how long one
                 * has taken. */
                uint64_t mid; uint8_t mrung;
                while (oca_model_take_missing((oca_model *)m, &mid, &mrung)) {
                    if (!mrung && mid == ocg_msgtext_snip_pending()) ocg_msgtext_snip_missed(mid);
                    else if (mrung || !ocg_composer_vm_missed(mid)) ocg_draw_thumb_missed(mrung ? OCG_IMG_KEY(mid, mrung) : mid);
                    ocg_ui_invalidate();
                }
            }
            ocg_composer_vm_tick(hwnd, m);
            ocg_composer_clip_tick();
            ocg_voice_listen_tick(hwnd, m);            /* talking mode (ARCH-111) */
            ocg_composer_dict_tick(hwnd, m);              /* voice input (REQ-296) */
            ocg_dispatch_keyring_tick(m);                 /* a sign-in the keyring did not keep */
            ocg_dispatch_invitee_tick(m);                 /* someone I invited joined: say hello */
            ocg_dispatch_refused_tick(m);                 /* a message refused: its text back */
            ocg_voice_preview_tick(m);                 /* a voice being chosen (REQ-292) */
            /* Resolve an in-flight history page. Older messages land ABOVE the
             * view, and scroll is measured from the bottom, so the reading
             * position stays put on its own — nothing to compensate for.
             *
             * A page that never arrives means we are at the top of the channel:
             * mark it so, or every scroll to the top asks again forever. */
            if (ocg_msgtext_hist_pending_chan()) {
                const oca_channel *hc = oca_model_channel((oca_model *)m, ocg_msgtext_hist_pending_chan());
                if (hc && hc->n_msgs && hc->msgs[0].message_id < ocg_msgtext_hist_before()) {
                    ocg_msgtext_hist_pending_chan_set(0);
                } else if (ocg_ui_now_ms() > ocg_msgtext_hist_deadline()) {
                    if (ocg_msgtext_n_hist_exhausted() < 32) { ocg_msgtext_hist_exhausted()[ocg_msgtext_n_hist_exhausted()] = ocg_msgtext_hist_pending_chan(); ocg_msgtext_n_hist_exhausted_set(ocg_msgtext_n_hist_exhausted() + 1); }
                    ocg_msgtext_hist_pending_chan_set(0);
                }
            }
            ocg_palette_move_tick(m);
            ocg_tour_tick(m);                  /* the first run's tour, once the settings say */
            ocg_admin_emoji_add_tick(m);
            /* An armed jump the transcript could not resolve: the message is
             * outside the loaded window. Ask for the messages AROUND it once
             * (REQ-232/ARCH-96) and give it another window to land — every
             * surface that points at a message (pins, files, activity, saved,
             * search) used to dead-end here with an apology. */
            /* Asked for, and answered from another channel: the message was moved
             * (REQ-053), and the daemon gave it where it is now. It is opened
             * there, if this person can read it: waiting for it in the channel
             * the link named ended in "Could not find that message." */
            if (ocg_history_jump_mid() && ocg_history_jump_fetched() == ocg_history_jump_mid()) {
                uint64_t jm = ocg_history_jump_mid(), there = 0;
                for (size_t ci = 0; ci < m->n_channels && !there; ci++) {
                    const oca_channel *jc = &m->channels[ci];
                    if (jc->channel_id == ocg_ui_sel()) continue;
                    for (size_t k = 0; k < jc->n_msgs; k++) if (jc->msgs[k].message_id == jm) { there = jc->channel_id; break; }
                }
                if (there) {
                    ocg_ui_view_set(OCG_VIEW_HOME);
                    ocg_ui_select_channel(there);
                    ocg_history_jump_mid_set(jm);
                    ocg_history_jump_fetched_set(jm);
                    ocg_history_jump_deadline_set(ocg_ui_now_ms() + 4000);
                    ocg_ui_select_tab(OCG_TAB_MESSAGES);
                    ocg_composer_layout_composer(hwnd);
                    ocg_ui_invalidate();
                }
            }
            if (ocg_history_jump_mid() && ocg_ui_now_ms() > ocg_history_jump_deadline()) {
                if (!ocg_history_jump_fetched() && ocg_ui_sel()) {
                    ocg_history_jump_fetched_set(ocg_history_jump_mid());
                    oca_client_history_around(ocg_ui_client(), ocg_ui_sel(), ocg_history_jump_mid(), 40);
                    ocg_history_jump_deadline_set(ocg_ui_now_ms() + 4000);
                } else {
                    /* Asked and it still did not arrive: it is not in a channel
                     * we can read, or it is gone. Going back to a place whose
                     * message has since gone lands at the newest, unannounced. */
                    if (!ocg_history_jump_quiet()) ocg_feedback_failed("Could not find that message.");
                    ocg_history_jump_mid_set(0); ocg_history_jump_fetched_set(0); ocg_history_jump_quiet_set(0);
                }
            }
            if (!ocg_history_jump_mid()) ocg_history_jump_fetched_set(0);
            ocg_jumpcal_date_jump_land(hwnd, m);
            /* A reply the thread pane never drew (closed, or another thread
             * opened) is given up rather than flashed later out of nowhere. */
            if (ocg_msgtext_thr_jump_mid() && (ocg_ui_now_ms() > ocg_jumpcal_thr_jump_deadline() || !m->thread_open)) ocg_msgtext_thr_jump_mid_set(0);
            /* A reminder come due (REQ-283): said once, naming where it is. */
            {
                static uint32_t rem_seen;
                if (m->reminder_seq != rem_seen) {
                    rem_seen = m->reminder_seq;
                    const oca_channel *rc = oca_model_channel((oca_model *)m, m->reminder_channel);
                    char note[OCW_TODO_TEXT_MAX + 40];
                    if (m->reminder_todo)   /* one of my to-dos (REQ-231) */
                        snprintf(note, sizeof note, "Reminder: %s", m->reminder_todo_text);
                    else if (rc && rc->kind != OCW_CHANNEL_KIND_DM && rc->name && rc->name[0])
                        snprintf(note, sizeof note, "Reminder: a message you saved in #%s.", rc->name);
                    else
                        snprintf(note, sizeof note, "Reminder: a message you saved. It is in Activity.");
                    ocg_feedback_confirm(note);
                }
            }
            ocg_history_hist_track();
            ocg_ui_rail_opts_load(m);                 /* the rail's order, as it changes */
            ocg_suggest_tick(m);
            /* Channel colours: whenever the stored value changes, from this
             * device's own save coming back or another device's. */
            {
                const char *cv = oca_model_setting((oca_model *)m, OCG_COLORS_SETTING_KEY);
                if (!cv) cv = "";
                if (strcmp(cv, g_colors_seen) != 0) {
                    snprintf(g_colors_seen, sizeof g_colors_seen, "%s", cv);
                    oca_chan_colors_parse(ocg_header_colors(), cv);
                    ocg_ui_invalidate();
                }
            }
            /* The settings bucket arrives a beat after auth; fold it in once,
             * when all of it is here: the sidebar's are several. */
            if (g_sb_settings_pending && m->settings_synced && oca_model_setting(m, oca_sidebar_key(0))) {
                ocg_sidebar_opts_load(m);
                g_sb_settings_pending = 0;
                ocg_ui_invalidate();
            }
            /* The oldest entry paged in is the cursor for loading older ones. */
            if (m->n_audit) {
                uint64_t oldest = m->audit[0].at_ms;
                for (size_t i = 1; i < m->n_audit; i++)
                    if (m->audit[i].at_ms && m->audit[i].at_ms < oldest) oldest = m->audit[i].at_ms;
                g_audit_oldest = oldest;
            }
            /* Once the whole bucket is here: the stored preferences if there
             * are any, and then a save asked for in the meantime, which now
             * carries them. */
            if (g_prefs_pending && m->settings_synced && !oca_model_setting(m, OCG_PREFS_SETTING_KEY)) {
                ocg_prefs_load_audio_prefs(m);   /* their own settings, kept without the rest */
                ocg_prefs_load_sidebar(m);       /* its own setting, kept without the rest */
                ocg_prefs_load_read(m);          /* their own settings, kept without the rest */
                ocg_prefs_load_status_call(m);   /* its own setting, kept without the rest */
                ocg_prefs_load_away_idle(m);     /* its own setting, kept without the rest */
                ocg_prefs_load_emoji_text(m);    /* its own setting, kept without the rest */
                g_prefs_pending = 0;
                ocg_prefs_read_set(1);
                if (ocg_prefs_save_held()) { ocg_prefs_save_held_set(0); ocg_prefs_save(); }
            }
            if (g_prefs_pending && m->settings_synced && oca_model_setting(m, OCG_PREFS_SETTING_KEY)) {
                ocg_prefs_load(m);
                g_prefs_pending = 0;
                ocg_prefs_read_set(1);
                if (ocg_prefs_save_held()) { ocg_prefs_save_held_set(0); ocg_prefs_save(); }
                /* Place the window where it was left. The settings arrive after
                 * auth, so the window is created hidden and shown here — moving
                 * a visible window would flash it at the default size first. */
                if (!g_geom_applied) {
                    g_geom_applied = 1;
                    /* A saved place no monitor shows any more is not restored: the
                     * default placement is visible, and an invisible window reads
                     * as an app that did not start. */
                    SDL_Rect saved = { ocg_prefs_win_x(), ocg_prefs_win_y(), ocg_prefs_win_w(), ocg_prefs_win_h() };
                    /* On the web the page is the window: nothing to place. */
                    if (ocg_plat_own_windows() && ocg_prefs_win_x() != -1 && SDL_GetDisplayForRect(&saved)) {
                        SDL_SetWindowPosition(hwnd->sdl, ocg_prefs_win_x(), ocg_prefs_win_y());
                        SDL_SetWindowSize(hwnd->sdl, ocg_prefs_win_w(), ocg_prefs_win_h());
                        if (ocg_prefs_win_max()) SDL_MaximizeWindow(hwnd->sdl);
                    }
                    ocg_field_show_and_focus(hwnd);   /* see ocg_field_show_and_focus: shown late = not activated */
                }
                ocg_composer_layout_composer(hwnd);
                ocg_ui_invalidate();
            }
            /* The ocg_field takes the keyboard as soon as there is a conversation to type
             * into. Not at creation: SetFocus on a window that is not shown yet does
             * not stick, and at that point there is no conversation anyway — so a
             * freshly launched client sat with no caret and dropped every keystroke
             * until you clicked. The guard is GetFocus(), so this can never steal the
             * keyboard from the find box, the palette or a form field. */
            /* `GetFocus() == hwnd` guards against stealing the keyboard from the
             * find box, the palette or a form field — all children of this
             * thread. But when the APP is not active, GetFocus() returns NULL for
             * the thread, and there is then nothing to steal from: refusing in
             * that case left a client that had been shown while another process
             * owned the foreground dropping every keystroke until it was clicked.
             * A window shown late is exactly that case, and this client shows
             * late by design when it auto-connects (it waits for its geometry). */
            if (!ocg_field_ed_focus() && !ocg_field_focus() &&
                ocg_ui_main_is_conversation() && !ocg_ui_window_is_covered())
                ocg_composer_ed_focus(hwnd);
            if (m->authed && !ocg_workspaces_post_auth()) {          /* one-shot: identify the bucket + pull state */
                oca_client_set_client_type(ocg_ui_client(), "gui");   /* our own settings bucket, not tui's */
                oca_client_list_settings(ocg_ui_client());
                oca_client_list_users(ocg_ui_client());
                oca_client_list_channels(ocg_ui_client());
                oca_client_list_emoji(ocg_ui_client());      /* REQ-072: the custom catalogue */
                /* All of the notification state in one exchange (REQ-135/136/278):
                 * the keyword list is needed to HIGHLIGHT, not merely to edit, so
                 * waiting until the settings modal opens would leave every message
                 * before that un-highlighted. */
                oca_client_list_notify_prefs(ocg_ui_client());
                ocg_workspaces_post_auth_set(1);
                g_sb_settings_pending = 1;   /* fold the synced sidebar prefs when they land */
                g_prefs_pending = 1;
                ocg_prefs_read_set(0);        /* this workspace's are still to come */
                ocg_composer_layout_composer(hwnd);   /* members pane now shows — re-fit the composer */
            }
            /* Sign-out is scoped to ONE workspace, not the app. It used to drop
             * the whole window into the sign-in view — while the other
             * workspaces stayed connected and receiving, merely unreachable,
             * because the rail is not drawn there. Now we leave the workspace
             * and land in a surviving one; the sign-in view appears only when
             * nothing is left to show. */
            if (ocg_workspaces_logging_out() && !m->connected) {     /* logout frame sent + server dropped us */
                ocg_workspaces_logging_out_set(0);
                char ws[256]; snprintf(ws, sizeof ws, "%s", ocg_workspaces_cur_ws());
                char label[96]; ocg_ui_ws_display_name(m, label, sizeof label);
                /* The server has revoked this token; drop it but KEEP the book
                 * entry, so the workspace stays in the switcher a password away
                 * rather than vanishing from the device. */
                /* Remove was chosen: delete the whole entry rather than just the
                 * token, once the server has actually revoked the session. */
                if (ocg_workspaces_forget_after_logout()) { ocg_workspaces_forget_after_logout_set(0); ocg_workspaces_ws_forget(ws); }
                else                        ocg_workspaces_ws_clear_session(ws);
                ocg_workspaces_reset_session();                      /* stops the client, retires the slot */
                int nxt = ocg_workspaces_ws_first_live(-1);
                if (nxt >= 0) {
                    ocg_workspaces_ws_load(nxt);
                    ocg_ui_view_set(OCG_VIEW_HOME);
                    ocg_composer_layout_composer(hwnd);
                    char msg[160];
                    snprintf(msg, sizeof msg, "Signed out of %s.", label[0] ? label : ws);
                    ocg_feedback_confirm(msg);
                } else {
                    ocg_workspaces_signin_begin(hwnd, ws, NULL);
                }
                ocg_ui_invalidate();
                return 0;
            }
            /* The session was refused and the connection has given up — expired,
             * revoked, the account removed. Left alone that is an error line over a
             * workspace that never comes back. Its dead token goes, its slot is
             * retired as a sign-out retires it, and ITS sign-in opens — over another
             * live workspace where there is one, so the app never blanks — with the
             * workspace already filled in. The book entry
             * stays: the workspace is a sign-in away, not gone. */
            if (m->signed_out && !ocg_workspaces_logging_out()) {
                char ws[256]; snprintf(ws, sizeof ws, "%s", ocg_workspaces_cur_ws());
                char label[96]; ocg_ui_ws_display_name(m, label, sizeof label);
                ocg_workspaces_ws_clear_session(ws);
                ocg_workspaces_reset_session();                      /* stops the client, retires the slot */
                int nxt = ocg_workspaces_ws_first_live(-1);
                if (nxt >= 0) {
                    ocg_workspaces_ws_load(nxt);
                    ocg_ui_view_set(OCG_VIEW_HOME);
                    ocg_composer_layout_composer(hwnd);
                }
                /* Step 1, the workspace filled in: one press of Continue asks it how it
                 * signs people in. Nothing opens a browser unasked because a token
                 * expired overnight. */
                ocg_workspaces_signin_begin(hwnd, ws, NULL);
                snprintf(ocg_workspaces_si_err(), OCG_WORKSPACES_SI_ERR_CAP, "You were signed out of %.150s. Sign in again.",
                         label[0] ? label : ws);
                ocg_ui_invalidate();
                return 0;
            }
            ocg_calls_device_due_show(hwnd);                          /* a device card the call's poll found due */
            if (ocg_members_await_invite() && m->invite_token[0]) {   /* show the invitation once */
                ocg_members_await_invite_set(0);
                ocg_workspaces_show_invitation(hwnd, m);
            }
            if (ocg_members_await_batch() && oca_model_invite_batch_done(m)) {   /* several: one result */
                ocg_members_await_batch_set(0);
                ocg_workspaces_show_invitations(hwnd, m);
            }
            if (ocg_members_await_reset() && m->reset_token[0]) {      /* show the reset once */
                ocg_members_await_reset_set(0);
                ocg_workspaces_show_reset(hwnd, m);
            }
            if (ocg_sidebar_await_webhook() && m->webhook_token[0]) {  /* show the minted webhook token once */
                ocg_sidebar_await_webhook_set(0);
                ocg_workspaces_show_secret(hwnd, "Webhook created", "Webhook token", m->webhook_token,
                            "POST to /webhook/<token>. Shown once; delete and recreate if you lose it.");
            }
            ocg_ui_invalidate();
        }
        return 0;
}

/* Scroll a table across (MARKDOWN.md §1a): a horizontal wheel or touchpad,
 * or Shift with the wheel, over a grid wider than its frame. Returns 1 when it
 * took the wheel; anything else -- a plain wheel, a grid that fits -- goes on
 * to scroll the transcript, which a table must never stop. */
static int tab_wheel(int px_x, int px_y, float ux, float uy) {
    float x = OCG_DIPF(px_x), y = OCG_DIPF(px_y);
    if (ocg_ui_modal_open() || ocg_ui_any_overlay(ocg_ui_model())) return 0;
    float dx = ux != 0.0f ? ux * 48.0f : ocg_ui_mod_down(OCG_KEY_SHIFT) ? -uy * 48.0f : 0.0f;
    if (dx == 0.0f) return 0;
    for (int i = 0; i < ocg_msgtext_n_tabhits(); i++) {
        const ocg_tabhit *h = &ocg_msgtext_tabhits()[i];
        if (h->max <= 0 || !ocg_draw_in_rect(h->vis, (int)x, (int)y)) continue;
        float *sp = ocg_msgtext_tscroll_ref(h->mid, h->idx, 1);
        *sp += dx;
        if (*sp < 0) *sp = 0;
        if (*sp > h->max) *sp = h->max;
        ocg_ui_invalidate();
        return 1;
    }
    return 0;
}

static int on_wheel(ocg_window *hwnd, int px_x, int px_y, float units, int notches) {
    ocg_ipoint wpt = { px_x, px_y };
    wpt.x = (int32_t)OCG_DIPF(wpt.x); wpt.y = (int32_t)OCG_DIPF(wpt.y);
    float dy = units * 48.0f;
    (void)notches;
        if (ocg_menu_scroll_by(-dy)) { ocg_ui_invalidate(); return 0; }   /* a menu longer than the window */
        const oca_model *wm = ocg_ui_model();
        /* The Calls list, and a call's page beside it or alone. */
        if (ocg_ui_view() == OCG_VIEW_CALLS && ocg_draw_in_rect(ocg_calls_home_list(), (float)wpt.x, (float)wpt.y)) {
            ocg_calls_home_scroll_set(ocg_calls_home_scroll() - dy);
            if (ocg_calls_home_scroll() < 0) ocg_calls_home_scroll_set(0);
            ocg_ui_invalidate();
            return 0;
        }
        if ((ocg_ui_view() == OCG_VIEW_CALLS && ocg_calls_home_split()) || ocg_ui_view() == OCG_VIEW_CALLPAGE) {
            if (!(ocg_ui_view() == OCG_VIEW_CALLPAGE && g_call_chat_px > 0 && (float)wpt.x >= g_call_chat_px)) {
                ocg_calls_cpage_scroll_set(ocg_calls_cpage_scroll() - dy);
                if (ocg_calls_cpage_scroll() < 0) ocg_calls_cpage_scroll_set(0);
                ocg_ui_invalidate();
                return 0;
            }
        }
        if (ocg_ui_view() == OCG_VIEW_NEWMSG && ocg_composer_n_tgt() &&
            ocg_draw_in_rect(ocg_composer_tgt_list(), (float)wpt.x, (float)wpt.y)) {
            /* A list with more matches than rows needs a mouse way through it;
             * the arrow keys were the only one. */
            ocg_composer_tgt_top_set(ocg_composer_tgt_top() - (int)(dy / 48.0f));
            ocg_ui_invalidate();
            return 0;
        }
        if (ocg_ui_sch_open() && ocg_draw_in_rect(ocg_composer_sch_tlist(), (float)wpt.x, (float)wpt.y)) {
            ocg_composer_sch_tscroll_set(ocg_composer_sch_tscroll() - dy);
            ocg_ui_invalidate();
            return 0;
        }
        /* A shared screen at actual size scrolls under the wheel; Shift, across. */
        if (ocg_calls_share_actual() && ocg_calls_share_tex() && ocg_draw_in_rect(ocg_calls_share_stage(), (float)wpt.x, (float)wpt.y)) {
            if (ocg_ui_mod_down(OCG_KEY_SHIFT)) ocg_calls_share_sx_set(ocg_calls_share_sx() - dy); else ocg_calls_share_sy_set(ocg_calls_share_sy() - dy);
            ocg_ui_invalidate();
            return 0;
        }
        if (ocg_ui_tp_open()) {   /* the open dropdown owns the wheel, as a dropdown does */
            ocg_field_tp_scroll_set(ocg_field_tp_scroll() - dy);
            ocg_ui_invalidate();
            return 0;
        }
        /* Same rule for a form's open list — and it is what makes a
         * thirty-option select usable at all, since only eight rows are on
         * screen. In ROWS, not pixels: the panel's row height is decided during
         * paint, and a pixel offset would have to guess it. */
        if (ocg_modal_form_sel_field() >= 0) {
            ocg_modal_form_sel_scroll_set(ocg_modal_form_sel_scroll() - ((units > 0) ? 3 : -3));
            if (ocg_modal_form_sel_scroll() < 0) ocg_modal_form_sel_scroll_set(0);
            ocg_ui_invalidate();
            return 0;
        }
        /* A form taller than its card -- Edit profile with a workspace's own
         * fields -- scrolls its rows; ocg_modal_draw_form keeps the offset in range. */
        if (ocg_ui_form_open() && ocg_modal_form_scroll_max() > 0) {
            ocg_modal_form_scroll_set(ocg_modal_form_scroll() - dy);
            ocg_ui_invalidate();
            return 0;
        }
        if (ocg_ui_pick_open() && ocg_draw_in_rect(ocg_emoji_pick_panel(), (float)wpt.x, (float)wpt.y)) {
            /* The picker never scrolled by wheel at all — its grid only moved
             * by search. Same dropdown rule as the time list above. */
            ocg_emoji_pick_scroll_set(ocg_emoji_pick_scroll() - dy);
            if (ocg_emoji_pick_scroll() < 0) ocg_emoji_pick_scroll_set(0);
            ocg_ui_invalidate();
            return 0;
        }
        /* A MODAL OWNS THE WHEEL, ahead of every shell surface below.
         *
         * This has to come first, not merely before the sidebar. The branches
         * below claim the wheel on shell state that survives underneath an open
         * modal — the sidebar claims an x range a card is drawn over, and an open
         * thread claims it everywhere — so the wheel scrolled the shell BEHIND
         * the modal while the modal's own content sat unreachable below the fold,
         * whenever a thread had been opened before the card. */
        /* The table editor's grid scrolls itself, across with Shift. */
        if (ocg_ui_te_open() && ocg_draw_in_rect(ocg_composer_te_view(), (float)wpt.x, (float)wpt.y)) {
            if (ocg_ui_mod_down(OCG_KEY_SHIFT)) ocg_composer_te_sx_set(ocg_composer_te_sx() - dy); else ocg_composer_te_sy_set(ocg_composer_te_sy() - dy);
            if (ocg_composer_te_sx() < 0) ocg_composer_te_sx_set(0);
            if (ocg_composer_te_sx() > ocg_composer_te_sxmax()) ocg_composer_te_sx_set(ocg_composer_te_sxmax());
            if (ocg_composer_te_sy() < 0) ocg_composer_te_sy_set(0);
            if (ocg_composer_te_sy() > ocg_composer_te_symax()) ocg_composer_te_sy_set(ocg_composer_te_symax());
            ocg_ui_invalidate();
            return 0;
        }
        if (ocg_ui_modal_open()) {
            /* A confirmation has nothing to scroll, and the offset it would move
             * is the list's underneath it -- the one it is about to hand back. */
            if (ocg_ui_confirm_open()) return 0;
            ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() - dy);
            if (ocg_draw_ovl_scroll() < 0) ocg_draw_ovl_scroll_set(0);
            if (ocg_draw_ovl_scroll() > ocg_draw_ovl_max()) ocg_draw_ovl_scroll_set(ocg_draw_ovl_max());
            ocg_ui_invalidate();
            return 0;
        }
        /* The members pane owns the wheel over itself. Ahead of the sidebar and
         * the transcript below, which would otherwise scroll while the pointer
         * sits on the roster -- the pane's own rows being what the wheel is for. */
        {
            ocg_irect wrc; ocg_ui_client_rect(hwnd, &wrc);
            float cw = OCG_DIPF(wrc.right);
            float mw = ocg_ui_members_w(cw);
            if (mw > 0 && ocg_ui_show_members() && ocg_ui_rp_mode() == OCG_RP_MEMBERS &&
                (float)wpt.x >= cw - mw && (float)wpt.y >= 40.0f) {
                ocg_members_mem_scroll_set(ocg_members_mem_scroll() - dy);
                if (ocg_members_mem_scroll() < 0) ocg_members_mem_scroll_set(0);
                if (ocg_members_mem_scroll() > ocg_members_mem_max()) ocg_members_mem_scroll_set(ocg_members_mem_max());
                ocg_ui_invalidate();
                return 0;
            }
            if (mw > 0 && ocg_ui_show_members() && ocg_ui_rp_mode() == OCG_RP_SUMMARY &&
                (float)wpt.x >= cw - mw && (float)wpt.y >= 40.0f) {
                ocg_summary_sum_scroll_set(ocg_summary_sum_scroll() - dy);
                if (ocg_summary_sum_scroll() < 0) ocg_summary_sum_scroll_set(0);
                if (ocg_summary_sum_scroll() > ocg_summary_sum_max()) ocg_summary_sum_scroll_set(ocg_summary_sum_max());
                ocg_ui_invalidate();
                return 0;
            }
        }
        if (ocg_ui_transcript_shell()
            && wpt.x >= (int)OCG_RAIL_W && wpt.x < (int)(OCG_RAIL_W + OCG_SIDEBAR_W)) {
            float maxs = ocg_sidebar_sb_content() > ocg_sidebar_sb_view() ? ocg_sidebar_sb_content() - ocg_sidebar_sb_view() : 0;
            ocg_sidebar_sb_scroll_set(ocg_sidebar_sb_scroll() - dy);
            if (ocg_sidebar_sb_scroll() < 0) ocg_sidebar_sb_scroll_set(0);
            if (ocg_sidebar_sb_scroll() > maxs) ocg_sidebar_sb_scroll_set(maxs);
        } else if (ocg_split_over((float)wpt.x, (float)wpt.y)) {
            ocg_split_scroll(dy);
        } else if (wm && wm->thread_open) {
            ocg_msgtext_thr_scroll_set(ocg_msgtext_thr_scroll() + dy);
            if (ocg_msgtext_thr_scroll() < 0) ocg_msgtext_thr_scroll_set(0);
            if (ocg_msgtext_thr_scroll() > ocg_msgtext_thr_scroll_max()) ocg_msgtext_thr_scroll_set(ocg_msgtext_thr_scroll_max());
        } else if (ocg_ui_tab() == OCG_TAB_ABOUT && ocg_ui_transcript_shell() && ocg_ui_sel()) {
            /* The About pane is prose that outgrows its pane at the larger text
             * sizes, and it has no other way to be reached.
             *
             * NOT gated on ocg_ui_main_is_conversation(): that predicate answers "can
             * you type into this column", and About is precisely a tab where you
             * cannot -- so gating on it made this branch unreachable in the only
             * place it applies. The question here is which SURFACE owns the
             * wheel, which is a different question with a different answer. */
            ocg_about_scroll_set(ocg_about_scroll() - dy);
            if (ocg_about_scroll() < 0) ocg_about_scroll_set(0);
            if (ocg_about_scroll() > ocg_about_max()) ocg_about_scroll_set(ocg_about_max());
        } else if (ocg_ui_view() == OCG_VIEW_LATER || ocg_ui_view() == OCG_VIEW_FILES ||
                   ocg_ui_view() == OCG_VIEW_THREADS || ocg_ui_view() == OCG_VIEW_DRAFTS ||
                   ocg_ui_view() == OCG_VIEW_DIRECTORY ||
                   (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() != OCG_ADM_AUDIT)) {
            /* The Later, Files, Threads, Drafts, People and Admin lists share the overlay offset
             * (OCG_OVL_*), so the wheel has to reach it here or they scroll only by
             * the keyboard — which is to say, not at all. Admin's audit log pages
             * older entries in as well, below. */
            ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() - dy);
            if (ocg_draw_ovl_scroll() < 0) ocg_draw_ovl_scroll_set(0);
            if (ocg_draw_ovl_scroll() > ocg_draw_ovl_max()) ocg_draw_ovl_scroll_set(ocg_draw_ovl_max());
        } else if (wm && (wm->audit_open || wm->weblist_open || wm->reactlist_open)
                   && !wm->search_open) {
            ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() - dy);
            if (ocg_draw_ovl_scroll() < 0) ocg_draw_ovl_scroll_set(0);
            if (ocg_draw_ovl_scroll() > ocg_draw_ovl_max()) ocg_draw_ovl_scroll_set(ocg_draw_ovl_max());
            /* At the bottom of the audit log, page older entries in. */
            if (wm->audit_open && ocg_draw_ovl_scroll() >= ocg_draw_ovl_max() - 0.5f && g_audit_oldest > 1)
                oca_client_audit_query(ocg_ui_client(), g_audit_oldest - 1);
        } else if (wm && wm->search_open) {
            /* The results list scrolls top-down, unlike the bottom-pinned
             * transcript, so the sign is the other way round. */
            ocg_search_srch_scroll_set(ocg_search_srch_scroll() - dy);
            if (ocg_search_srch_scroll() < 0) ocg_search_srch_scroll_set(0);
            if (ocg_search_srch_scroll() > ocg_search_srch_max()) ocg_search_srch_scroll_set(ocg_search_srch_max());
        } else {
            ocg_history_scroll_set(ocg_history_scroll() + dy);
            if (ocg_history_scroll() < 0) ocg_history_scroll_set(0);
            if (ocg_history_scroll() > ocg_msgtext_scroll_max()) ocg_history_scroll_set(ocg_msgtext_scroll_max());
        }
        ocg_ui_invalidate();
        return 0;
    /* Double-click selects a word, in the ocg_field or in a message. The
     * same order as the button-down below — composer first, then the
     * transcript — so what you double-click is what answers. */
}

static int on_dblclk(ocg_window *hwnd, int mx, int my) {
    if (my < 0) return on_click(hwnd, mx, my);   /* the top bar: a second press */
    if (!ocg_ui_any_overlay(ocg_ui_model()) && ocg_draw_in_rect(side_strip(), (float)mx, (float)my)) {
        g_side_drag = 0;                         /* the edge, twice: back to 250 */
        ocg_ui_command(hwnd, OCG_CMD_SIDEBAR_RESET);
        return 0;
    }
    if (ocg_composer_pastechoice_click(hwnd, (float)mx, (float)my)) { ocg_ui_invalidate(); return 0; }
    if (ocg_field_fields_mouse(3, (float)mx, (float)my)) { ocg_ui_invalidate(); return 0; }
        g_dbl_ms = ocg_ui_now_ms(); g_dbl_x = mx; g_dbl_y = my;
        /* A double-click on a message that has replies opens its thread, as the
         * replies row under it does; one without replies falls through to the
         * word selection. */
        if (!ocg_ui_window_is_covered() && !ocg_ui_any_overlay(ocg_ui_model()) && ocg_ui_transcript_shell() && ocg_ui_client()) {
            int r = ocg_transcript_msgrow_at(mx, my);
            const oca_model *dm = ocg_ui_model();
            const oca_channel *dc = dm ? oca_model_channel((oca_model *)dm, ocg_ui_sel()) : NULL;
            const oca_msg *dmsg = r >= 0 && dc ? ocg_ui_find_msg(dc, ocg_history_msgrows()[r].mid) : NULL;
            if (dmsg && dmsg->reply_count && !dmsg->deleted) {
                g_dbl_ms = 0;
                ocg_history_scroll_set(0); oca_client_open_thread(ocg_ui_client(), ocg_ui_sel(), dmsg->message_id);
                ocg_ui_invalidate(); return 0;
            }
        }
        if (!ocg_ui_window_is_covered() &&
            !(ocg_ui_view() == OCG_VIEW_NEWMSG && ocg_draw_in_rect(ocg_composer_tgt_list(), (float)mx, (float)my)) &&
            ocg_composer_ed_select_word(hwnd, (float)mx, (float)my)) {
            ocg_ui_invalidate(); return 0;
        }
        if (!ocg_ui_any_overlay(ocg_ui_model()) && ocg_transcript_selection_word(hwnd, mx, my, 0)) {
            ocg_ui_invalidate(); return 0;
        }
        /* A double-click in the To: ocg_field takes the word under it, as in any text
         * field; anywhere else in the pane it is an ordinary click. Both used to
         * be discarded here, so the second click of a double removed one chip of
         * two and a double-click on a match did nothing. */
        if (ocg_ui_view() == OCG_VIEW_NEWMSG && !ocg_ui_window_is_covered()) {
            if (ocg_draw_in_rect(ocg_composer_tgt_box(), (float)mx, (float)my) && ocg_composer_nm_to_focus() && ocg_composer_tgt_q()->len) {
                int at = ocg_field_tf_hit(ocg_composer_tgt_q(), ocg_draw_ui(), ocg_composer_tgt_qx(), (float)mx);
                ocg_composer_tgt_q()->anchor = ocg_field_tf_word_left(ocg_composer_tgt_q(), at);
                ocg_composer_tgt_q()->caret  = ocg_field_tf_word_right(ocg_composer_tgt_q(), at);
                ocg_ui_invalidate();
                return 0;
            }
            on_click(hwnd, mx, my);
            ocg_ui_invalidate();
            return 0;
        }
        return 0;
}

static int on_lbutton_down(ocg_window *hwnd, int mx, int my) {
    if (ocg_tour_open() && !ocg_ui_modal_open() && !ocg_ui_pal_open() && ocg_tour_click((float)mx, (float)my)) return 0;   /* the tour is in front */
    ocg_search_sf_focus_set(-1);                    /* a press anywhere: the panel lets the keys go */
    if (!ocg_ui_pointer_blocked() && ocg_calls_draw_down((float)mx, (float)my)) { ocg_ui_invalidate(); return 0; }   /* drawing on a share */
    if (!ocg_ui_any_overlay(ocg_ui_model()) && ocg_draw_in_rect(side_strip(), (float)mx, (float)my)) {
        g_side_drag = 1;                            /* the sidebar's edge: resize it */
        SDL_CaptureMouse(true);
        return 0;
    }
    if (ocg_composer_pastechoice_click(hwnd, (float)mx, (float)my)) { ocg_ui_invalidate(); return 0; }
    if (!ocg_ui_pointer_blocked() && ocg_split_press((float)mx, (float)my)) {   /* the split pane's (split.h) */
        ocg_composer_layout_composer(hwnd);
        ocg_ui_invalidate();
        return 0;
    }
    if (ocg_field_fields_mouse(0, (float)mx, (float)my)) { ocg_ui_invalidate(); return 0; }
        /* The members pane's picker keeps the keys only while the pointer stays
         * with it: a click anywhere else lets them go -- here, ahead of the
         * composer, which takes its clicks before on_click ever sees them, so
         * what was typed after clicking into it went to the picker. */
        if (ocg_composer_chan_pick_focus() && !ocg_draw_in_rect(ocg_composer_tgt_box(), (float)mx, (float)my) &&
            !ocg_draw_in_rect(ocg_composer_tgt_list(), (float)mx, (float)my))
            ocg_composer_chan_pick_focus_set(0);
        /* A THIRD click on the same spot takes the paragraph — the whole field,
         * or the whole message. Windows has no triple-click message; every app
         * that offers one counts it, and this is that count: the click after a
         * double-click, inside the system's own double-click time. */
        if ((ocg_ui_now_ms() - g_dbl_ms) < 500u &&
            mx >= g_dbl_x - 4 && mx <= g_dbl_x + 4 && my >= g_dbl_y - 4 && my <= g_dbl_y + 4) {
            g_dbl_ms = 0;
            if (!ocg_ui_window_is_covered() && ocg_draw_in_rect(ocg_composer_ed_box(), (float)mx, (float)my)) {
                ocg_composer_ed_focus(hwnd); ocg_composer_ed_select_all();
                ocg_ui_invalidate(); return 0;
            }
            if (!ocg_ui_any_overlay(ocg_ui_model()) && ocg_transcript_selection_word(hwnd, mx, my, 1)) {
                ocg_ui_invalidate(); return 0;
            }
        }
        /* The composer first: it is a self-drawn ocg_field now, so a click in it
         * places the caret rather than being swallowed by a child window. Before
         * on_click, or the transcript's selection would start under it. */
        /* The composer claims clicks in its own rect before anything else — but
         * not through a popover drawn ON TOP of it. The New message pane's
         * suggestion list floats over the composer, so a click on a match landed
         * in the message box instead and the recipient was never added. */
        if (!ocg_ui_window_is_covered() &&
            !(ocg_ui_view() == OCG_VIEW_NEWMSG && ocg_draw_in_rect(ocg_composer_tgt_list(), (float)mx, (float)my)) &&
            ocg_composer_ed_mouse_down(hwnd, (float)mx, (float)my)) return 0;
        if (!ocg_ui_any_overlay(ocg_ui_model()) && ocg_transcript_pt_in(ocg_msgtext_sbar_thumb(), mx, my)) {
            g_sbar_drag = 1; g_sbar_grab = (float)my - ocg_msgtext_sbar_thumb().top;
            SDL_CaptureMouse(true);
        } else if (!on_click(hwnd, mx, my) && !ocg_ui_any_overlay(ocg_ui_model())) {
            /* Recorded HERE rather than at the top of the handler, so it is tied
             * to the one case where the transcript actually took the click: if
             * on_click consumed it (a thumbnail, a reaction chip), there is no
             * link press to release. */
            ocg_transcript_link_under(mx, my, g_link_down, sizeof g_link_down);
            g_chan_down = g_link_down[0] ? 0 : ocg_transcript_chanref_under(mx, my);
            ocg_transcript_selection_start(hwnd, mx, my);
        }
        ocg_ui_invalidate();
        return 0;
}

static int on_mouse_move(ocg_window *hwnd, int mx, int my) {
    if (ocg_calls_draw_move((float)mx, (float)my)) return 0;
    if (g_side_drag) {                              /* live, as the edge moves */
        ocg_ui_sidebar_pts_set(((float)mx - OCG_RAIL_W) / (ocg_ui_shell_scale() > 0 ? ocg_ui_shell_scale() : 1.0f));
        ocg_messagemenu_cursor_want(3);
        ocg_composer_layout_composer(hwnd);
        ocg_ui_invalidate();
        return 0;
    }
    {   /* The split's divider, dragged. */
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        float cw = OCG_DIPF(rc.right - rc.left);
        if (ocg_split_drag((float)mx, OCG_RAIL_W + OCG_SIDEBAR_W, cw - ocg_ui_members_w(cw))) {
            ocg_composer_layout_composer(hwnd);
            return 0;
        }
    }
    if (ocg_field_fields_mouse(1, (float)mx, (float)my)) { ocg_ui_invalidate(); return 0; }
        /* Hand over a link, I-BEAM over the composer's text: the ocg_field is a
         * custom control, so nothing else will ever ask for the text cursor —
         * the I-beam SDL cursor existed from day one and had no caller. */
        /* Both text fields in the New message pane are text fields, so both take
         * the I-beam -- the pane is not a conversation, which is the only reason
         * the pointer stayed an arrow over a box you can type in. */
        int over_text = !ocg_ui_pointer_blocked() &&
            ((ocg_ui_main_is_conversation() && ocg_draw_in_rect(ocg_composer_ed_box(), (float)mx, (float)my)) ||
             (ocg_ui_view() == OCG_VIEW_NEWMSG && (ocg_draw_in_rect(ocg_composer_nm_ed(), (float)mx, (float)my) ||
                                        ocg_draw_in_rect(ocg_composer_tgt_box(), (float)mx, (float)my))));
        int over_edge = !ocg_ui_pointer_blocked() && ocg_draw_in_rect(side_strip(), (float)mx, (float)my);
        ocg_messagemenu_cursor_want(over_edge ? 3 : g_link_hover[0] || g_chan_hover ? 2 : over_text ? 1 : 0);
        /* Recorded before anything consumes the message, so shared chrome can ask
         * where the pointer is without every widget tracking its own hover. */
        if (mx != ocg_draw_mouse_x() || ocg_draw_mouse_y() != my) {
            ocg_draw_mouse_x_set(mx); ocg_draw_mouse_y_set(my);
            if (ocg_ui_modal_open()) ocg_ui_invalidate();   /* frame hovers */
        }
        {   /* The header's Summarize and the summary pane (REQ-310): what the
             * pointer is on decides a fill, a name or a citation's card. */
            static int sum_last = -2;
            int sh = -1;
            float fx = (float)mx, fy = (float)my;
            if (ocg_draw_in_rect(ocg_header_sum_hdr_btn(), fx, fy)) sh = 1000;
            else if (ocg_ui_show_members() && ocg_ui_rp_mode() == OCG_RP_SUMMARY) {
                if (ocg_draw_in_rect(ocg_summary_sum_count_r(), fx, fy)) sh = 1001;
                else if (ocg_draw_in_rect(ocg_summary_sum_people_r(), fx, fy)) sh = 1002;
                else for (int i = 0; i < ocg_summary_n_sumhits(); i++) if (ocg_draw_in_rect(ocg_summary_sumhits()[i].r, fx, fy)) { sh = i; break; }
            }
            if (sh != sum_last) { sum_last = sh; ocg_ui_invalidate(); }
        }
        {   /* Shelf hover (REQ-228) — gated exactly as the CLICK is, or
             * the two disagree: a row that glows but refuses the click is the
             * defect this gate exists to prevent. */
            int sh = -1;
            if (ocg_dispatch_sidebar_kind() == OCG_SBK_CHANNELS && !ocg_ui_pointer_blocked() &&
                (float)mx >= OCG_RAIL_W && (float)mx < OCG_RAIL_W + OCG_SIDEBAR_W)
                for (int i = 0; i < ocg_sidebar_n_shelf(); i++)
                    if ((float)my >= ocg_sidebar_shelf_rows()[i].top && (float)my < ocg_sidebar_shelf_rows()[i].bot) sh = i;
            if (sh != ocg_sidebar_shelf_hover()) { ocg_sidebar_shelf_hover_set(sh); ocg_ui_invalidate(); }
        }
        {   /* Formatting-toolbar hover. Cheap enough to ask every move,
             * and it keeps the seven buttons out of the hover state machine
             * below — they are chrome over the composer, not a surface. */
            int fh = -1;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < OCG_FMT_COUNT; i++)
                    if (ocg_draw_in_rect(ocg_composer_fmt_btn()[i], (float)mx, (float)my)) { fh = i; break; }
            if (fh != ocg_composer_fmt_hover()) {
                ocg_composer_fmt_hover_set(fh);
                ocg_composer_fmt_hover_since_set(ocg_ui_now_ms());   /* tooltip dwell restarts */
                g_fmt_tip_shown = 0;
                ocg_ui_invalidate();
            }
        }
        {   /* Add people and Add a group: which one the pointer rests on, for
             * its tooltip, and the hover each draws. */
            int ch = 0;
            if (!ocg_ui_pointer_blocked()) {
                if (ocg_draw_in_rect(ocg_header_addppl_btn(), (float)mx, (float)my)) ch = 1;
                else if (ocg_draw_in_rect(ocg_members_grp_plus(), (float)mx, (float)my)) ch = 2;
                else if (ocg_draw_in_rect(ocg_members_mem_addppl(), (float)mx, (float)my)) ch = 5;
                else if (ocg_draw_in_rect(ocg_header_hist_back_btn(), (float)mx, (float)my)) ch = 3;
                else if (ocg_draw_in_rect(ocg_header_hist_fwd_btn(), (float)mx, (float)my)) ch = 4;
            }
            if (ch != g_chtip) {
                g_chtip = ch;
                g_chtip_since = ocg_ui_now_ms();
                g_chtip_shown = 0;
                ocg_ui_invalidate();
            }
        }
        {   /* The action rows' tooltips: which button the pointer rests on, on
             * the toolbar's dwell. Every drawn one is asked, both panes', since
             * an undrawn one has an empty rect. */
            int ah = -1;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < OCG_ACT_COUNT; i++) {
                    ocg_rectf r = ocg_composer_act_rect(i);
                    if (r.right > r.left && ocg_draw_in_rect(r, (float)mx, (float)my)) { ah = i; break; }
                }
            if (ah != ocg_composer_act_hover()) {
                ocg_composer_act_hover_set(ah);
                ocg_composer_act_hover_since_set(ocg_ui_now_ms());
                g_act_tip_shown = 0;
                ocg_ui_invalidate();
            }
        }
        {   /* Send split-button hover, same reasoning as above: two
             * rects, asked every move, kept out of the surface hover machine. */
            int sh2 = (ocg_ui_pointer_blocked() || !(ocg_composer_ready() || ocg_composer_named_here())) ? 0
                    : ocg_draw_in_rect(ocg_composer_send_btn(),  (float)mx, (float)my) ? 1
                    : ocg_draw_in_rect(ocg_composer_sched_btn(), (float)mx, (float)my) ? 2 : 0;
            if (sh2 != ocg_composer_send_hover()) { ocg_composer_send_hover_set(sh2); ocg_ui_invalidate(); }
        }
        {   /* Small chrome buttons (sidebar compose, workspace header, the
             * context pane's back/close, the DM-list compose): one tracked id so
             * entering or leaving any of them repaints; the painters test the
             * recorded pointer against their own rect. */
            int ch = 0;
            if (!ocg_ui_pointer_blocked()) {
                float fx2 = (float)mx, fy2 = (float)my;
                if      (ocg_draw_in_rect(ocg_sidebar_hdr_compose(), fx2, fy2))    ch = 2;
                else if (ocg_draw_in_rect(ocg_sidebar_ws_hdr_btn(), fx2, fy2))     ch = 3;
                else if (ocg_draw_in_rect(ocg_members_rp_close(), fx2, fy2))       ch = 4;
                else if (ocg_draw_in_rect(ocg_members_rp_back(), fx2, fy2))        ch = 5;
                else if (ocg_draw_in_rect(ocg_sidebar_dm_compose_btn(), fx2, fy2)) ch = 6;
            }
            if (ch != ocg_members_chrome_hover()) { ocg_members_chrome_hover_set(ch); ocg_ui_invalidate(); }
            /* Member rows are click targets (they open the profile) — track them. */
            uint64_t mh = 0;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < ocg_members_n_memrows(); i++)
                    if (ocg_draw_in_rect(ocg_members_memrows()[i].r, (float)mx, (float)my)) { mh = ocg_members_memrows()[i].uid; break; }
            if (mh != ocg_members_mem_hover()) { ocg_members_mem_hover_set(mh); ocg_ui_invalidate(); }
            /* Emoji-picker cells: the picker floats, so this is tracked while it
             * is open — its own surface, exempt from ocg_ui_pointer_blocked. */
            int pkh = -1;
            if (ocg_ui_pick_open())
                for (int i = 0; i < ocg_emoji_n_pick_cells(); i++)
                    if (ocg_draw_in_rect(ocg_emoji_pick_cells()[i].r, (float)mx, (float)my)) { pkh = i; break; }
            if (pkh != ocg_emoji_pick_hover()) { ocg_emoji_pick_hover_set(pkh); ocg_ui_invalidate(); }
        }
        if (ocg_composer_ed_dragging()) { ocg_composer_ed_mouse_move(hwnd, (float)mx, (float)my); return 0; }
        /* Link hover. UNCONDITIONAL, before the rail/sidebar/transcript
         * split below: the first version of this sat inside the branch for the
         * transcript's own x range, so moving the pointer from a URL into the
         * rail left the hand cursor and a stale address behind — the state was
         * only ever updated by the branch that could set it, never by the ones
         * that should clear it. ocg_transcript_link_under() answers 0 off the transcript, which
         * is the clearing case and has to be reached to happen.
         *
         * The cursor is set here from the result (ocg_messagemenu_cursor_want), on the same
         * move: nothing else asks for it later. */
        {
            char u[sizeof g_link_hover];
            int had = g_link_hover[0] != 0 || g_chan_hover != 0;
            uint64_t ch;
            int kind = ocg_transcript_link_under(mx, my, u, sizeof u);
            if (!kind) u[0] = 0;
            /* A labelled link shows its real address beside the pointer, which
             * follows it, so where it goes is never a secret (MARKDOWN.md §4). */
            if ((kind == 2) != g_link_hover_lab ||
                (kind == 2 && (mx != g_link_hover_x || my != g_link_hover_y)))
                ocg_ui_invalidate();
            g_link_hover_lab = kind == 2;
            g_link_hover_x = mx; g_link_hover_y = my;
            /* One or the other, never both: a reference cannot sit inside a URL,
             * and asking for the cheaper answer only when the first says no
             * keeps the common move (over ordinary text) to one scan. */
            ch = u[0] ? 0 : ocg_transcript_chanref_under(mx, my);
            if (strcmp(u, g_link_hover) || ch != g_chan_hover) {
                memcpy(g_link_hover, u, strlen(u) + 1);
                g_chan_hover = ch;
                if (u[0] || ch) ocg_messagemenu_cursor_want(2);
                else if (had)   ocg_messagemenu_cursor_want(0);
            }
        }
        if (g_sbar_drag) {
            if (ocg_msgtext_sbar_travel() > 0) {
                float off = (float)my - g_sbar_grab - ocg_msgtext_sbar_track_top();
                if (off < 0) off = 0;
                if (off > ocg_msgtext_sbar_travel()) off = ocg_msgtext_sbar_travel();
                ocg_history_scroll_set((1.0f - off / ocg_msgtext_sbar_travel()) * ocg_msgtext_scroll_max());
            }
            ocg_ui_invalidate();
        } else if (ocg_msgtext_selecting()) {
            ocg_transcript_selection_update(mx, my);
            ocg_ui_invalidate();
        } else if (ocg_ui_menu()) {
            /* Pointer inside the flyout: keep it and the parent pill lit — the
             * recompute below would close it the instant the pointer crossed
             * onto the second panel. Repaint for the flyout's own row hover. */
            if (ocg_menu_sub_open() && ocg_draw_in_rect(ocg_menu_sub_panel(), mx, my)) {
                ocg_ui_invalidate();
            } else {
            /* Dropdown-menu hover. */
            int h = -1;
            for (int i = 0; i < ocg_menu_n_mirows(); i++)
                if (ocg_menu_in_view((float)my) && (float)my >= ocg_menu_mirows()[i].top && (float)my < ocg_menu_mirows()[i].bot &&
                    (float)mx >= ocg_menu_x() && (float)mx < ocg_menu_x() + ocg_menu_w()) {
                    /* map row index back to item index for hover highlight */
                    h = i; break;
                }
            /* ocg_menu_hover() indexes mi[]; approximate by matching the row's
             * position among the RECORDABLE kinds (item, status row, sub). */
            int hi = -1;
            if (h >= 0) for (int i = 0, r = 0; i < ocg_menu_n_mi(); i++)
                if (ocg_menu_mi()[i].kind == OCG_MK_ITEM || ocg_menu_mi()[i].kind == OCG_MK_STATUSROW ||
                    ocg_menu_mi()[i].kind == OCG_MK_SUB) {
                    if (r == h) { hi = i; break; }
                    r++;
                }
            /* Hovering the SUB row arms its flyout; hovering a DIFFERENT row
             * closes it; leaving both panels leaves it standing (the flyout
             * persists until another row takes over — the reference behavior). */
            if (h >= 0) {
                if (ocg_menu_mirows()[h].kind == OCG_MK_SUB) {
                    if (ocg_menu_sub_open() != ocg_menu_mirows()[h].cmd) {
                        ocg_menu_sub_open_set(ocg_menu_mirows()[h].cmd);
                        ocg_menu_sub_anchor_top_set(ocg_menu_mirows()[h].top);
                        ocg_ui_invalidate();
                    }
                } else if (ocg_menu_sub_open()) {
                    ocg_menu_submenu_close();
                    ocg_ui_invalidate();
                }
            }
            if (hi != ocg_menu_hover()) { ocg_menu_hover_set(hi); ocg_ui_invalidate(); }
            }
        } else if (ocg_ui_transcript_shell() && (float)mx >= OCG_RAIL_W &&
                   (float)mx < OCG_RAIL_W + OCG_SIDEBAR_W) {
            /* Reveal a header's kebab while the cursor is on its row, as Slack
             * does: there when you look for it, out of the way when you don't. */
            int sec = -1; uint64_t scid = 0;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < ocg_shortcuts_n_rows(); i++)
                    if ((float)my >= ocg_shortcuts_rows()[i].top && (float)my < ocg_shortcuts_rows()[i].bot) {
                        if (ocg_shortcuts_rows()[i].header) sec = ocg_shortcuts_rows()[i].sec;
                        else scid = ocg_shortcuts_rows()[i].cid;
                        break;
                    }
            if (sec != ocg_sidebar_sb_hover_sec()) { ocg_sidebar_sb_hover_sec_set(sec); ocg_ui_invalidate(); }
            if (scid != ocg_sidebar_sb_hover_cid()) { ocg_sidebar_sb_hover_cid_set(scid); ocg_ui_invalidate(); }
        } else {
            uint64_t th = 0;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < ocg_msgtext_n_thumb_hits(); i++)
                    if (ocg_draw_in_rect(ocg_msgtext_thumb_hits()[i].r, mx, my)) { th = ocg_msgtext_thumb_hits()[i].id; break; }
            /* Keep the toolbar up while the cursor is on it, not just on the
             * image — it sits inside the image bounds, so this is only about
             * not flickering at the edges. */
            if (!th) for (int i = 0; i < ocg_msgtext_n_thumb_dl(); i++)
                if (ocg_draw_in_rect(ocg_msgtext_thumb_dl()[i].r, mx, my)) { th = ocg_msgtext_thumb_hover(); break; }
            if (th != ocg_msgtext_thumb_hover()) { ocg_msgtext_thumb_hover_set(th); ocg_ui_invalidate(); }
        }
        if ((float)mx < OCG_RAIL_W) {
            /* Rail hover. */
            int a = -100;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < ocg_sidebar_n_navrows(); i++)
                    if ((float)my >= ocg_sidebar_navrows()[i].top && (float)my < ocg_sidebar_navrows()[i].bot) { a = ocg_sidebar_navrows()[i].act; break; }
            if (a != ocg_sidebar_nav_hover()) { ocg_sidebar_nav_hover_set(a); ocg_ui_invalidate(); }
        } else {
            if (ocg_sidebar_nav_hover() != -100) { ocg_sidebar_nav_hover_set(-100); ocg_ui_invalidate(); }
            /* Clear the section/row hover only when the pointer has LEFT the
             * sidebar — this reset used to run for every mx >= OCG_RAIL_W, which
             * includes the sidebar itself, so the branch above set the hover and
             * this one wiped it in the same message: the kebab could never
             * appear and its click path was dead. */
            if (!(ocg_ui_transcript_shell() && (float)mx >= OCG_RAIL_W &&
                  (float)mx < OCG_RAIL_W + OCG_SIDEBAR_W)) {
                if (ocg_sidebar_sb_hover_sec() != -1) { ocg_sidebar_sb_hover_sec_set(-1); ocg_ui_invalidate(); }
                if (ocg_sidebar_sb_hover_cid())       { ocg_sidebar_sb_hover_cid_set(0);  ocg_ui_invalidate(); }
            }
            int r = (ocg_ui_any_overlay(ocg_ui_model()) || ocg_ui_pointer_blocked() || !ocg_ui_transcript_shell())
                        ? -1 : ocg_transcript_msgrow_at(mx, my);
            uint64_t h = r >= 0 ? ocg_history_msgrows()[r].mid : 0;
            if (h != ocg_msgtext_hover_mid()) { ocg_msgtext_hover_mid_set(h); ocg_ui_invalidate(); }
            /* Activity / Later row hover. */
            uint64_t lh = 0;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < ocg_activity_n_listrows(); i++)
                    if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, (float)mx, (float)my)) { lh = ocg_activity_listrows()[i].mid; break; }
            if (lh != ocg_activity_listrow_hover()) { ocg_activity_listrow_hover_set(lh); ocg_ui_invalidate(); }
            /* DMs-index row hover. */
            uint64_t dh = 0;
            if (!ocg_ui_pointer_blocked()) {
                for (int i = 0; i < ocg_sidebar_n_dmrows(); i++)
                    if (ocg_draw_in_rect(ocg_sidebar_dmrows()[i].r, (float)mx, (float)my)) { dh = ocg_sidebar_dmrows()[i].cid; break; }
            }
            if (dh != ocg_dms_dm_hover()) { ocg_dms_dm_hover_set(dh); ocg_ui_invalidate(); }
            /* Tab strip hover. */
            int th2 = -1;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < OCG_TAB_COUNT; i++)
                    if (ocg_draw_in_rect(ocg_header_tab_r()[i], (float)mx, (float)my)) { th2 = i; break; }
            if (th2 != ocg_header_tab_hover()) { ocg_header_tab_hover_set(th2); ocg_ui_invalidate(); }
            /* Files-list row hover. */
            uint64_t fh = 0;
            if (!ocg_ui_pointer_blocked()) {
                const oca_model *fm = ocg_ui_model();
                for (int i = 0; i < ocg_files_n_filerows() && fm; i++)
                    if (ocg_draw_in_rect(ocg_files_filerows()[i].row, (float)mx, (float)my) &&
                        (size_t)ocg_files_filerows()[i].ix < fm->n_files) {
                        fh = fm->files[ocg_files_filerows()[i].ix].id; break;
                    }
            }
            if (fh != ocg_files_hover_filerow()) { ocg_files_hover_filerow_set(fh); ocg_ui_invalidate(); }
            /* Pins-overlay row hover, so a row reads as the clickable thing it is. */
            uint64_t ph = 0;
            if (!ocg_ui_pointer_blocked())
                for (int i = 0; i < ocg_thread_n_pinrows(); i++)
                    if (ocg_draw_in_rect(ocg_thread_pinrows()[i].row, (float)mx, (float)my)) { ph = ocg_thread_pinrows()[i].mid; break; }
            if (ph != ocg_thread_hover_pinrow()) { ocg_thread_hover_pinrow_set(ph); ocg_ui_invalidate(); }
        }
        return 0;
}

static int on_lbutton_up(ocg_window *hwnd, int mx, int my) {
    if (ocg_calls_draw_up()) return 0;
    if (g_side_drag) {                              /* the width chosen: kept */
        g_side_drag = 0;
        SDL_CaptureMouse(false);
        ocg_ui_sidebar_save();
        ocg_ui_invalidate();
        return 0;
    }
    if (ocg_split_release()) { ocg_composer_layout_composer(hwnd); ocg_ui_invalidate(); return 0; }
    if (ocg_field_fields_mouse(2, (float)mx, (float)my)) { ocg_ui_invalidate(); return 0; }
        if (ocg_composer_dict_hold() == OCG_DH_MOUSE) { ocg_composer_dict_ptt_up(hwnd, OCG_DH_MOUSE); return 0; }
        if (ocg_composer_ed_dragging()) { ocg_composer_ed_mouse_up(); ocg_ui_invalidate(); return 0; }
        if (g_sbar_drag) { g_sbar_drag = 0; SDL_CaptureMouse(false); ocg_ui_invalidate(); }
        else if (ocg_msgtext_selecting()) {
            ocg_transcript_selection_end();
            /* Open only if this was a CLICK and not a drag — ocg_transcript_selection_end()
             * clears ocg_msgtext_has_sel() when the anchor and the focus are the same spot,
             * so that flag is exactly the question "did the pointer move". And
             * only if the release is over the same address as the press, which
             * is how every other application lets you change your mind by
             * sliding off the link before letting go. */
            if (!ocg_msgtext_has_sel() && g_link_down[0]) {
                char up[sizeof g_link_down];
                int kind = ocg_transcript_link_under(mx, my, up, sizeof up);
                if (kind && !strcmp(up, g_link_down)) {
                    if (kind == 2) ocg_transcript_link_open_labelled(hwnd, g_link_down);
                    else           ocg_transcript_link_open(g_link_down);
                }
            } else if (!ocg_msgtext_has_sel() && g_chan_down) {
                if (ocg_transcript_chanref_under(mx, my) == g_chan_down) ocg_ui_select_channel(g_chan_down);
            }
            ocg_ui_invalidate();
        }
        g_link_down[0] = 0; g_chan_down = 0;
        return 0;
    /* No cursor handling here: SDL owns the pointer over the client area, so
     * the app's cursor choice is pushed through SDL_SetCursor from the hover
     * machine instead — ocg_messagemenu_cursor_want(), called from on_mouse_move. */
}

static int on_key_down(ocg_window *hwnd, int wp) {
    if (!ocg_ui_modal_open() && !ocg_ui_pal_open() && ocg_tour_key(wp)) return 0;   /* the tour: Enter on, Esc skips */
    /* The sign-in card with no field to hold the keys -- the step after the
     * address, or the wait for the browser -- still takes its own: Enter goes
     * on, Esc goes back or cancels, and Ctrl+C copies the link it waits on. */
    if (ocg_ui_view() == OCG_VIEW_SIGNIN && !ocg_ui_modal_open() && !ocg_field_focus()) {
        if (wp == 'C' && ocg_ui_mod_down(OCG_KEY_CONTROL) && ocg_workspaces_si_connecting() && ocg_workspaces_si_browser()) {
            ocg_workspaces_signin_copy_link(); ocg_ui_invalidate(); return 0;
        }
        if ((wp == OCG_KEY_RETURN || wp == OCG_KEY_ESCAPE) &&
            ocg_workspaces_si_key(NULL, wp, ocg_ui_mod_down(OCG_KEY_CONTROL), ocg_ui_mod_down(OCG_KEY_SHIFT))) {
            ocg_ui_invalidate(); return 0;
        }
    }
        /* The paste chooser takes its keys first: it is the question open at
         * the caret, and Esc there pastes nothing rather than closing a pane. */
        if (ocg_composer_pastechoice_key(hwnd, wp)) { ocg_ui_invalidate(); return 0; }
        /* Ctrl+C copies the TRANSCRIPT selection — but only when there is one,
         * and only unshifted. It used to claim the key outright, which meant
         * ocg_transcript_copy_selection() returned having done nothing and the composer's own
         * Ctrl+C never ran: selecting text in the message box and copying it put
         * nothing on the clipboard, silently, because the transcript's handler
         * had already answered for it. Found by trying it, not by
         * reading it, and it is the same claim that swallowed the formatting toolbar's
         * Ctrl+Shift+C. Falling through is what makes the field's copy reachable
         * at all. */
        if (wp == 'C' && ocg_ui_mod_down(OCG_KEY_CONTROL) && !ocg_ui_mod_down(OCG_KEY_SHIFT) && ocg_msgtext_has_sel()) {
            ocg_transcript_copy_selection(hwnd); return 0;
        }
        if (OCG_VM_UP() && ocg_composer_vm_key(hwnd, wp)) { ocg_ui_invalidate(); return 0; }
        if (wp == OCG_KEY_ESCAPE && ocg_ui_lightbox()) { ocg_ui_lightbox_set(0); ocg_ui_invalidate(); return 0; }
        if (ocg_ui_lightbox() && ocg_lightbox_pdf_key(wp)) return 0;
        if (ocg_ui_lightbox() && (wp == OCG_KEY_LEFT || wp == OCG_KEY_RIGHT)) { ocg_lightbox_lb_step(wp == OCG_KEY_LEFT ? -1 : +1); return 0; }
        if (ocg_ui_lightbox() && wp == OCG_KEY_RETURN) { ocg_lightbox_lb_play(hwnd); ocg_ui_invalidate(); return 0; }
        /* Esc pops the context pane back to the member list before it reaches
         * the middle column's overlays — the pane is what you just opened. Not
         * under a modal: the card is over the pane, and Esc is the card's
         * (ocg_dispatch_modal_key, below). With a form's select or check holding the
         * keyboard, no ocg_field claims Esc first, and it popped the profile pane
         * behind Edit profile while the card stayed open. */
        if (wp == OCG_KEY_ESCAPE && ocg_ui_rp_mode() != OCG_RP_MEMBERS && !ocg_ui_modal_open()) {
            if (ocg_appviews_escape()) { ocg_ui_invalidate(); return 0; }   /* a modal: closed, as Cancel */
            ocg_ui_rp_pop(); ocg_ui_invalidate(); return 0;
        }
        if (wp == OCG_KEY_ESCAPE && ocg_menu_sub_open()) { ocg_menu_submenu_close(); ocg_ui_invalidate(); return 0; }
        if (wp == OCG_KEY_ESCAPE && ocg_ui_menu()) { ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1); ocg_ui_invalidate(); return 0; }
        if (wp == OCG_KEY_ESCAPE && ocg_sidebar_sel_n() && !ocg_ui_modal_open()) { ocg_sidebar_sel_clear(); ocg_ui_invalidate(); return 0; }
        /* Esc and Enter both go to ocg_dispatch_modal_key, so cancel-vs-commit is decided in
         * one place rather than by whichever handler saw the key first. */
        if (ocg_wsmgr_key(hwnd, wp)) { ocg_ui_invalidate(); return 0; }
        if (ocg_ui_chprops_open() && !ocg_ui_form_open() && !ocg_ui_confirm_open() && ocg_chprops_key(hwnd, wp)) { ocg_ui_invalidate(); return 0; }
        if (ocg_ui_modal_open() && (wp == OCG_KEY_ESCAPE || wp == OCG_KEY_RETURN) && ocg_dispatch_modal_key(hwnd, wp)) {
            ocg_ui_invalidate(); return 0;
        }
        if (wp == OCG_KEY_ESCAPE && ocg_ui_more_open()) { ocg_ui_more_open_set(0); ocg_ui_invalidate(); return 0; }
        if (wp == OCG_KEY_ESCAPE && ocg_msgtext_has_sel()) { ocg_msgtext_has_sel_set(0); ocg_ui_invalidate(); return 0; }
        if (ocg_admin_emoji_admin_key(hwnd, wp)) { ocg_ui_invalidate(); return 0; }
        if (ocg_admin_audit_key(hwnd, wp)) { ocg_ui_invalidate(); return 0; }
        /* The composer LAST among the specific cases and before the shell's
         * fall-through: the overlays above own Esc while they are open, and the
         * ocg_field owns every other key while it has focus. The ocg_field is not a
         * child window — the main window's key events are its keys — so this
         * is where they arrive. */
        if (ocg_composer_ed_key(hwnd, wp)) return 0;
        /* Ctrl+/, Ctrl+F, Ctrl+K, Alt+arrows and F6 are handled in on_event
         * (SHORTCUTS / ocg_shortcuts_accel_dispatch), not here: a shortcut here would only
         * fire when no ocg_field has focus. */
        return 0;
}

/* A UIA client pressed something (REQ-290). It arrived on an RPC thread and
 * was posted here, so every rect, menu and model pointer this touches belongs
 * to the thread now running it. Each case ends in the SAME call the mouse
 * path makes. */
static void on_event(const SDL_Event *e);

/* A press at the centre of `r` (scene DIPs), through the pointer's own path:
 * what a drawn control does when a screen reader invokes it. */
static void press_rect(ocg_rectf r) {
    float d = ocg_draw_win() ? SDL_GetWindowPixelDensity(ocg_draw_win()) : 1.0f;
    if (d <= 0) d = 1.0f;
    float x = (float)OCG_PX((r.left + r.right) / 2) / d, y = (float)OCG_PXY((r.top + r.bottom) / 2) / d;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.windowID = SDL_GetWindowID(ocg_draw_win());
    e.motion.x = x; e.motion.y = y;
    on_event(&e);
    memset(&e, 0, sizeof e);
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    e.button.windowID = SDL_GetWindowID(ocg_draw_win());
    e.button.button = SDL_BUTTON_LEFT; e.button.down = 1; e.button.clicks = 1;
    e.button.x = x; e.button.y = y;
    on_event(&e);
    e.type = SDL_EVENT_MOUSE_BUTTON_UP; e.button.down = 0;
    on_event(&e);
}

static int on_a11y_invoke(ocg_window *hwnd, uint64_t tok) {
        int kind = (int)(tok >> 56);
        uint64_t arg = tok & 0x00FFFFFFFFFFFFFFull;
        switch (kind) {
        case OCG_AT_MENUSUB:
            if (ocg_ui_menu()) { ocg_menu_sub_open_cmd(-(int)arg); ocg_ui_invalidate(); }
            break;
        case OCG_AT_DRAWN: {
            const ocg_draw_drawn *c = ocg_draw_control_at((int)arg, NULL);
            if (c) press_rect(c->r);
            break;
        }
        case OCG_AT_VIEW: {
            int act = (int)arg - 1000;
            /* The rail's menus open as a click on them opens them. */
            if (act == OCG_NAV_MORE) { ocg_ui_more_open_set(!ocg_ui_more_open()); }
            else if (act == OCG_NAV_SWITCHER) ocg_workspaces_open_switcher(hwnd);
            else if (act == OCG_NAV_NEW)      ocg_dispatch_open_new_menu(hwnd);
            else if (act == OCG_NAV_PROFILE)  ocg_dispatch_open_profile_menu(hwnd);
            else if (act >= 0 && act < OCG_VIEW_COUNT) {
                ocg_ui_close_overlays();
                /* Where a click on the rail goes, by the same road: it is what
                 * asks Files, Activity and Later for their rows, and leaves
                 * Admin's panes as a click does. */
                ocg_dispatch_view_go(hwnd, act);
                if (act == OCG_VIEW_THREADS)  oca_client_list_threads(ocg_ui_client(),
                                              ocg_thread_threads_unread() ? OCW_THREADF_UNREAD : OCW_THREADF_ALL);
                if (act == OCG_VIEW_DIRECTORY) oca_client_list_users(ocg_ui_client());
            }
            break;
        }
        case OCG_AT_CONV:
            /* As a click on the row: out of whatever pane is open (Threads,
             * People, Drafts, New message, its draft kept) into the
             * conversation, the current one included. Leaving only New message
             * selected the channel behind Drafts or Threads and showed nothing:
             * a dead invoke for anyone not using a mouse. */
            if (arg != ocg_ui_sel()) ocg_ui_select_channel(arg);
            if (!ocg_ui_transcript_shell()) { ocg_ui_view_set(OCG_VIEW_HOME); ocg_composer_layout_composer(hwnd); }
            break;
        case OCG_AT_MENU:
            /* An a11y invoke of a menu row acts like the click: the menu (and
             * its flyout) close BEFORE the command runs, or the command's own
             * surface opens underneath a stale panel. */
            {
                /* Through the menu's OWN dispatcher, as the click is. Sending every
                 * row to ocg_dispatch_menu_dispatch ran a context menu's number as a global
                 * command: its numbers are its own, so an automation "Edit" on a
                 * message was not Edit at all, and send-later's custom time did
                 * nothing. */
                int kind = ocg_ui_menu();
                if (ocg_ui_menu()) { ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1); ocg_menu_submenu_close(); }
                ocg_dispatch_menu_run_kind(hwnd, kind, (int)arg);
            }
            break;
        case OCG_AT_SEND:      ocg_composer_send(); break;
        case OCG_AT_ALSO:      ocg_composer_also_chan_set(!ocg_composer_also_chan()); break;
        case OCG_AT_NMTO:      ocg_composer_nm_to_focus_set(1); ocg_composer_tgt_rebuild(); break;
        case OCG_AT_NMBODY:    ocg_composer_nm_to_focus_set(0); ocg_composer_ed_focus(hwnd); break;
        case OCG_AT_NMCHIP:
            if ((int)arg < ocg_composer_n_tgt_chip()) {
                for (int k = (int)arg; k + 1 < ocg_composer_n_tgt_chip(); k++) ocg_composer_tgt_chip()[k] = ocg_composer_tgt_chip()[k + 1];
                ocg_composer_n_tgt_chip_set(ocg_composer_n_tgt_chip() - 1); ocg_composer_tgt_touch(); ocg_composer_tgt_rebuild();
            }
            break;
        case OCG_AT_NMPICK:    ocg_composer_tgt_accept((int)arg); break;
        case OCG_AT_GRPTO:
            if (ocg_composer_tgt_host() == OCG_TGT_HOST_GROUP)        { ocg_composer_grp_pick_focus_set(1); ocg_composer_tgt_rebuild(); }
            else if (ocg_composer_tgt_host() == OCG_TGT_HOST_CHANNEL) { ocg_composer_chan_pick_focus_set(1); ocg_composer_tgt_rebuild(); }
            break;
        case OCG_AT_GRPCHIP:
            if (ocg_composer_tgt_host() != OCG_TGT_HOST_NEWMSG && (int)arg < ocg_composer_n_tgt_chip()) {
                for (int k = (int)arg; k + 1 < ocg_composer_n_tgt_chip(); k++) ocg_composer_tgt_chip()[k] = ocg_composer_tgt_chip()[k + 1];
                ocg_composer_n_tgt_chip_set(ocg_composer_n_tgt_chip() - 1); ocg_composer_tgt_rebuild();
            }
            break;
        case OCG_AT_GRPPICK:   if (ocg_composer_tgt_host() != OCG_TGT_HOST_NEWMSG) ocg_composer_tgt_accept((int)arg); break;
        case OCG_AT_GRPADD:    /* as the click: nobody chosen is said, not passed over in silence */
            if (!(ocg_composer_tgt_host() == OCG_TGT_HOST_CHANNEL ? ocg_composer_chan_pick_commit() : ocg_composer_grp_pick_commit()))
                ocg_feedback_confirm("Choose who to add first.");
            break;
        case OCG_AT_ADDPPL:    if (ocg_ui_sel()) ocg_members_open(hwnd, ocg_ui_sel(), 1); break;
        case OCG_AT_HIST:
            if (arg == 2) ocg_history_recent_menu_open(ocg_header_hist_list_btn().left, 4);   /* History */
            else ocg_history_hist_go(arg ? 1 : -1);
            break;
        case OCG_AT_GRPPLUS:   if (ocg_ui_sel() && ocg_ui_model()) ocg_admin_channel_group_pick(hwnd, ocg_ui_model(), ocg_ui_sel(), 1); break;
        case OCG_AT_MEMADDPPL: if (ocg_ui_sel()) ocg_members_open(hwnd, ocg_ui_sel(), 1); break;
        case OCG_AT_VIDEO:     ocg_composer_vm_command(hwnd, (int)arg); break;
        case OCG_AT_VOICE:
            if (arg == 1) ocg_composer_dict_freetalk_toggle(hwnd);
            else if (ocg_composer_dict_hold() == OCG_DH_INVOKE) ocg_composer_dict_ptt_up(hwnd, OCG_DH_INVOKE);
            else ocg_composer_dict_ptt_down(hwnd, OCG_DH_INVOKE);
            break;
        case OCG_AT_DTAB:      if ((int)arg >= 0 && (int)arg < OCG_DTAB_COUNT) dtab_choose((int)arg); break;
        case OCG_AT_FMORE: if (ocg_ui_client()) oca_client_list_files_more(ocg_ui_client()); break;
        case OCG_AT_FTRAY: ocg_composer_ftray_remove(hwnd, (int)arg); break;
        case OCG_AT_FTRAY_ALT: ocg_composer_ftray_describe(hwnd, (int)arg); break;
        case OCG_AT_HOVERREACT:
            if ((int)arg < ocg_msgtext_n_hrx() && ocg_msgtext_hrx_mid() && ocg_ui_client())
                oca_client_react(ocg_ui_client(), ocg_ui_sel(), ocg_msgtext_hrx_mid(), ocg_msgtext_hrx()[arg].emoji,
                                ocg_msgtext_hrx()[arg].mine ? OCW_REACT_REMOVE : OCW_REACT_ADD);
            break;
        case OCG_AT_POLLOPT:
            if ((int)arg < ocg_msgtext_n_pollhits()) ocg_transcript_poll_toggle(ocg_msgtext_pollhits()[arg].mid, ocg_msgtext_pollhits()[arg].idx);
            break;
        case OCG_AT_POLLWHO:
            if ((int)arg < ocg_msgtext_n_pollwho()) ocg_thread_poll_voters_open(ocg_msgtext_pollwho()[arg].mid);
            break;
        case OCG_AT_POLLEDIT:
            if ((int)arg < ocg_msgtext_n_polledit())
                ocg_composer_poll_compose_open(hwnd, ocg_ui_msg_channel_of(ocg_msgtext_polledit()[arg].mid), ocg_msgtext_polledit()[arg].mid);
            break;
        case OCG_AT_TABLEED:
            /* The same path a click takes, at the control's recorded centre. */
            if (ocg_ui_te_open()) {
                ocg_rectf r = ocg_composer_te_control_rect(arg);
                if (r.right > r.left) ocg_composer_te_click(hwnd, (int)((r.left + r.right) / 2), (int)((r.top + r.bottom) / 2));
            }
            break;
        case OCG_AT_CTABLE:
            if (ocg_composer_ed_tab_reserved((ocg_wch)(OCG_ED_TAB_BASE + arg / 2))) {
                ocg_wch ch = (ocg_wch)(OCG_ED_TAB_BASE + arg / 2);
                if (arg & 1) ocg_composer_ed_card_remove(hwnd, ch); else ocg_composer_te_open(hwnd, ch);
            }
            break;
        case OCG_AT_PASTECHOICE: ocg_composer_pastechoice_pick(hwnd, (int)arg); break;
        case OCG_AT_SPOILER:
            if ((int)arg < ocg_msgtext_n_splhits()) { ocg_msgtext_spoiler_toggle(ocg_msgtext_splhits()[arg].mid, ocg_msgtext_splhits()[arg].k); ocg_ui_invalidate(); }
            break;
        case OCG_AT_MORE:
            if ((int)arg < ocg_msgtext_n_morehits()) morehit_open((int)arg);
            break;
        case OCG_AT_POLLCOMP:
            /* The same path a click takes, at the control's recorded centre. */
            if (ocg_ui_pc_open()) {
                ocg_rectf r = ocg_composer_pc_control_rect(arg);
                if (r.right > r.left) ocg_composer_poll_compose_click(hwnd, (int)((r.left + r.right) / 2), (int)((r.top + r.bottom) / 2));
            }
            break;
        case OCG_AT_REACTCHIP: {
            const oca_model *rm = ocg_ui_model();
            if ((int)arg < ocg_reactions_n_rxn_chip() && rm && rm->reactlist_open && ocg_ui_client()) {
                oca_client_react(ocg_ui_client(), ocg_ui_sel(), rm->reactlist_message, ocg_reactions_rxn_chip()[arg].emoji,
                                ocg_reactions_rxn_chip()[arg].mine ? OCW_REACT_REMOVE : OCW_REACT_ADD);
                oca_client_list_reactions(ocg_ui_client(), ocg_ui_sel(), rm->reactlist_message);
            }
            break;
        }
        case OCG_AT_DRAFTROW:
        case OCG_AT_DRAFTDEL:
            if ((int)arg < ocg_activity_n_listrows() && ocg_ui_view() == OCG_VIEW_DRAFTS && ocg_thread_dtab() == OCG_DTAB_DRAFTS) {
                ocg_dispatch_dmenu_cid_set(ocg_activity_listrows()[arg].cid);
                ocg_dispatch_dmenu_root_set(ocg_activity_listrows()[arg].root);
                ocg_dispatch_dmenu_did_set(ocg_activity_listrows()[arg].did);
                ocg_ui_command(hwnd, kind == OCG_AT_DRAFTDEL ? DRAFT_CMD_DELETE : DRAFT_CMD_OPEN);
            }
            break;
        case OCG_AT_ACTFILTER: {
            if (arg >= OCG_ACTIVITY_FROM_TOKEN) { ocg_activity_act_from_set((int)(arg - OCG_ACTIVITY_FROM_TOKEN)); break; }
            uint8_t was = ocg_activity_act_wire_filter();
            ocg_activity_act_filter_set((int)arg);
            if (ocg_activity_act_wire_filter() != was) oca_client_list_activity(ocg_ui_client(), ocg_activity_act_wire_filter());
            break;
        }
        case OCG_AT_THREAD: {
            const oca_model *tm = ocg_ui_model();
            uint64_t cid = 0;
            for (size_t i = 0; tm && i < tm->n_threads; i++)
                if (tm->threads[i].root_id == arg) { cid = tm->threads[i].channel_id; break; }
            if (cid) {
                oca_client_mark_thread_read(ocg_ui_client(), arg, 0);
                ocg_ui_select_channel(cid);
                ocg_ui_view_set(OCG_VIEW_HOME);
                oca_client_open_thread(ocg_ui_client(), cid, arg);
            }
            break;
        }
        case OCG_AT_PEOPLE:    ocg_members_profile_open(arg); break;
        case OCG_AT_MODALBTN:
            if ((int)arg < ocg_modal_n_modal_btns()) {
                int cmd = ocg_modal_btns()[arg].cmd;
                if (cmd == OCG_MODAL_OK)          ocg_ui_modal_finish(1);
                else if (cmd == OCG_MODAL_CANCEL) ocg_ui_modal_finish(0);
                else                          ocg_ui_command(hwnd, cmd);
            }
            break;
        case OCG_AT_BANNER:
            if (ocg_header_banner_on() && ocg_header_banner_action() == OCG_FBA_RETRY && ocg_ui_client())
                oca_client_reconnect(ocg_ui_client());
            break;
        case OCG_AT_TOAST: {
            uint32_t tid = (uint32_t)(arg / 2);
            const ocp_fb_toast *t = ocp_fb_find(ocg_feedback_fb(), tid);
            if (t && (arg & 1)) ocp_fb_dismiss(ocg_feedback_fb(), tid);
            else if (t) { int act = t->action_id; ocp_fb_dismiss(ocg_feedback_fb(), tid); ocg_ui_toast_action_run(act); }
            break;
        }
        case OCG_AT_ADMTAB:
            if (ocg_ui_view() == OCG_VIEW_ADMIN && (int)arg < OCG_ADM_COUNT) ocg_admin_select((int)arg);
            break;
        case OCG_AT_EMOJIDEL:
            if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_EMOJI && (int)arg < ocg_admin_n_emojirows())
                ocg_admin_emoji_delete_ask(hwnd, ocg_admin_emojirows()[arg].name);
            break;
        case OCG_AT_EMOJIREN:
            if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_EMOJI && (int)arg < ocg_admin_n_emojiren())
                ocg_admin_emoji_rename_ask(hwnd, ocg_admin_emojiren()[arg].name);
            break;
        case OCG_AT_EMOJIFIND:
            if (ocg_field_efind() && ocg_field_efind()->visible) ocg_field_focus_set(ocg_field_efind());
            break;
        case OCG_AT_PICKMANAGE:
            if (ocg_ui_pick_open()) ocg_admin_emoji_manage_open(hwnd);
            break;
        case OCG_AT_PREVIEW:
            if (ocg_ui_view() != OCG_VIEW_NEWMSG && ocg_ui_sel()) ocg_composer_preview_set(hwnd, !ocg_draw_preview());
            break;
        case OCG_AT_ALERTACK:
            if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_ALERTS && (int)arg < ocg_admin_n_alertrows() && ocg_ui_client())
                oca_client_srvalert_ack(ocg_ui_client(), ocg_admin_alertrows()[arg].id);
            break;
        case OCG_AT_AGENTBTN:
            if (((ocg_ui_view() == OCG_VIEW_ADMIN && (ocg_emoji_adm_tab() == OCG_ADM_AGENTS || ocg_emoji_adm_tab() == OCG_ADM_CONNECTIONS)) ||
                 (ocg_ui_prefs_open() && ocg_prefs_pref_cat() == OCG_PC_AICLIENTS)) && (int)arg < ocg_draw_n_agtbtns())
                ocg_admin_agents_press(hwnd, ocg_draw_agtbtns()[arg].kind, ocg_draw_agtbtns()[arg].id);
            break;
        case OCG_AT_PREFCAT:
            if (ocg_ui_prefs_open() && arg < OCG_PC_COUNT) { ocg_prefs_pref_cat_select((int)arg); ocg_ui_invalidate(); }
            break;
        case OCG_AT_PREFCHOICE:
            /* Only a choice the shown category has on screen, as a click could
             * reach it: the token outlives the frame that published it. */
            if (ocg_ui_prefs_open())
                for (int i = 0; i < ocg_prefs_n_pref_hits(); i++)
                    if ((uint64_t)ocg_prefs_pref_hits()[i].row * 256u + (uint64_t)ocg_prefs_pref_hits()[i].val == arg &&
                        ocg_prefs_pref_hits()[i].r.right > ocg_prefs_pref_hits()[i].r.left) {
                        ocg_prefs_pref_choose(hwnd, ocg_prefs_pref_hits()[i].row, ocg_prefs_pref_hits()[i].val);
                        ocg_ui_invalidate();
                        break;
                    }
            break;
        case OCG_AT_APPBTN:
            if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_APPS && (int)arg < ocg_apps_n_btns())
                ocg_apps_press(hwnd, ocg_apps_btns()[arg].kind, ocg_apps_btns()[arg].id);
            break;
        case OCG_AT_WEBHOOKBTN:
            if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_WEBHOOKS && (int)arg < ocg_admin_n_whbtns())
                ocg_admin_webhooks_press(hwnd, ocg_admin_whbtns()[arg].kind, ocg_admin_whbtns()[arg].id);
            break;
        case OCG_AT_SUMITEM:
            if (ocg_ui_show_members() && ocg_ui_rp_mode() == OCG_RP_SUMMARY)
                for (int i = 0; i < ocg_summary_n_sumhits(); i++)
                    if ((arg == 200000 && ocg_summary_sumhits()[i].kind == OCG_SH_RETRY) ||
                        (arg == 200001 && ocg_summary_sumhits()[i].kind == OCG_SH_NOTIFY) ||
                        (arg == 200002 && ocg_summary_sumhits()[i].kind == OCG_SH_CANCEL) ||
                        (arg >= 100000 && arg < 200000 && ocg_summary_sumhits()[i].kind == OCG_SH_TOGGLE &&
                         (uint64_t)ocg_summary_sumhits()[i].topic == arg - 100000) ||
                        (arg < 100000 && ocg_summary_sumhits()[i].kind == OCG_SH_CITE && (uint64_t)ocg_summary_sumhits()[i].num == arg)) {
                        ocg_summary_hit_run(hwnd, i);
                        break;
                    }
            break;
        case OCG_AT_WSMGR:
            if (ocg_ui_wsmgr_open() && (int)arg < ocg_wsmgr_n_wsmgr_hits())
                ocg_wsmgr_act(hwnd, ocg_wsmgr_hits()[arg].row, ocg_wsmgr_hits()[arg].act);
            break;
        case OCG_AT_FMT:       ocg_composer_ed_format((int)arg); break;
        case OCG_AT_EMOJI:     ocg_ui_picker_open(hwnd, 0); break;
        case OCG_AT_STATUSEMOJI:
            if (ocg_ui_status_open()) ocg_emoji_picker_open_status(hwnd, ocg_status_emoji_btn());
            break;
        case OCG_AT_STATUSSUGG:
            if (ocg_ui_status_open() && (int)arg < ocg_status_n_status_suggs()) {
                snprintf(ocg_status_emoji(), OCG_STATUS_EMOJI_CAP, "%s",
                         ocg_status_suggs()[arg].emoji);
                if (ocg_field_status_edit()) ocg_field_set(ocg_field_status_edit(), ocg_status_suggs()[arg].text);
                ocg_status_clear_set(ocg_status_suggs()[arg].clear);
                ocg_ui_invalidate();
            }
            break;
        case OCG_AT_STATUSCHIP:
            if (ocg_ui_status_open() && (int)arg < 5) {
                ocg_status_clear_set((int)arg);
                ocg_ui_invalidate();
            }
            break;
        case OCG_AT_RXSHOW:
            ocg_reactions_rx_reveal((int)arg);
            ocg_ui_invalidate();
            break;
        case OCG_AT_THRDATE: {
            const oca_model *tm = ocg_ui_model();
            if (tm && tm->thread_open)
                ocg_jumpcal_jump_menu_open(hwnd, tm->thread_channel, tm->thread_parent,
                               ocg_thread_thr_date_btn().right - 200, ocg_thread_thr_date_btn().bottom + 4);
            break;
        }
        case OCG_AT_JUMPCAL:
            /* The same path a click takes, at the control's recorded centre. */
            if (ocg_ui_jc_open()) {
                ocg_rectf r = arg == 1 ? ocg_jumpcal_jc_prev() : arg == 2 ? ocg_jumpcal_jc_next() : ocg_draw_rf(0, 0, 0, 0);
                for (int i = 0; arg > 2 && i < ocg_jumpcal_n_jc_days(); i++)
                    if ((uint64_t)(ocg_jumpcal_jc_days()[i].y * 10000 + (ocg_jumpcal_jc_days()[i].m + 1) * 100 + ocg_jumpcal_jc_days()[i].d) == arg)
                        r = ocg_jumpcal_jc_days()[i].r;
                if (r.right > r.left) ocg_jumpcal_click(hwnd, (int)((r.left + r.right) / 2), (int)((r.top + r.bottom) / 2));
            }
            break;
        case OCG_AT_SUMCAL:
            /* The same path a click takes, at the control's recorded centre. */
            if (ocg_ui_sr_open()) {
                ocg_rectf r = arg == 1 ? ocg_summary_sr_prev() : arg == 2 ? ocg_summary_sr_next() : ocg_draw_rf(0, 0, 0, 0);
                for (int i = 0; arg > 2 && i < ocg_summary_n_sr_days(); i++)
                    if ((uint64_t)(ocg_summary_sr_days()[i].y * 10000 + (ocg_summary_sr_days()[i].m + 1) * 100 + ocg_summary_sr_days()[i].d) == arg)
                        r = ocg_summary_sr_days()[i].r;
                if (r.right > r.left) ocg_summary_sumrange_click(hwnd, (int)((r.left + r.right) / 2), (int)((r.top + r.bottom) / 2));
            }
            break;
        case OCG_AT_SCHED:
            /* The same path a click takes, at the control's recorded centre. */
            if (ocg_ui_sch_open()) {
                ocg_rectf r = ocg_draw_rf(0, 0, 0, 0);
                if (arg == 1) r = ocg_composer_sch_prev();
                else if (arg == 2) r = ocg_composer_sch_next();
                else if (arg >= 10000 && arg < 10000 + 1440) {
                    for (int i = 0; i < ocg_composer_n_sch_times(); i++)
                        if ((uint64_t)(10000 + ocg_composer_sch_times()[i].min) == arg) r = ocg_composer_sch_times()[i].r;
                } else {
                    for (int i = 0; i < ocg_composer_n_sch_days(); i++)
                        if ((uint64_t)(ocg_composer_sch_days()[i].y * 10000 + (ocg_composer_sch_days()[i].m + 1) * 100 + ocg_composer_sch_days()[i].d) == arg)
                            r = ocg_composer_sch_days()[i].r;
                }
                if (r.right > r.left)
                    ocg_composer_sched_custom_click(hwnd, (int)((r.left + r.right) / 2), (int)((r.top + r.bottom) / 2));
            }
            break;
        case OCG_AT_TOPSEARCH: ocg_search_open(hwnd); break;
        case OCG_AT_TOPCLEAR:  ocg_header_topbar_clear(hwnd); break;
        case OCG_AT_TOPHELP:   ocg_header_topbar_help_open(); break;
        case OCG_AT_SFILTER:   if (arg < OCG_SF_N) ocg_search_sf_activate(hwnd, (int)arg); break;
        case OCG_AT_NAVPREF:
            if (ocg_ui_prefs_open()) ocg_prefs_nav_pref_act((int)(arg / 4), (int)(arg % 4));
            break;
        case OCG_AT_QUICKSLOT:
            if (ocg_ui_prefs_open()) {
                if (arg >= 100 && arg < 100 + OCG_QUICK_SLOTS) {
                    if (ocg_reactions_quick_slots_filled() > 1) ocg_reactions_quick_slot_set((int)arg - 100, "");
                } else if (arg < OCG_QUICK_SLOTS) {
                    ocg_emoji_picker_open_quick(hwnd, (int)arg, ocg_prefs_quick_tile()[arg]);
                }
                ocg_ui_invalidate();
            }
            break;
        case OCG_AT_FORMSIDE:
            if (arg == 2) {                            /* the action beside a field, as its click */
                if (ocg_ui_form_open() && ocg_modal_form_has_action() && ocg_modal_form_action_field() >= 0 && !ocg_modal_form_action_busy())
                    ocg_modal_form_act(ocg_modal_form_action_field());
                ocg_ui_invalidate();
                break;
            }
            if (ocg_ui_form_open() && ocg_modal_form_side()->on)
                ocg_ui_command(hwnd, arg ? ocg_modal_form_side()->remove_cmd : ocg_modal_form_side()->upload_cmd);
            break;
        case OCG_AT_MENTION:   ocg_composer_ed_focus(hwnd); ocg_composer_ed_insert(u"@"); ocg_composer_ac_rebuild(); break;
        case OCG_AT_TIMEINS:   ocg_composer_time_insert_open(hwnd); break;
        case OCG_AT_SCHEDMENU:
            /* The same menu the chevron opens, built where it is built — a second
             * copy of its items here would be a second thing to keep in step. */
            if (ocg_ui_view() == OCG_VIEW_NEWMSG) {
                if (ocg_composer_n_tgt_chip() && ocg_composer_ed_len())
                    ocg_composer_sched_menu_open((ocg_composer_nm_sched().left + ocg_composer_nm_sched().right) / 2,
                                    (ocg_composer_nm_sched().top + ocg_composer_nm_sched().bottom) / 2);
                else   /* as a click says it: invoked, it said nothing */
                    ocg_composer_hint("Choose who this is for, and write something to send.", 0);
            } else if (ocg_composer_ready() || ocg_composer_named_here())
                ocg_composer_sched_menu_open((ocg_composer_sched_btn().left + ocg_composer_sched_btn().right) / 2,
                                (ocg_composer_sched_btn().top + ocg_composer_sched_btn().bottom) / 2);
            break;
        case OCG_AT_THREADFILTER:
            ocg_thread_threads_unread_set(!ocg_thread_threads_unread());
            oca_client_list_threads(ocg_ui_client(),
                ocg_thread_threads_unread() ? OCW_THREADF_UNREAD : OCW_THREADF_ALL);
            break;
        default: {
            /* A control published with a token nothing above handles (the
             * Files view's filters, its channels, its rows): pressed where it
             * is, as a click on it does, so invoking it is never nothing. */
            for (int i = 0; i < ocg_access_acc_last_n(); i++) {
                const ocg_acc_item *it = &ocg_access_acc_last()[i];
                if (it->invoke != tok || it->r <= it->l) continue;
                float d = ocg_draw_win() ? SDL_GetWindowPixelDensity(ocg_draw_win()) : 1.0f;
                if (d <= 0) d = 1.0f;
                float x = (float)(it->l + it->r) / 2.0f / d, y = (float)(it->t + it->b) / 2.0f / d;
                SDL_Event e;
                memset(&e, 0, sizeof e);
                e.type = SDL_EVENT_MOUSE_MOTION;
                e.motion.windowID = SDL_GetWindowID(ocg_draw_win());
                e.motion.x = x; e.motion.y = y;
                on_event(&e);
                memset(&e, 0, sizeof e);
                e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
                e.button.windowID = SDL_GetWindowID(ocg_draw_win());
                e.button.button = SDL_BUTTON_LEFT; e.button.down = 1; e.button.clicks = 1;
                e.button.x = x; e.button.y = y;
                on_event(&e);
                e.type = SDL_EVENT_MOUSE_BUTTON_UP; e.button.down = 0;
                on_event(&e);
                break;
            }
            break;
        }
        }
        ocg_ui_invalidate();
        return 0;
}

static int on_focus_gained(ocg_window *hwnd) {
        /* The system's reduce-motion setting may have changed while the
         * window was in the background: asked again (REQ-269). */
        ocg_ui_motion_sys_read();
        /* ...and so may its high-contrast setting (REQ-262). */
        ocg_ui_contrast_sys_read();
        /* The window has the keyboard again, so the composer is typeable
         * again. */
        if (ocg_ui_main_is_conversation() && !ocg_ui_window_is_covered()) ocg_composer_ed_focus(hwnd);
        ocg_ui_invalidate();
        return 0;
}

static int on_focus_lost(ocg_window *hwnd) {
        /* The talk key's release goes wherever focus went, so the hold ends
         * here -- a microphone left open behind another app is the one failure
         * push to talk must not have. */
        if (ocg_composer_dict_hold() == OCG_DH_KEY) ocg_composer_dict_ptt_up(hwnd, OCG_DH_KEY);
        /* Whatever you were typing is written now: losing focus is the
         * moment you stopped, and waiting out the debounce risks the app being
         * closed or killed in between. Not while previewing, which sends nothing;
         * it is written when the preview closes. */
        if (ocg_ui_sel() && !ocg_draw_preview()) ocg_composer_draft_flush(ocg_ui_sel());
        /* Losing it to a child, or to another app: the caret must stop drawing, or
         * two carets blink at once and neither is where your keys go. */
        ocg_field_ed_focus_set(0);
        /* And the SYSTEM caret goes with it (ARCH-99) — a caret left behind on a
         * window that no longer has focus is a lie told to every screen reader
         * and magnifier watching it. */
        ocg_composer_ed_caret_kill();
        ocg_composer_ed_mouse_up();
        ocg_ui_invalidate();
        return 0;
}

/* Closing the window HIDES it (REQ-138): a chat client that stops notifying the
 * moment you close it has stopped doing the one thing it is for. Said once, the
 * first time, because an app that vanishes without a word reads as a crash.
 *
 * The window's close box, or Ctrl+Q (ocg_ui_app_quit). Closing quits by default; it
 * hides instead only when Hide to tray is chosen (REQ-138) and there is a tray
 * to come back from. Quitting asks about unsent messages first. */
static int on_close_request(ocg_window *hwnd) {
        /* The draft goes with the window. Before anything below, because a
         * decision you reverse still leaves the draft correct. */
        if (ocg_ui_sel()) ocg_composer_draft_flush(ocg_ui_sel());
        if (ocg_dispatch_geom_capture(hwnd) && g_geom_applied) ocg_prefs_save();
        /* HIDE TO TRAY, when the person chose it (ocg_prefs_pref_close(); the default is
         * to quit, REQ-138). The connection, the clients and every
         * notification then go on running behind the tray icon; quitting is
         * Ctrl+Q or the tray menu. That is the option's reason to exist: a chat
         * client that stops notifying when its window closes has stopped being
         * one.
         *
         * Only when the tray icon actually exists. If Shell_NotifyIcon failed
         * there is nothing to restore the window from, and hiding would leave a
         * process the user cannot reach OR close — so the old quit path stays as
         * the fallback rather than being deleted. */
        if (g_tray_live && !g_quitting && ocg_prefs_pref_close() == OCG_CLOSE_HIDES) {
            SDL_HideWindow(hwnd->sdl);
            if (!ocg_prefs_close_to_tray_told()) {
                ocg_prefs_close_to_tray_told_set(1);
                ocg_prefs_save();
                ocg_notify_plain("OpenChime is still running",
                             "Messages will keep arriving. Open it from the "
                             "notification area, or quit with Ctrl+Q.");
            }
            return 0;
        }
        /* fall through to the quit path */
        {
            /* Across EVERY workspace, not just the visible one: a
             * message stranded in a background workspace is the easiest of all
             * to lose, because you cannot see it. */
            int pending = ocg_ui_client() ? oca_client_outbox_pending(ocg_ui_client()) : 0;
            for (int i = 0; i < ocg_workspaces_n_wss(); i++)
                if (ocg_workspaces_wss()[i].client && ocg_workspaces_wss()[i].client != ocg_ui_client())
                    pending += oca_client_outbox_pending(ocg_workspaces_wss()[i].client);
            /* A New message waiting for its conversation to exist is unsent too.
             * It is not in the outbox -- it has nowhere to go yet -- so it was
             * discarded on quit without a word. */
            if (ocg_composer_nm_pending()) pending++;
            if (pending > 0) {
                char line[320];
                snprintf(line, sizeof line,
                         "%d message%s composed while offline %s not been sent yet.\n\n"
                         "Quitting now will discard %s.",
                         pending, pending == 1 ? "" : "s", pending == 1 ? "has" : "have",
                         pending == 1 ? "it" : "them");
                /* The ONE blocking dialog that stays: the close has to answer
                 * "may I close?" before it returns, and the app's own modal is
                 * non-blocking by design -- it answers on a later click. */
                const SDL_MessageBoxButtonData btns[2] = {
                    { SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Cancel" },
                    { SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Quit" },
                };
                SDL_MessageBoxData mb = { SDL_MESSAGEBOX_WARNING, hwnd->sdl, "Unsent messages", line, 2, btns, NULL };
                int pressed = 0;
                if (!SDL_ShowMessageBox(&mb, &pressed) || pressed != 1)
                    return 0;
            }
        }
        ocg_modal_quit_set(1);
        return 1;
}

/* Another launch of this app handing us what it was asked to open -- a toast
 * click, or a permalink from a browser -- or a toast button's press. Following
 * it here is what makes the second process unnecessary. */
static void on_handoff(ocg_window *hwnd, char *s) {
    char *nl = strchr(s, '\n');
    if (!nl) { free(s); return; }
    *nl = 0;
    const char *kind = s, *payload = nl + 1;
    if (!strcmp(kind, "action")) {
        char pay[1200];
        snprintf(pay, sizeof pay, "%s", payload);
        ocg_ui_toast_action_perform(pay);
    } else if (!strcmp(kind, "url")) {
        char url[512];
        snprintf(url, sizeof url, "%s", payload);
        ocg_field_show_and_focus(hwnd);
        ocg_ui_permalink_follow(hwnd, url);
    } else if (!strcmp(kind, "nav")) {
        /* The browser's Back or Forward, arrived at one of our places. */
        ocg_history_hist_goto_seq((uint32_t)strtoul(payload, NULL, 10));
    }
    free(s);
}

/* The tray icon is a control. Left click shows the window; right click shows
 * it AND opens the app's own menu inside it (ARCH-98 bans the platform's
 * popup menu: it runs its own modal loop, which stops the app's tick). */
static void on_tray(ocg_window *hwnd, int what) {
    if (what == OCG_TRAY_CLICK) {
        ocg_field_show_and_focus(hwnd);
    } else if (what == OCG_TRAY_BALLOON_CLICK) {
        ocg_field_show_and_focus(hwnd);
        if (ocg_notify_last_notify_cid()) {
            if ((int)ocg_notify_last_notify_ws() != ocg_composer_ws_active() && (int)ocg_notify_last_notify_ws() < ocg_workspaces_n_wss())
                { ocg_workspaces_ws_save_active(); ocg_workspaces_ws_load((int)ocg_notify_last_notify_ws()); }
            ocg_ui_view_set(OCG_VIEW_HOME); ocg_ui_close_overlays(); ocg_ui_select_channel(ocg_notify_last_notify_cid());
            ocg_ui_invalidate();
        }
    } else if (what == OCG_TRAY_RCLICK) {
        ocg_field_show_and_focus(hwnd);
        ocg_notify_tray_menu_open();
        ocg_ui_invalidate();
    }
}

/* The main window changed size: the scene is laid out again at the new one. */
static void on_size(ocg_window *hwnd) {
    if (ocg_dispatch_geom_capture(hwnd)) g_geom_dirty_at = ocg_ui_now_ms();
    ocg_composer_layout_composer(hwnd);
    ocg_ui_layout_signin(hwnd);
    ocg_ui_invalidate();
}

/* The teardown WM_DESTROY did: every client stopped, the ring marked clean. */
static void on_destroy(ocg_window *hwnd) {
    (void)hwnd;
    ocg_a11y_shutdown();
    ocg_plat_tray_done();
    ocg_workspaces_si_lookup_drop();
    for (int i = 0; i < ocg_workspaces_n_wss(); i++)
        if (ocg_workspaces_wss()[i].client && ocg_workspaces_wss()[i].client != ocg_ui_client()) { ocg_composer_dict_forget(ocg_workspaces_wss()[i].client); oca_client_stop(ocg_workspaces_wss()[i].client); }
    ocg_workspaces_n_wss_set(0);
    if (ocg_ui_client()) { ocg_composer_dict_forget(ocg_ui_client()); ocg_voice_listen_drop_player(); ocg_voice_preview_drop(); oca_client_stop(ocg_ui_client()); ocg_ui_client_set(NULL); }
    ocg_crash_crumb("clean exit");
    ocg_crash_crumbs_clean_exit();
}

/* Which of our windows an event names. */
static ocg_window *win_of_event(const SDL_Event *e) {
    SDL_Window *w = SDL_GetWindowFromEvent(e);
    if (!w) return NULL;
    if (ocg_bars_main() && w == ocg_bars_main()->sdl) return ocg_bars_main();
    if (ocg_toasts_nt_win()->sdl && w == ocg_toasts_nt_win()->sdl) return ocg_toasts_nt_win();
    if (ocg_bars_recbar()->sdl && w == ocg_bars_recbar()->sdl) return ocg_bars_recbar();
    if (ocg_bars_sharebar()->sdl && w == ocg_bars_sharebar()->sdl) return ocg_bars_sharebar();
    if (ocg_bars_shareborder()->sdl && w == ocg_bars_shareborder()->sdl) return ocg_bars_shareborder();
    return NULL;
}

/* Window coordinates to device pixels (one on Windows; two on a Retina Mac). */
static int wc_px(ocg_window *w, float v) {
    float d = w && w->sdl ? SDL_GetWindowPixelDensity(w->sdl) : 1.0f;
    return (int)(v * d + 0.5f);
}

/* Every event, with a key event's handlers reading the modifiers it was
 * pressed with (ocg_ui_event_mods(), see ocg_ui_mod_down). Saved and put back rather than
 * cleared, so a handler that pumps events of its own leaves its key's
 * modifiers as they were. */
static void on_event(const SDL_Event *e) {
    int saved = ocg_ui_event_mods();
    if (e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP) ocg_ui_event_mods_set((int)e->key.mod);
    handle_event(e);
    ocg_ui_event_mods_set(saved);
}

static void handle_event(const SDL_Event *e) {
    ocg_window *win = win_of_event(e);
    ocg_window *hwnd = ocg_bars_main();
    switch (e->type) {
    case SDL_EVENT_QUIT:
        if (!g_quitting) { g_quitting = 1; if (!on_close_request(hwnd)) g_quitting = 0; }
        return;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (win == ocg_bars_recbar())   { ocg_composer_vm_command(hwnd, OCG_VMC_STOP); return; }
        if (win == ocg_bars_sharebar()) { ocg_ui_command(hwnd, OCG_CC_SHARE_STOP); return; }
        if (win == hwnd) on_close_request(hwnd);
        return;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        if (win == hwnd) on_size(hwnd);
        return;
    case SDL_EVENT_WINDOW_MOVED:
        if (win == hwnd && ocg_dispatch_geom_capture(hwnd)) g_geom_dirty_at = ocg_ui_now_ms();
        return;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        /* Dragged to a differently-scaled monitor, or the display setting
         * changed. Rasters carry the old scale; the next paint's
         * ocg_ui_scene_scale_apply() rebuilds the caches. */
        if (win == hwnd) ocg_prefs_dpi_set(hwnd, (unsigned)(96.0f * SDL_GetWindowDisplayScale(hwnd->sdl) + 0.5f));
        return;
    case SDL_EVENT_SYSTEM_THEME_CHANGED:
        /* The desktop's light/dark setting changed. With SYSTEM as the default
         * this is the common case, not an exotic one. */
        if (ocg_theme_mode() == OCG_THEME_SYSTEM) {
            ocg_prefs_theme_set(OCG_THEME_SYSTEM);
            ocg_draw_thumbs_drop();
            ocg_ui_invalidate();
        }
        /* Windows raises this when a contrast theme goes on or off too. */
        ocg_ui_contrast_sys_read();
        return;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        if (win == hwnd) on_focus_gained(hwnd);
        return;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (win == hwnd) on_focus_lost(hwnd);
        return;
    case SDL_EVENT_WINDOW_MINIMIZED:
        /* MINIMISE CAN HIDE TOO, when asked. Separate from the close setting
         * because they are separate wishes. */
        if (win == hwnd && ocg_prefs_pref_min_tray() && g_tray_live) {
            SDL_HideWindow(hwnd->sdl);
        }
        return;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        if (win == ocg_toasts_nt_win()) { ocg_toasts_nt_hover_set(-1); ocg_toasts_nt_close_hover_set(-1); ocg_toasts_nt_paint(); }
        return;
    case SDL_EVENT_MOUSE_WHEEL: {
        /* In the scene's coordinates: the top bar above its zero (ocg_ui_scene_dy()). */
        int wy = wc_px(win, e->wheel.mouse_y) - OCG_PX(ocg_ui_scene_dy());
        if (win == hwnd && wy >= 0 && !tab_wheel(wc_px(win, e->wheel.mouse_x), wy,
                                      e->wheel.x, e->wheel.y))
            on_wheel(hwnd, wc_px(win, e->wheel.mouse_x), wy,
                     e->wheel.y, e->wheel.integer_y);
        return;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        int mx = (int)OCG_DIPF(wc_px(win, e->button.x)), my = (int)OCG_DIPF(wc_px(win, e->button.y));
        if (win == ocg_bars_recbar() || win == ocg_bars_sharebar()) { bar_click(win, mx, my); return; }
        if (win != hwnd) return;
        my -= (int)ocg_ui_scene_dy();          /* the scene's coordinates: the bar is above 0 */
        /* A mouse's side buttons: back and forward, as everywhere else. */
        if (e->button.button == SDL_BUTTON_X1 || e->button.button == SDL_BUTTON_X2) {
            ocg_history_hist_go(e->button.button == SDL_BUTTON_X1 ? -1 : 1);
            ocg_ui_invalidate();
            return;
        }
        if (e->button.button == SDL_BUTTON_RIGHT) {
            on_rclick(hwnd, mx, my);
            ocg_ui_invalidate();
            return;
        }
        if (e->button.button != SDL_BUTTON_LEFT) return;
        /* The platform counts the clicks; the second of a pair is the double. */
        if (e->button.clicks == 2) on_dblclk(hwnd, mx, my);
        else                       on_lbutton_down(hwnd, mx, my);
        return;
    }
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        int mx = (int)OCG_DIPF(wc_px(win, e->button.x)), my = (int)OCG_DIPF(wc_px(win, e->button.y));
        if (win == ocg_toasts_nt_win()) { ocg_toasts_nt_click(mx, my); return; }
        if (win != hwnd || e->button.button != SDL_BUTTON_LEFT) return;
        on_lbutton_up(hwnd, mx, my - (int)ocg_ui_scene_dy());
        return;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        int mx = (int)OCG_DIPF(wc_px(win, e->motion.x)), my = (int)OCG_DIPF(wc_px(win, e->motion.y));
        if (win == ocg_toasts_nt_win()) { ocg_app_nt_hover(mx, my); return; }
        if (win == ocg_bars_recbar() || win == ocg_bars_sharebar()) { bar_hover(win, mx, my); return; }
        if (win != hwnd) return;
        on_mouse_move(hwnd, mx, my - (int)ocg_ui_scene_dy());
        return;
    }
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        int key = ocg_key_from_sdl(e->key.key);
        int up = e->type == SDL_EVENT_KEY_UP;
        int alt = (e->key.mod & SDL_KMOD_ALT) != 0;
        if (!up) g_claimed_text = 0;
        /* App shortcuts BEFORE anything sees the key, so they work regardless
         * of which control has focus -- and the composer has it almost always. */
        if (ocg_shortcuts_accel_dispatch(hwnd, key, up, alt, e->key.repeat ? 1 : 0)) { if (!up) g_claimed_text = 1; return; }
        if (up) {
            /* Backspace deletes ONE chip per press. */
            if (key == OCG_KEY_BACK) ocg_composer_tgt_chip_armed_set(0);
            return;
        }
        /* A form's Tab order and its drawn controls' keys, ahead of the ocg_field
         * with the keyboard. */
        if (ocg_ui_form_open() && key == OCG_KEY_TAB) {
            ocg_modal_form_focus_step(hwnd, ocg_ui_mod_down(OCG_KEY_SHIFT) ? -1 : 1);
            ocg_ui_invalidate(); g_claimed_text = 1; return;
        }
        if (ocg_ui_form_open() && ocg_modal_form_focus() >= 0 && ocg_modal_form_focus_key(hwnd, key)) { ocg_ui_invalidate(); g_claimed_text = 1; return; }
        if (!ocg_field_focus() && !ocg_ui_modal_open() && ocg_search_sf_focus() >= 0 && ocg_search_sf_key(hwnd, key)) { ocg_ui_invalidate(); g_claimed_text = 1; return; }
        if (ocg_field_focus()) {
            /* Tab between the sign-in fields: the dialog manager's job, once. */
            if (key == OCG_KEY_TAB && ocg_ui_view() == OCG_VIEW_SIGNIN) {
                ocg_field *order[3] = { ocg_field_si_e_ws(), ocg_field_si_e_user(), ocg_field_si_e_pass() };
                int at = -1, n = 0; ocg_field *vis[3];
                for (int i = 0; i < 3; i++) if (order[i] && order[i]->visible) { if (order[i] == ocg_field_focus()) at = n; vis[n++] = order[i]; }
                if (n > 1 && at >= 0) {
                    ocg_field *nf = vis[(at + (ocg_ui_mod_down(OCG_KEY_SHIFT) ? n - 1 : 1)) % n];
                    ocg_field_focus_set(nf); ocg_field_select_all(nf);
                }
                g_claimed_text = 1; return;
            }
            if (ocg_field_key(ocg_field_focus(), key, ocg_ui_mod_down(OCG_KEY_CONTROL), ocg_ui_mod_down(OCG_KEY_SHIFT))) {
                if (key < 0x100) g_claimed_text = 1;
                return;
            }
            /* Esc and Enter still belong to the frame when the ocg_field declined
             * them: cancel-vs-commit is decided in one place. */
            if (key == OCG_KEY_ESCAPE || key == OCG_KEY_RETURN) {
                if (ocg_ui_modal_open() && ocg_dispatch_modal_key(hwnd, key)) { ocg_ui_invalidate(); return; }
            }
            return;
        }
        if (on_key_down(hwnd, key) == 0 && key < 0x100 && key != OCG_KEY_SPACE) {
            /* The handlers answered 0 for every key; a printable one they did
             * not type arrives as text next. Nothing to claim. */
        }
        return;
    }
    case SDL_EVENT_TEXT_INPUT: {
        if (g_claimed_text) { g_claimed_text = 0; return; }
        ocg_wsmgr_wsm_claim_text();
        if (ocg_field_focus()) { ocg_field_text_input(ocg_field_focus(), e->text.text); return; }
        /* A dialog's text goes to its fields alone: with a choice of it focused,
         * nothing behind it (the composer, or Add people) takes the keys. */
        if (ocg_ui_modal_open()) return;
        ocg_wch w[64];
        int n = ocg_ui_to_w(e->text.text, w, 64);
        for (int i = 0; i < n; i++) ocg_composer_ed_char(hwnd, w[i]);
        return;
    }
    case SDL_EVENT_TEXT_EDITING:
        if (ocg_field_focus()) { ocg_field_editing(ocg_field_focus(), e->edit.text); return; }
        if (ocg_ui_modal_open()) return;
        ocg_composer_ed_ime(hwnd, e->edit.text);
        return;
    case SDL_EVENT_DROP_FILE:
        if (!ocg_ui_client() || !e->drop.data) return;
        /* Into New message's tray when that is open, else the conversation's,
         * which has to be on screen to be seen. */
        if (ocg_ui_view() != OCG_VIEW_NEWMSG && !ocg_ui_sel()) return;
        if (ocg_ui_view() != OCG_VIEW_HOME && ocg_ui_view() != OCG_VIEW_NEWMSG) { ocg_ui_view_set(OCG_VIEW_HOME); ocg_composer_layout_composer(hwnd); }
        ocg_composer_ftray_add(hwnd, e->drop.data);
        return;
    default:
        break;
    }
    if (e->type == ocg_plat_event_type()) {
        switch (e->user.code) {
        case OCG_PLAT_EV_HANDOFF:      on_handoff(hwnd, (char *)e->user.data1); break;
        case OCG_PLAT_EV_A11Y_INVOKE:
            on_a11y_invoke(hwnd, ((uint64_t)(uintptr_t)e->user.data1 << 32) | (uint32_t)(uintptr_t)e->user.data2);
            break;
        case OCG_PLAT_EV_TASKBAR_RESET: ocg_notify_badge_shown_set(-1); break;
        case OCG_PLAT_EV_TRAY:         on_tray(hwnd, (int)(intptr_t)e->user.data1); break;
        default: break;
        }
        return;
    }
    if (e->type == ocg_workspaces_app_evtype()) {
        if (e->user.code == OCG_APP_EV_TRUST_RESUME) ocg_workspaces_cert_trust_resume(hwnd);
        return;
    }
}

/* One turn of the loop: wait for an event or the tick, whichever is first,
 * handle everything queued, tick if due, paint if asked. The nested loop a
 * form runs is this same turn, so re-entrancy is what it always was. */
static void main_pump(void) {
#ifdef OC_HARNESS
    if (ocg_notify_harness()) { if (harness_step() < 0) ocg_modal_quit_set(1); return; }
#endif
    SDL_Event e;
    uint64_t now = ocg_ui_now_ms();
    int wait = g_next_tick > now ? (int)(g_next_tick - now) : 0;
    if (ocg_ui_dirty()) wait = 0;
    int got = ocg_plat_wait_event(&e, wait);
    if (got) {
        on_event(&e);
        while (SDL_PollEvent(&e)) on_event(&e);
    }
    if (ocg_ui_now_ms() >= g_next_tick) {
        g_next_tick = ocg_ui_now_ms() + TICK_MS;
        on_tick(ocg_bars_main());
    }
    if (ocg_ui_dirty()) { ocg_ui_dirty_set(0); main_paint(ocg_bars_main()); }
}

/* Paint now, for the few places that need the frame before they go on. */
static void main_paint_now(void) { ocg_ui_dirty_set(0); main_paint(ocg_bars_main()); }

#ifdef OC_HARNESS   /* the driven mode: one command, one frame (harness.h) */
/* The harness's sync rounds: the scene drawn, so a panel asks for what it
 * shows, but neither shown nor counted -- the command's one frame comes after. */
static void paint_rehearse(void) { g_rehearse = 1; main_paint(ocg_bars_main()); g_rehearse = 0; }

static void hs_assert_settings(void) {
    if (g_hs_theme >= 0 && ocg_theme_mode() != g_hs_theme) ocg_prefs_theme_set(g_hs_theme);
    if (g_hs_textsize >= 0 && ocg_draw_pref_textsize() != g_hs_textsize) { ocg_draw_pref_textsize_set(g_hs_textsize); ocg_prefs_scale_apply(ocg_bars_main()); }
    if (g_hs_motion >= 0) ocg_ui_pref_motion_set(g_hs_motion);
    if (g_hs_density >= 0) { ocg_prefs_pref_density_set(g_hs_density); ocg_msgtext_density_set(g_hs_density ? 1.0f : 0.6f); }
}

/* Points from window pixels: the driver speaks the frame's pixels, SDL's
 * events carry points (wc_px converts them back). */
static float hs_pt(double px) {
    float d = ocg_draw_win() ? SDL_GetWindowPixelDensity(ocg_draw_win()) : 1.0f;
    return (float)(px / (d > 0 ? d : 1.0f));
}

static void hs_mouse(int type, double x, double y, int button) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = (Uint32)type;
    if (type == SDL_EVENT_MOUSE_MOTION) {
        e.motion.windowID = SDL_GetWindowID(ocg_draw_win());
        e.motion.x = hs_pt(x); e.motion.y = hs_pt(y);
    } else {
        e.button.windowID = SDL_GetWindowID(ocg_draw_win());
        e.button.button = (Uint8)button;
        e.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        e.button.clicks = 1;
        e.button.x = hs_pt(x); e.button.y = hs_pt(y);
    }
    on_event(&e);
}

static void hs_click_at(double x, double y, int button, int clicks) {
    hs_mouse(SDL_EVENT_MOUSE_MOTION, x, y, 0);
    for (int k = 1; k <= clicks; k++) {
        SDL_Event e;
        memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        e.button.windowID = SDL_GetWindowID(ocg_draw_win());
        e.button.button = (Uint8)button; e.button.down = 1; e.button.clicks = (Uint8)k;
        e.button.x = hs_pt(x); e.button.y = hs_pt(y);
        on_event(&e);
        e.type = SDL_EVENT_MOUSE_BUTTON_UP; e.button.down = 0;
        on_event(&e);
    }
}

/* One key, pressed and let go, with its modifiers held for it. */
static int hs_key(const char *name, int ctrl, int shift, int alt) {
    SDL_Keycode k = SDL_GetKeyFromName(name);
    if (k == SDLK_UNKNOWN) return 0;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.windowID = SDL_GetWindowID(ocg_draw_win());
    e.key.key = k; e.key.down = 1;
    e.key.mod = (SDL_Keymod)((ctrl ? SDL_KMOD_LCTRL : 0) | (shift ? SDL_KMOD_LSHIFT : 0) | (alt ? SDL_KMOD_LALT : 0));
    on_event(&e);
    /* The text SDL sends for the same press, when it types any: a printable
     * key with no Ctrl or Alt. */
    if (!ctrl && !alt && k >= 0x20 && k < 0x7f) {
        char ch[2] = { (char)k, 0 };
        if (shift && ch[0] >= 'a' && ch[0] <= 'z') ch[0] = (char)(ch[0] - 'a' + 'A');
        SDL_Event t;
        memset(&t, 0, sizeof t);
        t.type = SDL_EVENT_TEXT_INPUT;
        t.text.windowID = e.key.windowID;
        t.text.text = ch;
        on_event(&t);
    }
    g_claimed_text = 0;          /* the press is over: nothing more of it to drop */
    e.type = SDL_EVENT_KEY_UP; e.key.down = 0;
    on_event(&e);
    return 1;
}

/* The keyboard's place, by automation id where it has one. */
static const char *hs_focus(void) {
    static char msg[48];
    if (ocg_msgtext_kb_mid()) {   /* a message the keyboard is on (Ctrl+Up / Ctrl+Down) */
        snprintf(msg, sizeof msg, "message.%llu", (unsigned long long)ocg_msgtext_kb_mid());
        return msg;
    }
    if (ocg_field_focus() == ocg_field_srch() && ocg_field_srch()) return "topbar.search";
    if (ocg_field_ed_focus()) return "composer";
    return "";
}

/* `platform`: what the client asked of the desktop, its notification server
 * and its keyring, in order (platform.h, osnotify.h, secret.h); with
 * {"clear":1}, forgotten after this answer. */
static void hs_platform_reply(int clear) {
    size_t cap = 1u << 20;
    char *d = malloc(cap), *n = malloc(cap), *s = malloc(cap), *out = malloc(3 * cap + 128);
    if (!d || !n || !s || !out || ocg_plat_harness_events(d, cap) < 0 || ocp_osn_harness_events(n, cap) < 0 ||
        ocp_secret_harness_events(s, cap) < 0) {
        ocg_harness_reply("{\"ok\":false,\"error\":\"platform: too much recorded\"}", NULL, 0);
    } else {
        snprintf(out, 3 * cap + 128, "{\"ok\":true,\"frame\":%llu,\"desktop\":%s,\"notify\":%s,\"secret\":%s}",
                 (unsigned long long)g_frames, d, n, s);
        ocg_harness_reply(out, NULL, 0);
    }
    if (clear) { ocg_plat_harness_clear(); ocp_osn_harness_clear(); ocp_secret_harness_clear(); }
    free(d); free(n); free(s); free(out);
}

/* `platform_set {key, value}`: what the desktop answers from now on
 * (ocg_plat_harness_set's keys); and what the desktop does to the window:
 * `notify_act` uses a notification's button (`value`, its argument) or reply
 * box (`reply`), `notify_caps` is what the notification server can do,
 * `keyring` 0 takes the keyring away, `keyring_writes` refuse makes it refuse
 * every write (take puts it back), `upload_hold` stops an upload once that
 * many bytes of it are sent (empty lets it go), and `focus` 0 or 1 moves the keyboard
 * away from the window or back, as a person switching windows does. */
static void hs_platform_set(const ocg_harness_cmd *c, char *err, size_t ecap) {
    static char val[60000];
    char key[64], reply[4096] = "";
    if (!ocg_harness_cmd_str(c, "key", key, sizeof key)) { snprintf(err, ecap, "platform_set: key"); return; }
    if (!ocg_harness_cmd_str(c, "value", val, sizeof val)) val[0] = '\0';
    double v = 0;
    if (!strcmp(key, "notify_act")) {
        int has_reply = ocg_harness_cmd_str(c, "reply", reply, sizeof reply);
        if (ocp_osn_harness_act(val, has_reply ? reply : NULL) != 0) snprintf(err, ecap, "platform_set: no notification callback");
    } else if (!strcmp(key, "notify_caps")) {
        ocp_osn_harness_caps((unsigned)strtoul(val, NULL, 0));
    } else if (!strcmp(key, "keyring")) {
        ocp_secret_harness_unavailable(!strcmp(val, "0"));
    } else if (!strcmp(key, "keyring_writes")) {
        ocp_secret_harness_refuse_writes(!strcmp(val, "refuse"));
    } else if (!strcmp(key, "upload_hold")) {     /* bytes sent before an upload stops; empty lets it go */
        oca_net_upload_hold_harness(val[0] ? strtoull(val, NULL, 10) : UINT64_MAX);
    } else if (!strcmp(key, "focus")) {
        int on = !strcmp(val, "1");
        ocg_dispatch_harness_front_set(on);
        SDL_Event e;
        memset(&e, 0, sizeof e);
        e.type = on ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST;
        e.window.windowID = SDL_GetWindowID(ocg_draw_win());
        on_event(&e);
    } else if (ocg_plat_harness_set(key, val)) {
        if (!strcmp(key, "clipboard_text")) SDL_SetClipboardText(val);
    } else snprintf(err, ecap, "platform_set: no such key");
    (void)v;
}

static void hs_tree_reply(void) {
    size_t cap = 1024 + (size_t)ocg_access_acc_last_n() * 900, o = 0;
    char *out = malloc(cap);
    if (!out) { ocg_harness_reply("{\"ok\":false,\"error\":\"memory\"}", NULL, 0); return; }
    o += (size_t)snprintf(out + o, cap - o, "{\"ok\":true,\"frame\":%llu,\"focus\":\"%s\",\"items\":[",
                          (unsigned long long)g_frames, hs_focus());
    for (int i = 0; i < ocg_access_acc_last_n(); i++) {
        const ocg_acc_item *it = &ocg_access_acc_last()[i];
        char nm[700], id[140];
        ocg_harness_json_escape(it->name, nm, sizeof nm);
        ocg_harness_json_escape(it->aid, id, sizeof id);
        o += (size_t)snprintf(out + o, cap - o, "%s{\"kind\":%d,\"id\":\"%s\",\"name\":\"%s\",\"l\":%d,\"t\":%d,\"r\":%d,\"b\":%d}",
                              i ? "," : "", (int)it->kind, id, nm, it->l, it->t, it->r, it->b);
    }
    /* What the message box holds, as a screen reader reads it (the tree's
     * composer text), so a step sees a draft. */
    {
        char *md = ocg_composer_ed_md_all();
        char esc[2048] = "";
        if (md) ocg_harness_json_escape(md, esc, sizeof esc);
        free(md);
        if (o + strlen(esc) + 32 < cap) snprintf(out + o, cap - o, "],\"composer\":\"%s\"}", esc);
        else snprintf(out + o, cap - o, "]}");
    }
    ocg_harness_reply(out, NULL, 0);
    free(out);
}

/* The pointer at rest outside the window, so no control is hovered unless a
 * step moves the pointer onto it. */
static void hs_park_pointer(void) { if (ocg_draw_win()) hs_mouse(SDL_EVENT_MOUSE_MOTION, -1, -1, 0); }

/* Settings a run chooses: DPI, window size, timezone, theme, text size. The
 * window's change is waited for and every event it causes handled before the
 * command's frame, so a resize or a scale change cannot land on a later frame:
 * the frame a step takes is the same however the events were timed. */
static void hs_settings(const ocg_harness_cmd *c) {
    double v;
    char sv[64];
    if (ocg_harness_cmd_num(c, "dpi", &v) && v >= 48 && v <= 480) ocg_prefs_dpi_set(ocg_bars_main(), (unsigned)v);
    double w = 0, h = 0;
    if (ocg_harness_cmd_num(c, "w", &w) && ocg_harness_cmd_num(c, "h", &h) && w >= 320 && h >= 240)
        SDL_SetWindowSize(ocg_draw_win(), (int)hs_pt(w), (int)hs_pt(h));
    if (ocg_draw_win()) {
        SDL_SyncWindow(ocg_draw_win());                 /* the size and scale, as the window reports them */
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) on_event(&ev);
        on_size(ocg_bars_main());                       /* laid out at what the window is now */
    }
    if (ocg_harness_cmd_str(c, "tz", sv, sizeof sv)) {
        ocs_set_tz(sv);
    }
    if (ocg_harness_cmd_str(c, "theme", sv, sizeof sv)) g_hs_theme = !strcmp(sv, "light") ? OCG_THEME_LIGHT : OCG_THEME_DARK;
    if (ocg_harness_cmd_num(c, "textsize", &v) && v >= 0 && v <= 3) g_hs_textsize = (int)v;
    if (ocg_harness_cmd_num(c, "density", &v) && (v == 0 || v == 1)) g_hs_density = (int)v;
    if (ocg_harness_cmd_num(c, "front", &v)) ocg_dispatch_harness_front_set(v != 0);
    if (ocg_harness_cmd_str(c, "motion", sv, sizeof sv))
        /* "reduced" is the preference's ON (reduce motion); "on" is motion
         * as designed, the preference's OFF. */
        g_hs_motion = !strcmp(sv, "reduced") ? OCG_MOTION_ON : !strcmp(sv, "system") ? OCG_MOTION_SYSTEM : OCG_MOTION_OFF;
    hs_assert_settings();
    ocg_composer_layout_composer(ocg_bars_main());
    hs_park_pointer();
}

/* Signed in as a driver's sign-in gave (oc_test_signin): straight into the
 * shell, the sign-in card's browser step being the driver's already. */
static int hs_signin(const ocg_harness_cmd *c) {
    char ws[256], host[256], src[64], ver[160], tok[2048], fp[160];
    double port = 0;
    if (!ocg_harness_cmd_str(c, "ws", ws, sizeof ws) || !ocg_harness_cmd_str(c, "host", host, sizeof host) ||
        !ocg_harness_cmd_num(c, "port", &port) || !ocg_harness_cmd_str(c, "token", tok, sizeof tok)) return 0;
    if (!ocg_harness_cmd_str(c, "source", src, sizeof src)) snprintf(src, sizeof src, "local");
    if (!ocg_harness_cmd_str(c, "verifier", ver, sizeof ver)) ver[0] = '\0';
    if (!ocg_harness_cmd_str(c, "fp", fp, sizeof fp)) fp[0] = '\0';    /* the daemon's certificate, pinned */
    snprintf(ocg_ui_host(), OCG_UI_HOST_CAP, "%s", host);
    ocg_menu_port_set((int)port);
    ocg_workspaces_ws_key(ws, ocg_workspaces_cur_ws(), OCG_WORKSPACES_CUR_WS_CAP);
    ocg_workspaces_cred()[0] = '\0';
    /* Kept as a person's sign-in with Remember me on is kept (`remember` 0:
     * as one with it off), so a flow that reopens the app finds what a
     * person's would. */
    double remember = 1;
    ocg_harness_cmd_num(c, "remember", &remember);
    oca_signin_result res = { src, ver, tok, NULL };
    oca_client *cl = oca_client_start_signin_result(ocg_workspaces_cur_ws(), ocg_ui_host(), ocg_menu_port(), &res,
                                                    ocg_ui_store_path(), ocg_workspaces_secret(), remember != 0, fp[0] ? fp : NULL);
    if (!cl) return 0;
    if (ocg_ui_client()) ocg_workspaces_ws_save_active();
    ocg_ui_client_set(cl); ocg_ui_sel_set(0); ocg_history_scroll_set(0); ocg_workspaces_post_auth_set(0); ocg_prefs_read_set(0); ocg_ui_n_backfilled_set(0);
    ocg_workspaces_ws_register();
    ocg_ui_view_set(OCG_VIEW_HOME);
    ocg_composer_layout_composer(ocg_bars_main());
    return 1;
}

/* `sync` while signing in, before there is a workspace to ask: until the
 * sign-in under way has taken its next step -- a link to open in the browser,
 * a device code to enter, signed in, or refused -- each the client's own
 * network thread's doing. With none under way, the screen as it stands. */
static int g_hs_expired;   /* a clock move ran a browser listener out (oca_loopback_harness_expire) */

/* The tick, between what the media threads were asked before it and what it asks
 * of them, both done: which of the two comes first is then never the scheduler's. */
static void hs_tick(void) {
    ocv_media_clock_settle_harness();
    on_tick(ocg_bars_main());
    ocv_media_clock_settle_harness();
}

/* The network thread's turn; no time is waited for. In a page the browser's own
 * turn as well: its sockets and its other work run only between these. */
static void hs_yield(void) {
#ifdef __EMSCRIPTEN__
    emscripten_sleep(0);
#else
    SDL_Delay(0);
#endif
}

static void hs_sync_signin(void) {
    hs_tick();
    while (ocg_workspaces_si_looking()) {   /* the server found, and how it signs people in */
        hs_yield();
        hs_tick();
    }
    paint_rehearse();
    oca_client *c = ocg_workspaces_si_client();
    const oca_model *m = c ? oca_client_model(c) : NULL;
    if (!m || ocg_ui_modal_open()) return;   /* nothing under way, or a question waiting on the person */
    uint16_t err0 = m->last_error_code;
    uint8_t kind0 = m->last_error_kind;
    int url0 = m->signin_url[0] != 0;
    /* The link already in the browser: the person's turn. The tab is answered
     * only once the app has the verdict, so whatever came back is queued, and
     * the tick above has read it. */
    /* ...unless the person cancelled it, or its time ran out: the app's own
     * answer to that is still to come. */
    int expired = g_hs_expired;
    g_hs_expired = 0;
    /* The browser's five minutes run out on the clock the driver moves. */
    if (url0 && ocg_workspaces_si_browser() && ocg_ui_now_ms() - ocg_workspaces_si_link_opened_ms() >= 300u * 1000u) expired = 1;
    if (url0 && !ocg_workspaces_si_cancel_pending() && !expired) return;
    char dev0[sizeof m->device_url];
    snprintf(dev0, sizeof dev0, "%s", m->device_url);
    unsigned opens0 = ocg_plat_harness_browser_opens();
    for (;;) {
        oca_client_tick(c);
        m = oca_client_model(c);
        if (!m || m->authed || m->signed_out || m->last_error_code != err0 || m->last_error_kind != kind0 ||
            (!url0 && m->signin_url[0]) || (url0 && !m->signin_url[0]) || strcmp(dev0, m->device_url)) break;
        hs_tick();
        if (ocg_workspaces_si_client() != c || !ocg_workspaces_si_connecting()) break;   /* the attempt is over */
        if (ocg_ui_modal_open()) break;            /* the sign-in asks the person something */
        if (ocg_plat_harness_browser_opens() != opens0) break;   /* the person is sent to the browser */
        hs_yield();
    }
    hs_tick();
    paint_rehearse();
    return;
}

/* The workspaces open behind the one shown: what each was sent before now is in
 * its model. One with no connection has nothing on the way. */
static void hs_sync_behind(void) {
    for (int i = 0; i < ocg_workspaces_n_wss(); i++) {
        oca_client *c = ocg_workspaces_wss()[i].client;
        if (!c || c == ocg_ui_client()) continue;
        uint64_t tok = 0;       /* 0: to be asked on this connection */
        for (;;) {
            int idle = oca_client_idle_harness(c);
            oca_client_tick(c);
            const oca_model *m = oca_client_model(c);
            if (!m || (tok && m->sync_done == tok) || (idle && (m->signed_out || !m->connected))) break;
            if (!m->connected) tok = 0;
            else if (!tok) oca_client_sync(c, tok = ++g_sync_next);
            hs_yield();
        }
    }
}

/* Until everything under way is done and on the screen. It gives up on nothing:
 * a screen that never settles is a fault, and the driver waits on it. Every
 * upload and download is part of what is under way. */
static void hs_sync(void) {
    /* Remove unreachable: each workspace it asks has answered or cannot. */
    while (ocg_workspaces_wsp_checking()) {
        hs_yield();
        hs_tick();
    }
    /* A workspace just opened: where its server is, or that there is none. */
    while (ocg_ui_client() && oca_client_model(ocg_ui_client())->finding) {
        hs_yield();
        hs_tick();
    }
    if (!ocg_ui_client() || ocg_workspaces_si_looking()) { hs_sync_signin(); return; }
    hs_sync_behind();
    hs_tick();                           /* what the screen asks for now */
    paint_rehearse();
    for (;;) {
        uint64_t tok = ++g_sync_next;
        oca_client_sync(ocg_ui_client(), tok);
        uint64_t after_sync = oca_client_cmds_sent(ocg_ui_client());
        int lost = 0;
        for (;;) {
            /* Read first: what the thread told before it came to rest is then
             * taken in by the tick after. */
            int idle = oca_client_idle_harness(ocg_ui_client());
            oca_client_tick(ocg_ui_client());
            const oca_model *m = oca_client_model(ocg_ui_client());
            if (m && m->sync_done == tok) break;
            /* Signed out, or no connection and none being made: what follows is
             * the person's, or a clock's, which the driver moves. */
            if (!m || (idle && (m->signed_out || !m->connected))) {
                hs_tick();
                paint_rehearse();
                return;
            }
            if (!m->connected) lost = 1;
            else if (lost) break;        /* connected anew: this one's SYNC may have gone with the last */
            hs_yield();
        }
        int moving = oca_client_transfers_harness(ocg_ui_client());
        if (moving) hs_yield();
        hs_tick();                       /* the answers, reacted to */
        paint_rehearse();
        if (!ocg_ui_client()) return;    /* signed out by what came */
        if (!lost && !moving && oca_client_cmds_sent(ocg_ui_client()) == after_sync) return;
    }
}

/* What `sync` waits for, when there is a connection to wait on: beside another
 * client's screen, for what this one is still sending. One signed out, signing
 * in or not connected has nothing to say to anyone, and is answered at once. */
static void hs_settle(void) {
    const oca_model *m = ocg_ui_client() ? oca_client_model(ocg_ui_client()) : NULL;
    if (m && m->connected && !m->signed_out && !ocg_workspaces_si_looking()) hs_sync();
}

/* What the frame shows, as one number: the same when nothing on it moved. */
static uint64_t hs_seen(void) {
    uint64_t h = 1469598103934665603ull;
#define SEEN(p, n) do { const uint8_t *b_ = (const uint8_t *)(p); for (size_t i_ = 0; i_ < (n); i_++) h = (h ^ b_[i_]) * 1099511628211ull; } while (0)
    for (int i = 0; i < ocg_access_acc_last_n(); i++) {
        const ocg_acc_item *it = &ocg_access_acc_last()[i];
        const int at[4] = { it->l, it->t, it->r, it->b };
        SEEN(it->aid, strlen(it->aid)); SEEN(it->name, strlen(it->name)); SEEN(at, sizeof at);
    }
    if (g_shot) SEEN(g_shot, (size_t)g_shot_w * (size_t)g_shot_h * 4u);
#undef SEEN
    return h;
}

static int hs_on_frame(const char *id, const char *text) {
    for (int i = 0; i < ocg_access_acc_last_n(); i++) {
        const ocg_acc_item *it = &ocg_access_acc_last()[i];
        if (id[0] ? !strcmp(it->aid, id) : strstr(it->name, text) != NULL) return 1;
    }
    return 0;
}

static void hs_wheel(double x, double y, double dy) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_EVENT_MOUSE_WHEEL;
    e.wheel.windowID = SDL_GetWindowID(ocg_draw_win());
    e.wheel.mouse_x = hs_pt(x); e.wheel.mouse_y = hs_pt(y);
    e.wheel.y = (float)dy; e.wheel.integer_y = (int)dy;
    on_event(&e);
}

/* The view at x, y turned by the wheel, `dy` at a time, until the control `id`
 * (or one whose name holds `text`) is on the frame: to that way's end, then to
 * the other's. The end is where a turn moves nothing, what it fetches included.
 * 1 when it is on the frame. */
static int hs_reveal(const char *id, const char *text, double x, double y, double dy) {
    for (int way = 0; way < 2; way++, dy = -dy)
        for (;;) {
            if (hs_on_frame(id, text)) return 1;
            uint64_t before = hs_seen();
            hs_wheel(x, y, dy);
            hs_sync();
            ocg_ui_paint_now();
            if (hs_seen() == before) break;
        }
    return 0;
}

static int harness_step(void) {
    static char line[65536];
    /* Called from inside a command: it opened something modal, whose loop
     * turns here. That command is answered now, with the modal drawn, so the
     * driver can go on to drive it. */
    if (g_hs_open && *g_hs_open) {
        *g_hs_open = 0;
        if (ocg_ui_client()) oca_client_tick(ocg_ui_client());
        hs_tick();
        hs_assert_settings();
        ocg_ui_paint_now();
        char out[96]; snprintf(out, sizeof out, "{\"ok\":true,\"frame\":%llu}", (unsigned long long)g_frames);
        if (ocg_harness_reply(out, NULL, 0) != 0) return -1;
    }
    int open = 1, *outer = g_hs_open;
    g_hs_open = &open;
    int rc = 0;
    {
        if (ocg_harness_read_line(line, sizeof line) < 0) { ocg_harness_close(); g_hs_open = outer; return -1; }
#ifdef __EMSCRIPTEN__
        /* What the driver did to the page before this, with the browser's own
         * mouse and keyboard: done first, so a `sync` covers it. */
        { SDL_Event ev; while (SDL_PollEvent(&ev)) on_event(&ev); }
#endif
        ocg_harness_cmd *c = ocg_harness_cmd_parse(line);
        char cmd[32] = "", err[96] = "";
        if (!c || !ocg_harness_cmd_str(c, "cmd", cmd, sizeof cmd)) snprintf(err, sizeof err, "not a command");
        double x = 0, y = 0, v = 0;
        char sv[512];
        int draw = 1, platform_clear = 0, shot_over = 0;
        if (err[0]) {
        } else if (!strcmp(cmd, "quit")) {
            ocg_harness_reply("{\"ok\":true}", NULL, 0);
            ocg_harness_cmd_free(c);
            ocg_harness_close();
            g_hs_open = outer;
            return -1;
        } else if (!strcmp(cmd, "settings")) {
            hs_settings(c);
        } else if (!strcmp(cmd, "clock")) {
            /* Held at the instant set, the monotonic clock where it was or
             * clear of 0, the media clock with it; stepped together
             * (platform.h, ocg_plat_harness_clock_*). */
            if (ocg_harness_cmd_num(c, "set_ms", &v)) ocg_plat_harness_clock_hold((uint64_t)v);
            else if (ocg_harness_cmd_num(c, "advance_ms", &v) && ocs_clock_held()) {
                ocg_plat_harness_clock_advance((uint64_t)v);
                if (oca_loopback_harness_expire()) g_hs_expired = 1;   /* a browser listener past its time takes nothing more */
            }
            else snprintf(err, sizeof err, "clock: set_ms, or advance_ms once set");
        } else if (!strcmp(cmd, "signin")) {
            if (!hs_signin(c)) snprintf(err, sizeof err, "signin: could not start");
        } else if (!strcmp(cmd, "sync")) {
            hs_sync();
        } else if (!strcmp(cmd, "settle")) {
            hs_settle();
        } else if (!strcmp(cmd, "click")) {
            double bt = 1, n = 1, cc = 0, cs = 0, ca = 0;
            ocg_harness_cmd_num(c, "clicks", &n);
            ocg_harness_cmd_num(c, "alt", &ca);
            /* Ctrl or Shift held through it (`ctrl`, `shift`), as a Ctrl-click
             * selecting several conversations is. Only with a point of the
             * control (fx, fy): a press by a screen reader has no keys. */
            ocg_harness_cmd_num(c, "ctrl", &cc); ocg_harness_cmd_num(c, "shift", &cs);
            int mods_was = ocg_ui_event_mods();
            if (cc != 0 || cs != 0 || ca != 0)
                ocg_ui_event_mods_set((cc != 0 ? SDL_KMOD_LCTRL : 0) | (cs != 0 ? SDL_KMOD_LSHIFT : 0) | (ca != 0 ? SDL_KMOD_LALT : 0));
            if (ocg_harness_cmd_str(c, "button", sv, sizeof sv)) bt = !strcmp(sv, "right") ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
            if (ocg_harness_cmd_str(c, "id", sv, sizeof sv)) {
                int found = -1;
                for (int i = 0; i < ocg_access_acc_last_n() && found < 0; i++) if (!strcmp(ocg_access_acc_last()[i].aid, sv)) found = i;
                double fx = 0, fy = 0;
                int at = ocg_harness_cmd_num(c, "fx", &fx) && ocg_harness_cmd_num(c, "fy", &fy);
                if (found < 0) snprintf(err, sizeof err, "click: no such id");
                else if (at) {   /* a point of the control, as a fraction of it: the mouse, not an invoke */
                    const ocg_acc_item *it = &ocg_access_acc_last()[found];
                    hs_click_at(it->l + fx * (it->r - it->l), it->t + fy * (it->b - it->t), (int)bt, (int)n);
                } else if (ocg_access_acc_last()[found].invoke && bt == SDL_BUTTON_LEFT && n == 1)
                    on_a11y_invoke(ocg_bars_main(), ocg_access_acc_last()[found].invoke);   /* as a click would */
                else
                    hs_click_at((ocg_access_acc_last()[found].l + ocg_access_acc_last()[found].r) / 2.0,
                                (ocg_access_acc_last()[found].t + ocg_access_acc_last()[found].b) / 2.0, (int)bt, (int)n);
            } else if (ocg_harness_cmd_num(c, "x", &x) && ocg_harness_cmd_num(c, "y", &y)) {
                hs_click_at(x, y, (int)bt, (int)n);
            } else snprintf(err, sizeof err, "click: id, or x and y");
            if (cc != 0 || cs != 0 || ca != 0) ocg_ui_event_mods_set(mods_was);
        } else if (!strcmp(cmd, "move")) {
            if (ocg_harness_cmd_num(c, "x", &x) && ocg_harness_cmd_num(c, "y", &y)) hs_mouse(SDL_EVENT_MOUSE_MOTION, x, y, 0);
            else snprintf(err, sizeof err, "move: x and y");
        } else if (!strcmp(cmd, "drag")) {
            /* The left button pressed at x, y, the pointer carried to x2, y2 in
             * a few steps, and let go there, as a hand drags. */
            double x2 = 0, y2 = 0;
            if (ocg_harness_cmd_num(c, "x", &x) && ocg_harness_cmd_num(c, "y", &y) &&
                ocg_harness_cmd_num(c, "x2", &x2) && ocg_harness_cmd_num(c, "y2", &y2)) {
                hs_mouse(SDL_EVENT_MOUSE_MOTION, x, y, 0);
                hs_mouse(SDL_EVENT_MOUSE_BUTTON_DOWN, x, y, SDL_BUTTON_LEFT);
                for (int k = 1; k <= 4; k++)
                    hs_mouse(SDL_EVENT_MOUSE_MOTION, x + (x2 - x) * k / 4.0, y + (y2 - y) * k / 4.0, 0);
                hs_mouse(SDL_EVENT_MOUSE_BUTTON_UP, x2, y2, SDL_BUTTON_LEFT);
            } else snprintf(err, sizeof err, "drag: x, y, x2 and y2");
        } else if (!strcmp(cmd, "drop")) {
            /* A file dropped on the window from outside it, as the system
             * delivers one: its path. */
            char path[1024];
            if (ocg_harness_cmd_str(c, "path", path, sizeof path) && path[0]) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                e.type = SDL_EVENT_DROP_FILE;
                e.drop.windowID = SDL_GetWindowID(ocg_draw_win());
                e.drop.data = path;
                on_event(&e);
            } else snprintf(err, sizeof err, "drop: path");
        } else if (!strcmp(cmd, "compose")) {
            /* An input method's text still being composed (`s`, its caret at
             * `start`), as the desktop sends it before the text is chosen; an
             * empty `s` ends the composition. */
            double st = 0;
            ocg_harness_cmd_num(c, "start", &st);
            if (ocg_harness_cmd_str(c, "s", sv, sizeof sv) || (sv[0] = 0, 1)) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                e.type = SDL_EVENT_TEXT_EDITING;
                e.edit.windowID = SDL_GetWindowID(ocg_draw_win());
                e.edit.text = sv;
                e.edit.start = (Sint32)st;
                e.edit.length = 0;
                on_event(&e);
            }
        } else if (!strcmp(cmd, "key")) {
            double ct = 0, sh = 0, al = 0;
            ocg_harness_cmd_num(c, "ctrl", &ct); ocg_harness_cmd_num(c, "shift", &sh); ocg_harness_cmd_num(c, "alt", &al);
            if (!ocg_harness_cmd_str(c, "key", sv, sizeof sv) || !hs_key(sv, ct != 0, sh != 0, al != 0))
                snprintf(err, sizeof err, "key: an SDL key name");
        } else if (!strcmp(cmd, "text")) {
            if (ocg_harness_cmd_str(c, "s", sv, sizeof sv)) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                e.type = SDL_EVENT_TEXT_INPUT;
                e.text.windowID = SDL_GetWindowID(ocg_draw_win());
                e.text.text = sv;
                on_event(&e);
            } else snprintf(err, sizeof err, "text: s");
        } else if (!strcmp(cmd, "open_url")) {
            /* A link handed over as another launch of the app hands it (on_handoff). */
            if (ocg_harness_cmd_str(c, "url", sv, sizeof sv)) {
                char *h = malloc(strlen(sv) + 5);
                if (h) { sprintf(h, "url\n%s", sv); on_handoff(ocg_bars_main(), h); }
            } else snprintf(err, sizeof err, "open_url: url");
        } else if (!strcmp(cmd, "wheel")) {
            if (ocg_harness_cmd_num(c, "x", &x) && ocg_harness_cmd_num(c, "y", &y) && ocg_harness_cmd_num(c, "dy", &v)) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                e.type = SDL_EVENT_MOUSE_WHEEL;
                e.wheel.windowID = SDL_GetWindowID(ocg_draw_win());
                e.wheel.mouse_x = hs_pt(x); e.wheel.mouse_y = hs_pt(y);
                e.wheel.y = (float)v; e.wheel.integer_y = (int)v;
                /* Sideways too (`dx`), and with Shift held (`shift`), as a
                 * trackpad or Shift+wheel turns a wide table. */
                double hx = 0, sh = 0;
                ocg_harness_cmd_num(c, "dx", &hx);
                ocg_harness_cmd_num(c, "shift", &sh);
                e.wheel.x = (float)hx; e.wheel.integer_x = (int)hx;
                int was = ocg_ui_event_mods();
                if (sh != 0) ocg_ui_event_mods_set(SDL_KMOD_LSHIFT);
                on_event(&e);
                if (sh != 0) ocg_ui_event_mods_set(was);
            } else snprintf(err, sizeof err, "wheel: x, y and dy");
        } else if (!strcmp(cmd, "reveal")) {
            char text[512] = "";
            if (!ocg_harness_cmd_str(c, "id", sv, sizeof sv)) sv[0] = '\0';
            if (!sv[0] && !ocg_harness_cmd_str(c, "text", text, sizeof text)) text[0] = '\0';
            if ((!sv[0] && !text[0]) || !ocg_harness_cmd_num(c, "x", &x) || !ocg_harness_cmd_num(c, "y", &y) ||
                !ocg_harness_cmd_num(c, "dy", &v) || v == 0) snprintf(err, sizeof err, "reveal: id or text, x, y and dy");
            else if (!hs_reveal(sv, text, x, y, v)) snprintf(err, sizeof err, "reveal: not in the view, to either end");
        } else if (!strcmp(cmd, "platform")) {
            draw = 0;                         /* of what was asked so far */
            platform_clear = ocg_harness_cmd_num(c, "clear", &v) && v != 0;
        } else if (!strcmp(cmd, "platform_set")) {
            hs_platform_set(c, err, sizeof err);
        } else if (!strcmp(cmd, "frame")) {
            /* nothing but the frame */
        } else if (!strcmp(cmd, "tree") || !strcmp(cmd, "shot")) {
            draw = 0;                         /* of the frame already drawn */
            char of[16];                      /* "shareover": of that window, not the main one */
            shot_over = ocg_harness_cmd_str(c, "of", of, sizeof of) && !strcmp(of, "shareover");
        } else {
            snprintf(err, sizeof err, "unknown command");
        }
        ocg_harness_cmd_free(c);
        g_hs_open = outer;
        if (!open) return 0;             /* answered already, by the modal's turn */
        if (draw) {
            /* What the core has, taken in; the tick's work; one frame. */
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) on_event(&ev);   /* a visible window's own */
            if (ocg_ui_client()) oca_client_tick(ocg_ui_client());
            hs_tick();
            hs_assert_settings();
            ocg_ui_paint_now();
        }
        if (err[0]) {
            char out[160]; snprintf(out, sizeof out, "{\"ok\":false,\"error\":\"%s\"}", err);
            if (ocg_harness_reply(out, NULL, 0) != 0) rc = -1;
        } else if (!strcmp(cmd, "tree")) {
            hs_tree_reply();
        } else if (!strcmp(cmd, "platform")) {
            hs_platform_reply(platform_clear);
        } else if (!strcmp(cmd, "shot")) {
            char out[128];
            const SDL_Surface *ov = shot_over ? ocg_bars_shareover_shot() : NULL;
            const uint8_t *px = shot_over ? (ov ? ov->pixels : NULL) : g_shot;
            int w = shot_over ? (ov ? ov->w : 0) : g_shot_w, h = shot_over ? (ov ? ov->h : 0) : g_shot_h;
            size_t n = px ? (size_t)w * (size_t)h * 4u : 0;
            snprintf(out, sizeof out, "{\"ok\":true,\"frame\":%llu,\"w\":%d,\"h\":%d,\"bytes\":%zu}",
                     (unsigned long long)g_frames, px ? w : 0, px ? h : 0, n);
            if (ocg_harness_reply(out, px, n) != 0) rc = -1;
        } else {
            char out[96]; snprintf(out, sizeof out, "{\"ok\":true,\"frame\":%llu}", (unsigned long long)g_frames);
            if (ocg_harness_reply(out, NULL, 0) != 0) rc = -1;
        }
    }
    return rc;
}

#endif /* OC_HARNESS */

int main(int argc, char *argv[]) {
    oca_net_app_name(strcmp(ocg_plat_name(), "web") ? "Desktop app" : "Web app");
    ocg_ui_main_hooks()->layout_find = ocg_dispatch_main_layout_find;
    ocg_ui_main_hooks()->toast_action_perform = ocg_dispatch_main_toast_action_perform;
    ocg_ui_main_hooks()->toast_action_run = ocg_dispatch_main_toast_action_run;
    ocg_ui_main_hooks()->pdm_start = ocg_dispatch_main_pdm_start;
    ocg_ui_main_hooks()->call_forget = ocg_dispatch_main_call_forget;
    ocg_ui_main_hooks()->palette_close = ocg_dispatch_main_palette_close;
    ocg_ui_main_hooks()->open_conversation_at = ocg_dispatch_main_open_conversation_at;
    ocg_ui_main_hooks()->switch_workspace = ocg_dispatch_main_switch_workspace;
    ocg_ui_main_hooks()->permalink_follow = ocg_dispatch_main_permalink_follow;
    ocg_ui_main_hooks()->layout_signin = ocg_dispatch_main_layout_signin;
    ocg_ui_main_hooks()->app_quit = main_app_quit;
    ocg_ui_main_hooks()->main_is_conversation = ocg_dispatch_main_main_is_conversation;
    ocg_ui_main_hooks()->modal_enter = ocg_dispatch_main_modal_enter;
    ocg_ui_main_hooks()->modal_finish = ocg_dispatch_main_modal_finish;
    ocg_ui_main_hooks()->close_overlays = ocg_dispatch_main_close_overlays;
    ocg_ui_main_hooks()->select_channel = ocg_dispatch_main_select_channel;
    ocg_ui_main_hooks()->scene_scale_apply = ocg_dispatch_main_scene_scale_apply;
    ocg_ui_main_hooks()->contrast_sys_read = ocg_dispatch_main_contrast_sys_read;
    ocg_ui_main_hooks()->picker_open = ocg_dispatch_main_picker_open;
    ocg_ui_main_hooks()->picker_close = ocg_dispatch_main_picker_close;
    ocg_ui_main_hooks()->picker_choose = ocg_dispatch_main_picker_choose;
    ocg_ui_main_hooks()->picker_click = ocg_dispatch_main_picker_click;
    ocg_ui_main_hooks()->paint_now = main_paint_now;
    ocg_ui_main_hooks()->layout_natives = ocg_dispatch_main_layout_natives;
    ocg_ui_main_hooks()->dispatch = ocg_dispatch_menu_dispatch;
    ocg_ui_main_hooks()->run_kind = ocg_dispatch_menu_run_kind;
    ocg_ui_main_hooks()->pump = main_pump;
    ocg_ui_main_hooks()->confirmed = ocg_dispatch_confirm_run;
    /* The build, and nothing else: what a package's check and a person asking
     * which client is installed read, as the TUI's and the daemon's say it. */
    if (argc >= 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V"))) {
        printf("openchime %s (protocol %u)\n", OCW_BUILD_ID, (unsigned)OCW_PROTOCOL_VERSION);
        return 0;
    }
#ifdef OC_HARNESS
    /* `--harness <port> --harness-token <t> [--harness-headless]`: driven by a
     * test over a local connection (docs/details/TESTING.md §2.2c),
     * with nothing of a person's installation touched: no remembered
     * workspace, no stored session, no tray, toast or link registration. */
    int harness_port = 0, harness_headless = 0;
    const char *harness_token = NULL, *harness_host = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--harness") && i + 1 < argc) harness_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--harness-token") && i + 1 < argc) harness_token = argv[++i];
        else if (!strcmp(argv[i], "--harness-host") && i + 1 < argc) harness_host = argv[++i];
        else if (!strcmp(argv[i], "--harness-headless")) harness_headless = 1;
    }
#ifdef __EMSCRIPTEN__
    /* In a page, driven when a driver is on it (harness.web.c). The browser
     * itself is what a web flow is about, so nothing of it is stood in for: its
     * storage, its downloads and its sound are the page's own. */
    if (ocg_harness_page_driven()) {
        ocg_notify_harness_set(1);
        g_geom_applied = 1;
        /* The run's time from the start; the browser's sound and camera keep
         * their own, which is the device's. */
        ocs_clock_hold(1000000u, ocg_harness_page_wall_ms());
        /* A press is one press, however soon it follows another: a pair would
         * be made or not by the real time between them. */
        SDL_SetHint(SDL_HINT_MOUSE_DOUBLE_CLICK_TIME, "0");
    }
#endif
    if (harness_port) {
        if (!harness_token || !harness_token[0]) return 2;
        ocg_notify_harness_set(1);
        /* The desktop, its notification server and its keyring are the
         * harness's stand-ins from here on (platform.h, osnotify.h, secret.h). */
        ocg_plat_harness_on(1);
        ocp_osn_harness_on(1);
        /* A machine with no keyring at all, from its start. */
        {
            const char *kr = getenv("OPENCHIME_DEV_HARNESS_KEYRING");
            if (kr && !strcmp(kr, "off")) ocp_secret_harness_unavailable(1);
        }
        /* The run's time from the start, before anything reads the clock. */
        {
            const char *wall = getenv("OPENCHIME_DEV_HARNESS_WALL_MS");
            if (wall && *wall) ocg_plat_harness_clock_hold(strtoull(wall, NULL, 10));
        }
        /* What it draws at random, and where its sign-in listens, the same on
         * every run (ocs/random.h, signin.h). */
        {
            const char *port = getenv("OPENCHIME_DEV_HARNESS_SIGNIN_PORT");
            ocs_random_seed_harness(getenv("OPENCHIME_DEV_HARNESS_SEED"));
            oca_loopback_port_harness(port ? (unsigned)strtoul(port, NULL, 10) : 0);
            ocm_vp9enc_set_threads(1);   /* not by the cores, which show in the picture (ocm/codec.h) */
        }
        /* No name reaches DNS: those the run maps, and no other (resolve.h). */
        {
            const char *map = getenv("OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE");
            oca_resolve_harness(map ? map : "");
        }
        /* A root the run's own CA signs with, beside the built-in ones: the
         * stand-ins' names verify as a real server's would (TESTING.md §2.2c). */
        {
            const char *ca = getenv("OPENCHIME_DEV_HARNESS_CLIENT_CA");
            if (ca && *ca) ocn_tls_set_os_roots(ca);   /* the system's store, as an organisation installs its CA */
        }
        g_geom_applied = 1;          /* the window's size is the driver's, not a stored one */
        /* SDL's software renderer whatever the window, so the same settings
         * draw the same pixels; headless, the offscreen video driver. */
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
        if (harness_headless) SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
        argc = 1;
    }
#else
    /* What ships has no driven mode: asked for one, it says so and stops. */
    for (int i = 1; i < argc; i++)
        if (!strncmp(argv[i], "--harness", 9)) {
            fprintf(stderr, "openchime: %s: not in this build (the harness build has it)\n", argv[i]);
            return 2;
        }
#endif
    /* Before anything else, so a crash during startup is reported too. */
    ocg_plat_boot();

    /* Reporting the last run has to happen before this one starts
     * overwriting anything. */
    ocg_crash_crumbs_start();
    ocg_crash_crumb("start");

#ifdef OC_HARNESS
    /* Driven, the keyring is the harness's, a file in the client's own home,
     * so a client started again in the same home reconnects as a person's does. */
    if (harness_port) {
        char kr[1024];
        const char *home = getenv("HOME");
        snprintf(kr, sizeof kr, "%s/harness-keyring", home ? home : ".");
        ocg_workspaces_secret_set(ocp_secret_open_harness(kr));
    } else
#endif
    ocg_workspaces_secret_set(ocp_secret_open_os(ocs_env_secret_service()));
    oca_sidebar_opts_defaults(ocg_menu_sb());

    /* Credential resolution, uniform with the TUI:
     *   1. `openchime <workspace>` -- connect directly: a stored session, else
     *      the sign-in the workspace offers.
     *   2. A remembered workspace with a still-valid session token -- reconnect
     *      silently; the net thread reuses the stored token.
     *   3. Otherwise the in-window sign-in view, pre-filled from the book. */
    static char aws[256], acred[264];
    static char pre_ws[256], pre_user[128];
    int direct = 0;
    /* A URL on the command line -- a toast click, or a permalink from a browser
     * -- belongs to the client that is ALREADY RUNNING. Hand it over and stop. */
    if (argc >= 2 && !strncmp(argv[1], URL_SCHEME "://", sizeof URL_SCHEME + 1)) {
        if (ocg_plat_handoff("url", argv[1])) return 0;
        snprintf(ocg_dispatch_pending_url(), OCG_DISPATCH_PENDING_URL_CAP, "%s", argv[1]);
    }
    /* `--open <url>` anywhere after: the web client's ?open= (WEB.md), a link
     * followed once the page has signed in, as one given first is. */
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--open") && !strncmp(argv[i + 1], URL_SCHEME "://", sizeof URL_SCHEME + 1))
            snprintf(ocg_dispatch_pending_url(), OCG_DISPATCH_PENDING_URL_CAP, "%s", argv[i + 1]);
    /* A browser sign-in's result (ocg_plat_signin_result): the web client,
     * served again after the daemon's sign-in page sent the person back with
     * the token. The workspace is the one the page was served for (argv[1])
     * and the sign-in resumes from what was stashed on the way out. */
    static char rtoken[8192];
    /* `openchime --signin <workspace>`: sign in to that workspace through the
     * browser now, nothing typed here -- how the daemon's page starts the web
     * client (WEB.md). With a result on the platform the sign-in resumes. */
    int served = argc >= 3 && strcmp(argv[1], "--signin") == 0;
    int resume = served && ocg_plat_signin_result(rtoken, sizeof rtoken);
    /* `--signin <ws> --invite <hex>`: the page was opened by an invitation
     * link (REQ-026), and the sign-in begins with it on the sign-up form. */
    const char *served_invite = served && argc >= 5 && strcmp(argv[3], "--invite") == 0 ? argv[4] : NULL;
    if (served) {
        snprintf(aws, sizeof aws, "%s", argv[2]);
        if (!resume) {
            /* Remembered already: the stored session reconnects as it would
             * anywhere, and the sign-in page is not visited. */
            char key[288]; ocg_workspaces_ws_key(aws, key, sizeof key);
            if (ocg_workspaces_have_stored_token(key)) direct = 1;
        }
    } else if (argc >= 2) {
        /* `openchime <workspace>`: its stored session reconnects silently;
         * without one, the sign-in card for it, as a person's next step is to
         * press Sign in. */
        snprintf(aws, sizeof aws, "%s", argv[1]);
        char key[288]; ocg_workspaces_ws_key(aws, key, sizeof key);
        if (ocg_workspaces_have_stored_token(key)) direct = 1;
        else snprintf(pre_ws, sizeof pre_ws, "%s", aws);
    } else {
        int have_last = ocg_workspaces_pick_last_workspace(pre_ws, sizeof pre_ws, pre_user, sizeof pre_user);
        if (have_last && ocg_workspaces_have_stored_token(pre_ws)) {
            snprintf(aws, sizeof aws, "%s", pre_ws);   /* silent reconnect: cred stays "" */
            direct = 1;
        }
    }

    /* SYSTEM by default: match the desktop unless the user says otherwise. */
    ocg_theme_set_system_query(ocg_plat_prefers_light);
    ocg_theme_apply(OCG_THEME_SYSTEM);
    char startup_err[OCG_WORKSPACES_SI_ERR_CAP] = "";
    if (direct && !ocg_workspaces_connect_start(aws, acred)) {
        direct = 0;
        snprintf(pre_ws, sizeof pre_ws, "%s", aws);
        snprintf(startup_err, sizeof startup_err, "invalid workspace '%s'", aws);
        ocg_ui_view_set(OCG_VIEW_SIGNIN);
    }
    if (direct) {
        if (!acred[0]) ocg_workspaces_boot_other_workspaces(aws);
    } else {
        ocg_workspaces_boot_other_workspaces(NULL);
        int first = ocg_workspaces_ws_first_live(-1);
        if (first >= 0) { ocg_workspaces_ws_load(first); ocg_ui_view_set(OCG_VIEW_HOME); }
        else            { ocg_ui_view_set(OCG_VIEW_SIGNIN); }
    }

    /* A window shown by a process that does not own the foreground is not
     * activated, and SDL_RaiseWindow declines to force it unless asked: this
     * client shows late by design when it auto-connects (it waits for its
     * geometry). */
    SDL_SetHint(SDL_HINT_FORCE_RAISEWINDOW, "1");
    if (!SDL_Init(SDL_INIT_VIDEO)) return 1;
    ocg_plat_after_sdl_init();
    ocg_ui_motion_sys_read();   /* Reduce motion's Follow system (REQ-269) */
    /* High contrast's (REQ-262). Set directly rather than through
     * ocg_prefs_contrast_apply: there is no window yet to repaint. */
    ocg_ui_sys_contrast_set(ocg_plat_high_contrast());
    ocg_theme_set_high_contrast(ocg_ui_contrast_on());
    /* The quick reactions from the start, the default set until preferences
     * say otherwise: an account that has never saved any would otherwise have
     * none, and the hover strip and the menu's emoji row with them. */
    ocg_reactions_quick_rebuild();
    ocg_workspaces_app_evtype_set(SDL_RegisterEvents(1));
    /* Created hidden: when auto-connecting it is held back until the settings
     * bucket arrives so it opens where it was left rather than snapping there a
     * second later; shown immediately when there is nothing to wait for. */
    const SDL_WindowFlags win_mode = ocg_plat_window_flags();   /* the page itself, in a browser */
    ocg_bars_main()->sdl = SDL_CreateWindow("OpenChime", 1120, 820,
                                   win_mode | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!ocg_bars_main()->sdl) return 1;
    ocg_draw_win_set(ocg_bars_main()->sdl);
    if (!ocg_draw_gfx_stack_init()) return 1;
    ocg_bars_main()->ren = ocg_draw_ren(); ocg_bars_main()->g = ocg_draw_gfx();
    ocg_plat_window_attach(ocg_draw_win());
    ocg_ui_dpi_set((unsigned)(96.0f * SDL_GetWindowDisplayScale(ocg_draw_win()) + 0.5f));
    if (ocg_ui_dpi() < 48 || ocg_ui_dpi() > 480) ocg_ui_dpi_set(96);
    SDL_SetWindowMinimumSize(ocg_draw_win(), 640, 64 + 2 * (int)OCG_RAIL_IH + 3 * (int)OCG_RAIL_IH + 12);
    ocg_plat_window_caption_dark(ocg_draw_win(), !ocg_theme_is_light());
    SDL_StartTextInput(ocg_draw_win());

    /* What WM_CREATE did. The provider before anything else: a screen reader
     * may ask the moment the window exists. */
    ocp_fb_init(ocg_feedback_fb(), ocg_feedback_say);
    ocg_a11y_init(ocg_draw_win());
    ocg_dispatch_fields_create();
    ocg_composer_create(ocg_bars_main());
    {
    g_tray_live = ocg_plat_tray_init(ocg_draw_win(), "OpenChime");
    snprintf(g_aumid, sizeof g_aumid, "%s", AUMID);
    {
        unsigned tray_id = 0;
        void *th = ocg_plat_tray_notify_handle(&tray_id);
        ocp_osn_init(g_aumid, "OpenChime", th, tray_id, ocg_toasts_toast_action_cb);
    }
    /* So a toast's click has somewhere to land. Written on every start rather
     * than at install time only: a developer build, a portable copy and an
     * upgraded path all need it to point at THIS executable. */
    ocg_plat_url_scheme_register(URL_SCHEME);
    }

    if (direct) g_geom_deadline = ocg_ui_now_ms() + 1500;
    else { g_geom_applied = 1; ocg_field_show_and_focus(ocg_bars_main()); }
    if (!direct) {
        ocg_workspaces_signin_begin(ocg_bars_main(), pre_ws[0] ? pre_ws : NULL, pre_user[0] ? pre_user : NULL);
        if (startup_err[0]) {
            snprintf(ocg_workspaces_si_err(), OCG_WORKSPACES_SI_ERR_CAP, "%s", startup_err);
            ocg_ui_invalidate();
        }
    }
    if (resume) ocg_workspaces_signin_resume(ocg_bars_main(), aws, rtoken);
    else if (served && !direct) ocg_workspaces_signin_served(ocg_bars_main(), aws, served_invite);
    oca_signin_wipe(rtoken, sizeof rtoken);
    ocg_ui_invalidate();
    g_next_tick = ocg_ui_now_ms() + TICK_MS;
#ifdef OC_HARNESS
    if (ocg_notify_harness()) {
        /* Driven: the window as a person would see it unless headless, and
         * one frame per command from here on, no loop of its own. */
        if (harness_headless) SDL_HideWindow(ocg_draw_win());
        hs_park_pointer();
        ocg_ui_paint_now();
        if (ocg_harness_dial(harness_host, harness_port, harness_token) != 0) ocg_modal_quit_set(1);
    }
#endif
    while (!ocg_modal_quit()) main_pump();

    on_destroy(ocg_bars_main());
    /* Teardown mirrors ocg_draw_gfx_stack_init: caches, formats, contexts, SDL. */
    ocg_msgtext_mlay_drop_all();
    ocg_draw_thumbs_drop();
    ocg_composer_ed_invalidate_layout();
    ocg_draw_fmts_release();
    if (ocg_draw_st()) st_ctx_destroy(ocg_draw_st());
    if (ocg_draw_gfx()) ocg_gfx_destroy(ocg_draw_gfx());
    if (ocg_draw_ren()) SDL_DestroyRenderer(ocg_draw_ren());
    if (ocg_draw_win()) SDL_DestroyWindow(ocg_draw_win());
    ocg_plat_quit();
    SDL_Quit();
    ocp_secret_free(ocg_workspaces_secret());
    return 0;
}

/* The frame around the scene's panel: its margin at the right and the bottom,
 * and the panel's top-left corner rounded by masking it, row by device row, in
 * the frame's colour. Drawn after the scene, in its coordinates. */
static void frame_draw(ocg_gfx *rt, float W, float H) {
    if (ocg_ui_scene_inset() <= 0) return;
    float in = ocg_ui_scene_inset();
    ocg_draw_fill(rt, ocg_draw_rf(W, -OCG_TOPBAR_H, W + in, H + in), OCG_COL_RAIL);
    ocg_draw_fill(rt, ocg_draw_rf(0, H, W + in, H + in), OCG_COL_RAIL);
    float r = FRAME_R, step = 96.0f / (float)ocg_ui_dpi();   /* one device row */
    for (float y = 0; y < r; y += step) {
        float cy = r - (y + step / 2), dx = r - sqrtf(r * r - cy * cy);
        if (dx > 0) ocg_draw_fill(rt, ocg_draw_rf(OCG_RAIL_W, y, OCG_RAIL_W + dx, y + step), OCG_COL_RAIL);
    }
}

/* Draw the whole UI through `rt` (the window's gfx, for painting and for test
 * shots alike). Caller wraps this in ocg_gfx_begin/ocg_gfx_end. */
static void render_scene(ocg_gfx *rt, const oca_model *m, float W, float H) {
    ocg_lightbox_watch();
    ocg_draw_drawn_reset();              /* what this frame draws for reading, and nothing older (draw.h) */
    oca_model_use_linkifiers(ocg_ui_model());   /* the open workspace's linkifiers, for its messages (MARKDOWN.md §4) */
    ocg_ui_shell_scale_update(W, H);   /* the shell's furniture is capped by the window */
    ocg_calls_call_rects_reset();         /* the call's hit-boxes, for the same reason as below */
    /* A ROW BELONGS TO THE FRAME THAT DREW IT. Both arrays are emptied here,
     * before anything is drawn, so an entry can only exist because this frame
     * laid it out. The transcript repopulates the first and the Home sidebar
     * the second; every view that draws neither leaves them empty, which is the
     * truth about what is on screen.
     *
     * The gap was not theoretical, and it was found twice. The published scene
     * walks both arrays, so a view with no transcript offered a screen reader
     * the LAST conversation's messages at the coordinates they held in it, and
     * the Files view offered Threads, Drafts and People while its own channel
     * column stood in their place. The layout fit check is built from that same
     * scene, so it compared those phantoms against the rows really on screen
     * and reported collisions nobody could see -- and, worse, reported the
     * views clean where it should not have.
     *
     * Gating each CONSUMER would have fixed the ones that exist today and left
     * the next one to rediscover this. An array that is empty unless drawn
     * cannot be read stale by anybody, which is why the reset is here and not
     * at the call sites. Anything else the scene accumulates per frame belongs
     * in this block for the same reason.
     *
     * THE CONVERSATION LIST IS THE THIRD OF THESE, and it is why the paragraph
     * above is written as a rule rather than as two special cases. Admin fills
     * the window and draws no sidebar at all, so it inherited whatever the last
     * view with one had left behind and offered a screen reader channels that
     * were not on screen. Each of the three was found separately, by a
     * different route -- and each was the same sentence: an array filled during
     * a draw and cleared only by that draw.
     *
     * THE CONVERSATION HEADER'S BUTTONS ARE THE FOURTH, found the same way. The
     * Files view draws its own header with an Upload button where the listen
     * button sits, and the channel header's rect outlived the frame that drew
     * it -- so the fit check paired a button nobody could see with the one
     * really there. A rect is a hit-box as much as a row is.
     *
     * THE RAIL IS THE FIFTH. The sign-in card draws no rail, so signing out of
     * the only workspace left the last session's rows behind, Admin among them,
     * and the published scene asked the model that had just gone about Admin's
     * alerts: a crash on Windows, and a read of whatever is at that address on
     * the web. */
    ocg_sidebar_n_navrows_set(0);
    ocg_history_n_msgrows_set(0);
    ocg_msgtext_n_tabhits_set(0);          /* the grids of tables (MARKDOWN.md §1a) */
    ocg_sidebar_n_shelf_set(0);
    ocg_shortcuts_n_rows_set(0);
    ocg_sidebar_sb_unread_chip_set(ocg_draw_rf(0, 0, 0, 0));
    /* (the call header's own button is cleared by ocg_calls_call_rects_reset above) */
    ocg_header_listen_btn_set(ocg_draw_rf(0, 0, 0, 0)); ocg_header_memchip_set(ocg_draw_rf(0, 0, 0, 0));
    /* The caller cleared to OCG_COL_BASE via ocg_gfx_begin; grayscale text AA and
     * the DIP scale live inside the gfx/sdltext layers (ARCH-106/107). */
    /* Sign-in owns the whole window only when there is nothing behind it. With a
     * workspace still connected the shell stays on screen, dimmed, so adding or
     * re-entering a workspace never blanks an app you are already using. */
    int si_over = (ocg_ui_view() == OCG_VIEW_SIGNIN) && ocg_dispatch_shell_visible();
    if (ocg_ui_view() == OCG_VIEW_SIGNIN && !si_over) {
        ocg_workspaces_draw_signin(rt, W, H);
        ocg_draw_layer_up();                 /* a dialog is drawn over what came before */
        ocg_dispatch_draw_modal(rt, m, W, H);   /* a certificate to judge, over the card */
        ocg_toasts_draw_toasts(rt, W, H);    /* the notices too: "Fingerprint copied" was never seen here */
        return;
    }
    if (!m) return;
    ocg_ui_ensure_selection(m);
    ocg_appviews_watch(m);                        /* an app's modal opened shows the pane */
    ocg_ui_sidebar_window_set(W, H);              /* the sidebar keeps the conversation's room */
    if (ocg_ui_scene_dy() > 0) ocg_header_draw_topbar(rt, m, W + ocg_ui_scene_inset());   /* above the scene's zero, the frame's width */
    ocg_sidebar_draw_rail(rt, m, H + ocg_ui_scene_inset());

    if (ocg_dispatch_shell_visible()) {
        float main_x = OCG_RAIL_W + OCG_SIDEBAR_W;
        float members = ocg_ui_members_w(W);
        float main_r = W - members, main_w = main_r - main_x;
        switch (ocg_dispatch_sidebar_kind()) {
            case OCG_SBK_DMS:      ocg_sidebar_draw_dm_list(rt, m, H);       break;
            case OCG_SBK_ACTIVITY: ocg_activity_draw_activity_list(rt, m, H); break;
            default:           ocg_sidebar_draw_sidebar(rt, m, H);       break;
        }
        int dm_index0 = ocg_ui_dm_index_view();
        /* A header in every state: the DMs person list draws its own. */
        ocg_header_draw_header(rt, m, main_x, main_w);
        float th = dm_index0 ? 0 : ocg_header_draw_tabbar(rt, m, main_x, main_w);
        float bh = ocg_header_draw_banner(rt, m, main_x, main_w, th);  /* pushes the transcript down */
        bh += ocg_calls_draw_e2e_strip(rt, m, main_x, main_w, OCG_EMOJI_HEADER_H + th + bh);   /* and so does this */
        bh += ocg_calls_draw_call_banner(rt, m, main_x, main_w, OCG_EMOJI_HEADER_H + th + bh); /* ...and a call going on in it */
        ocg_toasts_toast_area_l_set(main_x); ocg_toasts_toast_area_r_set(main_x + main_w);
        ocg_toasts_toast_area_t_set(OCG_EMOJI_HEADER_H + th + bh);
        {
            /* In the DMs view, with no conversation picked, the middle column
             * says how to start one: that is what makes it a destination rather
             * than Home with a section folded. */
            int dm_index = ocg_ui_dm_index_view();
            if (dm_index) {
                /* Under the header and any banner, as a conversation's transcript is. */
                ocg_rectf below = ocg_draw_rf(main_x, OCG_EMOJI_HEADER_H + th + bh, main_r, H - ocg_emoji_composer_h());
                ocg_draw_overlay_empty(rt, below, "Pick a conversation, or start a new one.");
            } else {
                /* A split takes the right of the column, under the header (split.h). */
                int split = ocg_split_channel() && ocg_ui_main_is_conversation() && !m->thread_open;
                float tr = split ? ocg_split_left(main_x, main_r) : main_r;
                draw_transcript(rt, m, ocg_draw_rf(main_x, OCG_EMOJI_HEADER_H + th + bh, tr, H - ocg_emoji_composer_h()));
                if (split) ocg_split_draw(rt, m, ocg_draw_rf(tr, OCG_EMOJI_HEADER_H + th, main_r, H));
                else if (m->thread_open && ocg_split_channel()) ocg_split_close();   /* a thread takes the column */
            }
        }
        /* ocg_ui_main_is_conversation(), not just the DM index: the editor (a RichEdit
         * then) hid itself under the Files/Pins/About tabs and search, but the
         * box, its buttons and the send arrow were still PAINTED there — an
         * input you cannot type into. One predicate now decides both. */
        if (ocg_ui_main_is_conversation())
            ocg_composer_draw_composer(rt, main_x, ocg_split_left(main_x, main_r) - main_x, H);
        ocg_composer_draw_autocomplete(rt, main_x, main_w, H);
        if (!ocg_emoji_picker_floats())
            ocg_emoji_draw_emoji_picker(rt, main_x, main_w, H);
        if (members > 0) ocg_members_draw_members(rt, m, W, H);
        else ocg_members_mem_hits_clear();
        /* A labelled link's real address, beside the pointer (MARKDOWN.md §4). */
        if (g_link_hover_lab && g_link_hover[0]) {
            char shown[96];
            size_t ul = strlen(g_link_hover);
            if (ul > 80) snprintf(shown, sizeof shown, "%.77s...", g_link_hover);
            else         snprintf(shown, sizeof shown, "%s", g_link_hover);
            float px = (float)g_link_hover_x, py = (float)g_link_hover_y - 8.0f;
            ocg_draw_tip(rt, ocg_draw_rf(px, py, px, py), shown, NULL, 0, W);
        }
        /* The header's and the pane's icon-only buttons' names, over both. */
        if (g_chtip && ocg_ui_now_ms() - g_chtip_since >= OCG_FMT_TIP_MS) {
            ocg_rectf tb = g_chtip == 1 ? ocg_header_addppl_btn() : g_chtip == 2 ? ocg_members_grp_plus() :
                       g_chtip == 3 ? ocg_header_hist_back_btn() : g_chtip == 5 ? ocg_members_mem_addppl() : ocg_header_hist_fwd_btn();
            const char *tt = g_chtip == 1 ? "Add people" : g_chtip == 2 ? "Add a group" :
                             g_chtip == 3 ? "Back (Alt+Left)" : g_chtip == 5 ? "Add person" :
                             "Forward (Alt+Right)";
            if (tb.right > tb.left) ocg_draw_tip_below(rt, tb, tt, 0, W);
        }
        /* The summary pane's hover names and citation card, over everything. */
        ocg_summary_draw_summary_float(rt, m, W, H);
    } else {
        /* A modal's picker belongs to the modal, not the composer, and the
         * modal opens from any view — it must survive this branch. New message
         * keeps the composer's: it borrows the composer's editor. */
        if (ocg_ui_view() != OCG_VIEW_NEWMSG) {
            ocg_composer_n_ac_set(0);
            if (!ocg_emoji_picker_floats()) ocg_ui_pick_open_set(0);
        }
        ocg_header_banner_on_set(0);
        ocg_rectf reg = ocg_draw_rf(OCG_RAIL_W, 0, W, H);
        switch (ocg_ui_view()) {
            /* Files is the one non-transcript view with a second column of its
             * own, so it narrows the region rather than taking the
             * whole width — ocg_dispatch_sidebar_kind() says OCG_SBK_FILES to match. */
            case OCG_VIEW_FILES:
                ocg_files_draw_files_sidebar(rt, m, H);
                ocg_files_draw_files_view(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, W, H));
                break;
            case OCG_VIEW_LATER:
                /* Files-shaped: its own channel column, narrowed region. */
                ocg_sidebar_draw_later_sidebar(rt, m, H);
                ocg_thread_draw_later(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, W, H));
                break;
            case OCG_VIEW_NEWMSG: {
                ocg_sidebar_draw_sidebar(rt, m, H);
                ocg_composer_draw_newmsg(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, W, H));
                /* The composer's popovers, for the editor this pane borrows:
                 * the mention list above the message box, the emoji picker
                 * below it (each placed by the bottom edge it is given). Not
                 * drawn, the Emoji and @ buttons opened nothing anyone saw. */
                float nx = OCG_RAIL_W + OCG_SIDEBAR_W;
                ocg_rectf ed = ocg_composer_nm_ed();
                ocg_composer_draw_autocomplete(rt, nx, (float)W - nx, ed.top + ocg_emoji_composer_h());
                if (!ocg_emoji_picker_floats()) {
                    float pb = ed.bottom + OCG_UIS(12) + 300 + ocg_emoji_composer_h();
                    ocg_emoji_draw_emoji_picker(rt, nx, (float)W - nx, pb <= (float)H ? pb : (float)H);
                }
                break; }
            case OCG_VIEW_DIRECTORY: {
                ocg_sidebar_draw_sidebar(rt, m, H);
                float pw = ocg_ui_members_w(W);           /* a person's card, beside the list */
                ocg_members_draw_directory(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, W - pw, H));
                if (pw > 0) ocg_members_draw_members(rt, m, W, H);
                else ocg_members_mem_hits_clear();
                break;
            }
            case OCG_VIEW_CALLS:
                ocg_sidebar_draw_sidebar(rt, m, H);
                ocg_calls_draw_calls_home(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, W, H));
                break;
            case OCG_VIEW_CALL:
            case OCG_VIEW_CALLPAGE: {
                /* The Home sidebar stays, like Threads: the Calls row you came
                 * from is in it (REQ-303). The call's chat sits on the right,
                 * its messages and its composer, unless folded away. */
                ocg_sidebar_draw_sidebar(rt, m, H);
                float px = ocg_ui_call_chat_left(W);
                g_call_chat_px = px;
                if (ocg_ui_view() == OCG_VIEW_CALL) ocg_calls_draw_call_view(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, px > 0 ? px : W, H));
                else ocg_calls_draw_call_page(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, px > 0 ? px : W, H));
                if (px > 0) {
                    ocg_draw_fill(rt, ocg_draw_rf(px, 0, W, H), OCG_COL_BASE);
                    ocg_draw_fill(rt, ocg_draw_rf(px, 0, px + 1, H), OCG_COL_BORDER);
                    char lbl[32];
                    snprintf(lbl, sizeof lbl, "Chat");
                    ocg_draw_fill(rt, ocg_draw_rf(px + 1, 0, W, OCG_EMOJI_HEADER_H), OCG_COL_HEADER);
                    ocg_draw_text(rt, lbl, ocg_draw_ui_b(), ocg_draw_rf(px + 20, 0, W - 20, OCG_EMOJI_HEADER_H), OCG_COL_TEXT);
                    ocg_draw_fill(rt, ocg_draw_rf(px + 1, OCG_EMOJI_HEADER_H - 1, W, OCG_EMOJI_HEADER_H), OCG_COL_BORDER);
                    draw_transcript(rt, m, ocg_draw_rf(px + 1, OCG_EMOJI_HEADER_H, W, H - ocg_emoji_composer_h()));
                    ocg_composer_draw_composer(rt, px + 1, W - px - 1, H);
                    ocg_composer_draw_autocomplete(rt, px + 1, W - px - 1, H);
                }
                break;
            }
            case OCG_VIEW_THREADS:
                /* Same shape as Drafts: the Home sidebar stays, because this is a
                 * destination reached from a row in it. */
                ocg_sidebar_draw_sidebar(rt, m, H);
                ocg_thread_draw_threads(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, W, H));
                break;
            case OCG_VIEW_DRAFTS:
                /* The Home sidebar STAYS (REQ-228): this pane is reached from a
                 * row in it, that row is highlighted while you are here, and
                 * Slack keeps the conversation list beside it throughout. Same
                 * shape as Files and Later — sidebar plus a narrowed region. */
                ocg_sidebar_draw_sidebar(rt, m, H);
                ocg_thread_draw_drafts(rt, m, ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W, 0, W, H));
                break;
            case OCG_VIEW_ADMIN:         ocg_admin_draw_admin(rt, m, reg); break;
            default:                 ocg_thread_draw_stub_view(rt, reg, "OpenChime", ""); break;
        }
        ocg_members_mem_hits_clear();
    }
    ocg_composer_draw_pastechoice(rt, W, H);   /* the paste chooser floats over the ocg_field it pastes into */
    if (!ocg_ui_modal_open()) ocg_msgtext_time_tip_draw(rt, W);   /* a time token's full date, over what it is in */
    if (!ocg_ui_modal_open() && !ocg_ui_menu()) ocg_msgtext_alt_tip_draw(rt, W);   /* a hovered image's description */
    if (!ocg_ui_modal_open()) ocg_calls_call_tips_draw(rt, m, W);   /* what a call's Mute and the header's phone do */
    if (!ocg_ui_modal_open()) ocg_msgtext_replier_tip_draw(rt, W);   /* a thread replier's name */
    ocg_draw_layer_up();                 /* a dialog is drawn over what came before */
    if (!si_over) ocg_dispatch_draw_modal(rt, m, W, H);  /* your-account surfaces, over a dimmed shell */
    ocg_composer_draw_video_overlay(rt, m, W, H);   /* the recording card and the player; menus float above */
    ocg_calls_draw_share_full(rt, m, W, H);      /* a shared screen, full screen, when asked for */
    ocg_sidebar_draw_more_flyout(rt);   /* floats over the pane when open */
    ocg_palette_draw_palette(rt, m, W, H);   /* the palette dims and covers the app */
    if (!ocg_ui_modal_open() && !ocg_ui_pal_open()) ocg_tour_draw(rt, W, H);   /* the first-run tour, over the app */
    ocg_draw_layer_up();             /* ...and a menu over that */
    ocg_menu_draw_menu(rt, H);       /* dropdown menus float on top of everything */
    ocg_menu_draw_submenu(rt, W, H); /* ...and the pause flyout above its menu */
    ocg_field_draw_time_picker(rt, W, H);   /* ...and the time dropdown above the overlay it belongs to */
    if (ocg_emoji_picker_floats())    /* a modal's emoji picker floats over its card,
                             * exactly like the time dropdown over the
                             * notifications sheet */
        ocg_emoji_draw_emoji_picker(rt, 0, W, H);
    if (si_over) {          /* the sign-in card, over a dimmed live shell */
        ocg_rectf all = ocg_draw_rf(0, 0, W, H);
        ocg_gfx_fill(rt, ocg_draw_gr(all), 0x000000, 0.55f);
        ocg_workspaces_draw_signin(rt, W, H);
        ocg_draw_layer_up();                 /* a dialog is drawn over what came before */
        ocg_dispatch_draw_modal(rt, m, W, H);   /* ...and a certificate to judge over that */
    }
    ocg_lightbox_draw_lightbox(rt, W, H);   /* the expanded image covers everything */
    ocg_toasts_draw_toasts(rt, W, H);  /* …and failure notices float above even those */
}

static void main_paint(ocg_window *hwnd) {
    if (!ocg_draw_gfx() || !ocg_draw_st()) return;
    ocg_gfx *rt = ocg_draw_gfx();
    /* The top bar is the shell's: shown with a workspace, not on the sign-in
     * card (which, over a live shell, dims it anyway). Decided before the size
     * is read, since the scene is told the window less the bar. */
    ocg_ui_scene_dy_set((ocg_ui_client() && ocg_ui_view() != OCG_VIEW_SIGNIN) ? OCG_TOPBAR_H : 0.0f);
    ocg_ui_scene_inset_set(ocg_ui_scene_dy() > 0 ? FRAME_INSET : 0.0f);
    ocg_gfx_set_origin(rt, 0, ocg_ui_scene_dy());
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    /* DIPs, not pixels — the scene is authored device-independent and the
     * gfx/sdltext scale (DPI x zoom) maps it at the seam. */
    ocg_ui_scene_scale_apply();
    float W = OCG_DIPF(rc.right - rc.left), H = OCG_DIPF(rc.bottom - rc.top);
    const oca_model *m = ocg_ui_model();

    /* The box fits its text before anything is drawn against its height -- the
     * transcript above it, the popovers anchored to it. */
    if (ocg_ui_main_is_conversation()) ocg_composer_refit(hwnd);
    ocg_gfx_begin(rt, OCG_COL_BASE);
    ocg_history_msglist_drawn_set(0);
    /* The hover strip belongs to the frame that drew it. ocg_msgtext_draw_msglist clears and
     * refills it whenever it runs, so the only way it goes stale is a frame where
     * no message list runs at all -- and then the chips were published over Files,
     * Threads and People, at coordinates nothing painted. Cleared here, the strip
     * is empty unless this frame put something in it. */
    ocg_msgtext_n_hrx_set(0); ocg_msgtext_hrx_mid_set(0);
    ocg_field_caret_placed_set(0);
    ocg_msgtext_n_timehits_set(0);
    ocg_msgtext_n_replierhits_set(0);
    /* The reader's clock, which the model's excerpts use too. */
    if (m) oca_model_set_clock12((oca_model *)m, !ocg_ui_pref_time24());
    ocg_msgtext_n_splhits_set(0);
    ocg_msgtext_n_morehits_set(0);
    ocg_msgtext_n_sephits_set(0);
    ocg_msgtext_n_snip_hits_set(0);
    ocg_msgtext_clip_hits_reset();
    ocg_msgtext_n_todohits_set(0);
    render_scene(rt, m, W, H);
    frame_draw(rt, W, H);
    if (!ocg_field_caret_placed()) ocg_composer_ed_caret_kill();   /* no ocg_field drew a caret this frame */
    /* Boxes placed against chrome the scene just measured, so they can only be
     * positioned after the scene is laid out. `ocg_ui_layout_find` is here for a
     * different reason: it has to react to a menu opening, which is not a
     * relayout and so never reached it. */
    ocg_ui_layout_natives(hwnd);
    ocg_access_a11y_publish_scene(m);   /* describe what was just drawn (ARCH-99) */
    if (g_rehearse) {              /* a sync round's: drawn, never shown or counted */
        ocg_gfx_set_origin(rt, 0, 0);
        return;
    }
#ifdef OC_HARNESS
    g_frames++;
#ifndef __EMSCRIPTEN__                        /* a page's pixels are the browser's to give (harness.web.c) */
    if (ocg_notify_harness()) {               /* the frame as drawn, before it is shown */
        SDL_Surface *sf = SDL_RenderReadPixels(ocg_draw_ren(), NULL);
        SDL_Surface *cv = sf ? SDL_ConvertSurface(sf, SDL_PIXELFORMAT_RGBA32) : NULL;
        if (cv) {
            size_t need = (size_t)cv->w * (size_t)cv->h * 4u;
            uint8_t *nb = realloc(g_shot, need);
            if (nb) {
                g_shot = nb; g_shot_w = cv->w; g_shot_h = cv->h;
                for (int y = 0; y < cv->h; y++)
                    memcpy(g_shot + (size_t)y * (size_t)cv->w * 4u,
                           (const uint8_t *)cv->pixels + (size_t)y * (size_t)cv->pitch, (size_t)cv->w * 4u);
            }
        }
        if (cv) SDL_DestroySurface(cv);
        if (sf) SDL_DestroySurface(sf);
    }
#endif
#endif
    ocg_gfx_end(rt);
    ocg_gfx_set_origin(rt, 0, 0);   /* the scene's origin is this paint's alone */
    ocg_plat_frame_shown();
}

static void bar_hover(ocg_window *w, int mx, int my) {
    int ix = ocg_bars_bar_ix(w), h = -1;
    for (int i = 0; i < 2; i++) if (ocg_draw_in_rect(ocg_bars_bar_btn_r()[ix][i], mx, my)) h = i;
    if (h == ocg_bars_bar_hover()[ix]) return;
    ocg_bars_bar_hover()[ix] = h;
    if (ix) ocg_bars_sharebar_paint(); else ocg_bars_recbar_paint();
}

static void bar_click(ocg_window *w, int mx, int my) {
    int ix = ocg_bars_bar_ix(w);
    for (int i = 0; i < 2; i++)
        if (ocg_draw_in_rect(ocg_bars_bar_btn_r()[ix][i], mx, my)) {
            if (ix)          ocg_ui_command(ocg_bars_main(), OCG_CC_SHARE_STOP);
            else if (i == 0) { if (ocg_bars_recbar_stop_on()) ocg_composer_vm_command(ocg_bars_main(), OCG_VMC_STOP); }
            else             ocg_composer_vm_command(ocg_bars_main(), OCG_VMC_DISCARD);
            return;
        }
}

/* The deliberate exit. Everything that ends the process comes through here, so
 * the unsent-outbox question is asked once and in one place — it used to live in
 * WM_CLOSE, which no longer means "quit". */
static void main_app_quit(ocg_window *hwnd) {
    g_quitting = 1;
    if (hwnd) {
        if (ocg_ui_sel()) ocg_composer_draft_flush(ocg_ui_sel());
        if (ocg_dispatch_geom_capture(hwnd) && g_geom_applied) ocg_prefs_save();
        on_close_request(hwnd);
    }
}

static void draw_transcript(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    for (int k = 0; k < 3; k++) g_empty_cards[k] = ocg_draw_rf(0, 0, 0, 0);
    /* Offline, what was loaded stays readable under the banner, which says why
     * and when it will try again; only a conversation with nothing loaded has an
     * empty state. Sending waits in the composer (ocg_composer_send). */
    if (!m->authed) {
        const oca_channel *oc = ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
        if (!oc || !oc->n_msgs) {
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Nothing loaded for this conversation yet. It appears once you are back online.",
                      ocg_draw_ui(), reg, OCG_COL_FAINT);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            return;
        }
    }
    if (m->thread_open)    { ocg_thread_draw_thread(rt, m, reg);    return; }
    if (m->search_open)    { ocg_search_draw_search(rt, m, reg);    return; }
    if (m->pinlist_open)   { ocg_thread_draw_pinlist(rt, m, reg);   return; }
    if (m->filelist_open)  { ocg_files_draw_filelist(rt, m, reg);  return; }
    if (ocg_ui_tab() == OCG_TAB_ABOUT) { ocg_about_draw_about(rt, m, reg);    return; }
    if (ocg_ui_tab() == OCG_TAB_LINK)  { ocg_linktab_draw(rt, m, reg);        return; }
    if (m->weblist_open)   { ocg_admin_draw_weblist(rt, m, reg);   return; }
    if (m->storage_open)   { ocg_admin_draw_storage(rt, m, reg, 0);   return; }
    if (m->audit_open)     { ocg_admin_draw_audit(rt, m, reg, 0);     return; }

    const oca_channel *c = ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    if (c && c->forgotten && !c->e2e) c = NULL;     /* a private channel they are out of */
    if (!c) {
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Select a channel to start reading.", ocg_draw_ui(), reg, OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        return;
    }
    if (c->n_msgs == 0) {
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        if (c->kind != OCW_CHANNEL_KIND || c->call_id) {
            ocg_draw_text(rt, "No messages yet: say hello.", ocg_draw_ui(), reg, OCG_COL_MUTED);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            return;
        }
        /* A new channel: what to set up first, each card the action it names
         * (CLIENT.md, "Getting started"); gone with its first message. */
        float cy = (reg.top + reg.bottom) / 2 - 70;
        ocg_draw_text(rt, "No messages yet: say hello, or set it up first.", ocg_draw_ui(),
                      ocg_draw_rf(reg.left, cy, reg.right, cy + 24), OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        static const char *const CARD[3] = { "Add people", "Add a description", "Add a bookmark" };
        static const char *const CID[3] = { "empty.add_people", "empty.description", "empty.bookmark" };
        float gap = 12, cw = ((reg.right - reg.left) - 48 - 2 * gap) / 3;
        if (cw > 170) cw = 170;
        float total = 3 * cw + 2 * gap;
        float x0 = (reg.left + reg.right) / 2 - total / 2;
        for (int k = 0; k < 3; k++) {
            ocg_rectf b = ocg_draw_rf(x0 + k * (cw + gap), cy + 40, x0 + k * (cw + gap) + cw, cy + 100);
            int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, CARD[k], ocg_draw_ui(), ocg_draw_rf(b.left + 6, b.top + 20, b.right - 6, b.bottom), OCG_COL_TEXT);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            ocg_draw_control(CID[k], CARD[k], b);
            g_empty_cards[k] = b;
        }
        return;
    }

    /* Seen-by footer (REQ-090): who (besides us) has read the last message. */
    uint64_t seen[8];
    size_t ns = oca_model_seen_by(m, ocg_ui_sel(), c->msgs[c->n_msgs - 1].message_id,
                                 m->user_id, seen, 8);
    if (ns > 0) {
        char line[224];
        int off = snprintf(line, sizeof line, "\xE2\x9C\x93 Seen by ");
        size_t show = ns < 3 ? ns : 3;
        for (size_t i = 0; i < show && off < (int)sizeof line - 32; i++) {
            const char *nm = oca_model_user_name(m, seen[i]);
            off += snprintf(line + off, sizeof line - off, "%s%s",
                            i ? ", " : "", (nm && nm[0]) ? nm : "someone");
        }
        if (ns > show) off += snprintf(line + off, sizeof line - off, " +%zu", ns - show);
        ocg_rectf lr = reg; lr.bottom -= 20;
        ocg_msgtext_draw_msglist(rt, m, c->msgs, c->n_msgs, lr, OCG_MSGLIST_MAIN);
        ocg_transcript_publish_links(lr);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(reg.left + 72, reg.bottom - 20, reg.right - 20, reg.bottom),
                  OCG_COL_FAINT);
        return;
    }
    ocg_msgtext_draw_msglist(rt, m, c->msgs, c->n_msgs, reg, OCG_MSGLIST_MAIN);
    ocg_transcript_publish_links(reg);
}

static void on_rclick(ocg_window *hwnd, int x, int y) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    if (y < 0) return;                   /* the top bar has no menu of its own */
    {   /* A bookmark's menu: open, copy, and for those who may, edit, move, remove. */
        int nb = 0;
        const ocg_bm_chip *bc = ocg_header_bm_chips(&nb);
        for (int i = 0; i < nb; i++)
            if (ocg_draw_in_rect(bc[i].r, (float)x, (float)y)) { ocg_dispatch_bookmark_menu(hwnd, bc[i].ix, (float)x, (float)y); return; }
        bc = ocg_header_link_tabs(&nb);
        for (int i = 0; i < nb; i++)
            if (ocg_draw_in_rect(bc[i].r, (float)x, (float)y)) { ocg_dispatch_bookmark_menu(hwnd, bc[i].ix, (float)x, (float)y); return; }
        for (int t = 0; t < OCG_TAB_COUNT; t++)
            if (ocg_draw_in_rect(ocg_header_tab_r()[t], (float)x, (float)y)) { ocg_dispatch_tabs_menu(hwnd, (float)x, (float)y); return; }
    }

    /* An underlined word in the message box: its suggestions. */
    if (ocg_composer_spell_menu(hwnd, (float)x, (float)y)) return;
    /* A rail view: hide it (never Home), or arrange the rail in Preferences. */
    if ((float)x < OCG_RAIL_W) {
        for (int i = 0; i < ocg_sidebar_n_navrows(); i++)
            if ((float)y >= ocg_sidebar_navrows()[i].top && (float)y < ocg_sidebar_navrows()[i].bot) {
                int act = ocg_sidebar_navrows()[i].act, is_view = 0;
                for (int k = 0; k < OCG_RAIL_N_ITEMS; k++) if (ocg_ui_rail_items[k].act == act) is_view = 1;
                if (!is_view) return;
                ocg_menu_n_mi_set(0);
                if (act != OCG_VIEW_HOME) OCG_MI_ITEM(OCG_RAIL_CMD_HIDE, "Hide from navigation");
                OCG_MI_ITEM(OCG_RAIL_CMD_CUSTOMIZE, "Customize navigation\xE2\x80\xA6");
                ocg_ui_menu_set(OCG_MENU_RAIL); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
                ocg_menu_target_set((uint64_t)act); ocg_menu_target2_set(0);
                ocg_menu_w_set(OCG_UIS(240));
                ocg_menu_x_set((float)x); ocg_menu_y_set((float)y);
                float mh = 12; for (int k = 0; k < ocg_menu_n_mi(); k++) mh += ocg_menu_item_h(ocg_menu_mi()[k].kind);
                ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
                if (ocg_menu_y() + mh > OCG_DIPF(rc.bottom) - 8) ocg_menu_y_set(OCG_DIPF(rc.bottom) - 8 - mh);
                ocg_ui_invalidate();
                return;
            }
        return;
    }
    /* Sidebar channel rows -> channel menu. */
    if (x >= OCG_RAIL_W && x <= OCG_RAIL_W + OCG_SIDEBAR_W) {
        for (int i = 0; i < ocg_shortcuts_n_rows(); i++)
            if ((float)y >= ocg_shortcuts_rows()[i].top && (float)y < ocg_shortcuts_rows()[i].bot) {
                /* Right-clicking a header opens the same menu as its kebab. */
                if (ocg_shortcuts_rows()[i].header) ocg_sidebar_open_section_menu(hwnd, ocg_shortcuts_rows()[i].sec);
                else if (ocg_sidebar_sel_n() >= 2 && ocg_sidebar_sel_has(ocg_shortcuts_rows()[i].cid))
                    ocg_sidebar_bulk_menu_open(hwnd, (float)x, (float)y);     /* all of them */
                else ocg_menu_show_channel_menu(hwnd, m, ocg_shortcuts_rows()[i].cid, (float)x, (float)y);
                return;
            }
        return;
    }
    /* A draft's row: open it, or delete it. */
    if (ocg_ui_view() == OCG_VIEW_DRAFTS && ocg_thread_dtab() == OCG_DTAB_DRAFTS) {
        for (int i = 0; i < ocg_activity_n_listrows(); i++)
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, (float)x, (float)y)) {
                ocg_dispatch_dmenu_cid_set(ocg_activity_listrows()[i].cid);
                ocg_dispatch_dmenu_root_set(ocg_activity_listrows()[i].root);
                ocg_dispatch_dmenu_did_set(ocg_activity_listrows()[i].did);
                ocg_menu_n_mi_set(0);
                OCG_MI_SECTION("DRAFT");
                OCG_MI_ITEM(DRAFT_CMD_OPEN, "Open");
                OCG_MI_ITEM(DRAFT_CMD_DELETE, "Delete draft");   /* at once, with Undo: no dialog follows */
                ocg_ui_menu_set(OCG_MENU_DRAFT); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
                ocg_menu_target_set(ocg_dispatch_dmenu_cid()); ocg_menu_target2_set(ocg_dispatch_dmenu_root());
                ocg_menu_w_set(OCG_UIS(220));
                ocg_menu_x_set((float)x); ocg_menu_y_set((float)y);
                {   /* On screen, as the message menu keeps itself. */
                    float mh = 12; for (int k = 0; k < ocg_menu_n_mi(); k++) mh += ocg_menu_item_h(ocg_menu_mi()[k].kind);
                    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
                    float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
                    if (ocg_menu_y() + mh > H - 8) ocg_menu_y_set(H - 8 - mh);
                    if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
                }
                ocg_ui_invalidate();
                return;
            }
        return;
    }
    /* An audit entry's row: where it leads, and the filters it suggests. */
    if (m->audit_open)
        for (int i = 0; i < ocg_admin_n_audit_rowhits(); i++)
            if (ocg_draw_in_rect(ocg_admin_audit_rowhits()[i].row, (float)x, (float)y)) {
                ocg_admin_audit_focus_set(ocg_admin_audit_rowhits()[i].idx);
                ocg_admin_audit_menu_open(hwnd, m, ocg_admin_audit_rowhits()[i].idx, (float)x, (float)y);
                return;
            }
    /* Members pane first (it overlaps the right edge). */
    for (int i = 0; i < ocg_members_n_memrows(); i++)
        if (ocg_draw_in_rect(ocg_members_memrows()[i].r, (float)x, (float)y)) {
            ocg_members_show_member_menu(hwnd, m, ocg_members_memrows()[i].uid, (float)x, (float)y);
            return;
        }
    /* The People pane's rows: a person's menu, removed or not. */
    if (ocg_ui_view() == OCG_VIEW_DIRECTORY)
        for (int i = 0; i < ocg_activity_n_listrows(); i++)
            if (ocg_draw_in_rect(ocg_activity_listrows()[i].row, (float)x, (float)y) && ocg_activity_listrows()[i].mid) {
                ocg_members_show_member_menu(hwnd, m, ocg_activity_listrows()[i].mid, (float)x, (float)y);
                return;
            }
    /* Inside an open thread the replies own the region, so their rows are
     * checked first — and the same message menu applies, since a reply is an
     * ordinary message with an id. */
    if (m->thread_open) {
        for (int i = 0; i < ocg_msgtext_n_thrrows(); i++)
            if ((float)y >= ocg_msgtext_thrrows()[i].top && (float)y < ocg_msgtext_thrrows()[i].bot &&
                (float)x >= ocg_msgtext_thrrows()[i].left && (float)x < ocg_msgtext_thrrows()[i].right) {
                ocg_messagemenu_show_msg_menu(hwnd, m, ocg_msgtext_thrrows()[i].mid, (float)x, (float)y);
                return;
            }
        return;
    }
    {
        int r = ocg_transcript_msgrow_at(x, y);
        if (r >= 0) { ocg_messagemenu_show_msg_menu(hwnd, m, ocg_history_msgrows()[r].mid, (float)x, (float)y); return; }
    }
}
