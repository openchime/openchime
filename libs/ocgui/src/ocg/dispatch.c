/* What only the program may do, which the features ask for through ui's entry
 * points and main.c registers: the command dispatch, opening a conversation
 * or a link, changing workspace, the picker and the palette, closing what is
 * open, and the shared drafts. */

#include "ocg/split.h"
#include "ocg/tour.h"
#include "ocg/help.h"
#include "ocs/clock.h"
#include "oct/url.h"
#include "ocg/dispatch.h"
#include "ocg/dispatch.priv.h"
#include "ocg/about.h"
#include "ocg/chprops.h"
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
#include "ocg/ui.h"
#include "ocg/voice.h"
#include "ocg/workspaces.h"
#include "ocg/wsmgr.h"
#include "oca/templates.h"

#define SUBCMD_PAUSE  (-100)   /* OCG_MK_SUB sentinel: the pause-notifications flyout */

/* The draft a Delete took away, so its toast's Undo can put it back. */
typedef struct { uint64_t cid, root; char to[256]; char body[OCG_DRAFT_TEXT_MAX * 3]; int valid; } undo_draft;

#define mi_userheader()        ocg_menu_mi_add(OCG_MK_USERHEADER, 0, NULL, 0)

#define mi_statusrow(cmd)      ocg_menu_mi_add(OCG_MK_STATUSROW, (cmd), NULL, 0)

#define mi_subitem(cmd, label) ocg_menu_mi_add(OCG_MK_SUB, (cmd), (label), 0)

static undo_draft g_undo_draft;

static oca_summary_notice g_sum_toasts[8];
/* The "say hello" toast (ocg_dispatch_invitee_tick): which model, the count it
 * has seen, and whom its Message opens a DM with. */
static const oca_model *g_hello_m;
static uint32_t g_hello_seen;
static uint64_t g_hello_user;

int  ocg_dispatch_modal_entering;

int ocg_dispatch_modal_keep_thread;

static char g_pending_url[OCG_DISPATCH_PENDING_URL_CAP];

static int g_hs_front = 1;   /* driven: the window in front of a person, or not (the driver's `front`) */

static uint64_t g_dmenu_cid;

static uint64_t g_dmenu_root;

static uint64_t g_dmenu_did;

int ocg_dispatch_sidebar_kind(void) {
    /* NONE first, and it is the reason this enum starts there: Later and Admin
     * have no second column at all, and defaulting them to CHANNELS put the
     * find box straight over the Files view's filter chips. A predicate whose
     * default is a real answer will hand that answer to every case its author
     * forgot — so this switches on the view and names every tenant. */
    switch (ocg_ui_view()) {
    case OCG_VIEW_HOME:     return OCG_SBK_CHANNELS;
    case OCG_VIEW_DMS:      return OCG_SBK_DMS;
    case OCG_VIEW_ACTIVITY: return OCG_SBK_ACTIVITY;
    case OCG_VIEW_FILES:    return OCG_SBK_FILES;
    case OCG_VIEW_LATER:    return OCG_SBK_LATER;
    /* The channel list, because that is the column the shelf row lives in and
     * you came from (REQ-228). */
    case OCG_VIEW_THREADS:  return OCG_SBK_CHANNELS;
    case OCG_VIEW_DIRECTORY: return OCG_SBK_CHANNELS;
    case OCG_VIEW_CALL:     return OCG_SBK_CHANNELS;
    case OCG_VIEW_CALLS:    return OCG_SBK_CHANNELS;
    case OCG_VIEW_CALLPAGE: return OCG_SBK_CHANNELS;
    case OCG_VIEW_DRAFTS:   return OCG_SBK_CHANNELS;
    case OCG_VIEW_NEWMSG:   return OCG_SBK_CHANNELS;
    default:            return OCG_SBK_NONE;
    }
}

int ocg_dispatch_shell_visible(void) {
    if (ocg_ui_view() == OCG_VIEW_SIGNIN) return ocg_workspaces_si_overlay() && ocg_ui_client() != NULL;
    return ocg_ui_view() == OCG_VIEW_HOME || ocg_ui_view() == OCG_VIEW_DMS || ocg_ui_view() == OCG_VIEW_ACTIVITY;
}

void ocg_dispatch_main_open_conversation_at(ocg_window *hwnd, uint64_t chan, uint64_t mid) {
    ocg_ui_view_set(OCG_VIEW_HOME);
    ocg_ui_close_overlays();
    ocg_ui_select_channel(chan);
    /* The same arming the Activity and Files rows use: if the message is outside
     * the loaded window the tick fetches around it (ARCH-96) and the flash lands
     * when it arrives. */
    /* Zero means the link named a conversation and not a line in it, so there
     * is nothing to arm and nothing to flash. */
    if (mid) {
        ocg_history_jump_mid_set(mid);
        ocg_history_jump_deadline_set(ocg_ui_now_ms() + 4000);
        ocg_history_hist_jump(chan, mid);
    }
    ocg_ui_select_tab(OCG_TAB_MESSAGES);
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

/* ---- A channel's bookmarks ---- */

static const oca_channel *bm_channel(void) {
    const oca_model *m = ocg_ui_model();
    return m && ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
}

/* As many tabs as a channel may have: said, for whoever asked for one more. */
static int bm_tabs_full(void) {
    const oca_channel *c = bm_channel();
    int n = 0;
    for (uint16_t i = 0; c && i < c->n_bookmarks; i++) n += c->bookmarks[i].as_tab != 0;
    if (n < (int)OCW_MAX_TAB_BOOKMARKS) return 0;
    ocg_feedback_failed("A channel can have 5 tabs of its own. Take one away first.");
    return 1;
}

/* Only a link to a message, which brings its files, can be a tab: said, for
 * whoever asked for another address as one. */
static int bm_not_tab(const char *address) {
    if (oct_url_is_message_link(address)) return 0;
    ocg_feedback_failed("Only a link to a message or file can be a tab.");
    return 1;
}

/* The bookmark before (`d` -1) or after (1) `ix` that is shown as it is, a tab
 * or a chip; -1 when there is none. */
static int bm_beside(const oca_channel *c, int ix, int d) {
    for (int i = ix + d; i >= 0 && i < c->n_bookmarks; i += d) if (c->bookmarks[i].as_tab == c->bookmarks[ix].as_tab) return i;
    return -1;
}

void ocg_dispatch_bookmark_open(ocg_window *hwnd, int ix) {
    const oca_channel *c = bm_channel();
    if (!c || ix < 0 || ix >= c->n_bookmarks || !c->bookmarks[ix].address) return;
    char addr[OCW_MAX_BOOKMARK_ADDRESS + 1];
    snprintf(addr, sizeof addr, "%s", c->bookmarks[ix].address);
    if (!strncmp(addr, "http://", 7) || !strncmp(addr, "https://", 8)) ocg_transcript_link_open_labelled(hwnd, addr);
    else ocg_ui_permalink_follow(hwnd, addr);
}

void ocg_dispatch_bookmark_edit(ocg_window *hwnd, int ix) {
    const oca_channel *c = bm_channel();
    if (!c || !ocg_ui_client()) return;
    uint64_t cid = c->channel_id, id = 0;
    ocg_text_field f[3] = {
        { OCG_FF_TEXT,  "Title",   "What the chip or tab says. Up to 80 characters.", "" },
        { OCG_FF_TEXT,  "Address", "An https:// address, or a link to a message or file here.", "" },
        { OCG_FF_CHECK, "Show as a tab", "For a link to a message or file here; a channel has up to 5.", "0" },
    };
    int was_tab = 0;
    if (ix >= 0 && ix < c->n_bookmarks) {
        id = c->bookmarks[ix].id;
        snprintf(f[0].value, sizeof f[0].value, "%s", c->bookmarks[ix].title);
        snprintf(f[1].value, sizeof f[1].value, "%s", c->bookmarks[ix].address ? c->bookmarks[ix].address : "");
        was_tab = c->bookmarks[ix].as_tab;
        snprintf(f[2].value, sizeof f[2].value, "%d", was_tab);
    }
    if (!ocg_modal_form_dialog(hwnd, id ? "Edit bookmark" : "Add a bookmark", f, 3) || !f[0].value[0] || !f[1].value[0]) return;
    int tab = atoi(f[2].value) != 0;
    if (tab && (bm_not_tab(f[1].value) || (!was_tab && bm_tabs_full()))) tab = 0;   /* a bookmark, then */
    oca_client_set_bookmark(ocg_ui_client(), cid, id, f[0].value, f[1].value, tab);
}

static void bm_menu_show(ocg_window *hwnd, int ix, float x, float y);

void ocg_dispatch_bookmark_menu(ocg_window *hwnd, int ix, float x, float y) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = bm_channel();
    if (!m || !c) return;
    ocg_menu_n_mi_set(0);
    if (ix < 0) {                                  /* "+N": the ones that did not fit */
        int n = 0;
        const ocg_bm_chip *shown = ocg_header_bm_chips(&n);
        for (int i = 0; i < c->n_bookmarks && i < 100; i++) {
            int on = 0;
            for (int k = 0; k < n; k++) if (shown[k].ix == i) on = 1;
            if (!on && !c->bookmarks[i].as_tab) OCG_MI_ITEM(100 + i, c->bookmarks[i].title);
        }
    } else {
        int edit = ocg_header_bm_may_edit(m, c);
        OCG_MI_ITEM(1, "Open");
        OCG_MI_ITEM(2, "Copy address");
        if (edit) {
            OCG_MI_SEP();
            OCG_MI_ITEM(3, "Edit\xE2\x80\xA6");
            if (bm_beside(c, ix, -1) >= 0) OCG_MI_ITEM(4, "Move left");
            if (bm_beside(c, ix, 1) >= 0) OCG_MI_ITEM(5, "Move right");
            if (c->bookmarks[ix].as_tab) OCG_MI_ITEM(7, "Show as a bookmark");
            else if (oct_url_is_message_link(c->bookmarks[ix].address)) OCG_MI_ITEM(7, "Show as a tab");
            OCG_MI_ITEM(6, "Remove");
        }
    }
    bm_menu_show(hwnd, ix, x, y);
}

/* The channel's own tabs: Files & links and Pins, hidden here or shown again. */
void ocg_dispatch_tabs_menu(ocg_window *hwnd, float x, float y) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = bm_channel();
    if (!m || !c || !ocg_header_bm_may_edit(m, c)) return;
    ocg_menu_n_mi_set(0);
    OCG_MI_ITEM(20, (c->hidden_tabs & OCW_TAB_FILES) ? "Show Files & links" : "Hide Files & links");
    OCG_MI_ITEM(21, (c->hidden_tabs & OCW_TAB_PINS) ? "Show Pins" : "Hide Pins");
    bm_menu_show(hwnd, -1, x, y);
}

static void bm_menu_show(ocg_window *hwnd, int ix, float x, float y) {
    ocg_ui_menu_set(OCG_MENU_BOOKMARK); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(220);
    ocg_menu_target_set((uint64_t)(ix + 1)); ocg_menu_target2_set(0);
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
    if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
    if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
}

static void bookmark_menu_run(ocg_window *hwnd, int cmd) {
    const oca_channel *c = bm_channel();
    if (!c || !ocg_ui_client()) return;
    if (cmd >= 100) { ocg_dispatch_bookmark_open(hwnd, cmd - 100); return; }
    if (cmd == 20) oca_client_update_channel(ocg_ui_client(), c->channel_id, (c->hidden_tabs & OCW_TAB_FILES) ? OCW_CHUP_SHOW_FILES : OCW_CHUP_HIDE_FILES, "");
    if (cmd == 21) oca_client_update_channel(ocg_ui_client(), c->channel_id, (c->hidden_tabs & OCW_TAB_PINS) ? OCW_CHUP_SHOW_PINS : OCW_CHUP_HIDE_PINS, "");
    int ix = (int)ocg_menu_target() - 1;
    if (ix < 0 || ix >= c->n_bookmarks) return;
    uint64_t cid = c->channel_id, id = c->bookmarks[ix].id;
    if (cmd == 1)      ocg_dispatch_bookmark_open(hwnd, ix);
    else if (cmd == 2) ocg_ui_copy_to_clipboard(hwnd, c->bookmarks[ix].address ? c->bookmarks[ix].address : "");
    else if (cmd == 3) ocg_dispatch_bookmark_edit(hwnd, ix);
    else if (cmd == 4 || cmd == 5) {
        int to = bm_beside(c, ix, cmd == 4 ? -1 : 1);
        if (to >= 0) oca_client_move_bookmark(ocg_ui_client(), cid, id, (uint16_t)to);
    }
    else if (cmd == 7) {
        int tab = !c->bookmarks[ix].as_tab;
        if (!tab || (!bm_not_tab(c->bookmarks[ix].address) && !bm_tabs_full()))
            oca_client_set_bookmark(ocg_ui_client(), cid, id, c->bookmarks[ix].title, c->bookmarks[ix].address ? c->bookmarks[ix].address : "", tab);
    }
    else if (cmd == 6) oca_client_remove_bookmark(ocg_ui_client(), cid, id);
}

int ocg_dispatch_main_permalink_follow(ocg_window *hwnd, const char *text) {
    oca_permalink pl;
    if (!oca_permalink_parse(text, &pl)) return 0;
    /* A thread's link opens at its root, which is in the conversation's own
     * scroll; a reply's line is reached from there. */
    uint64_t chan = pl.channel, mid = pl.thread ? pl.thread : pl.message;
    if (pl.kind == OCA_PERMALINK_AUDIENCE) {
        /* The workspace the link means, by its audience: this one, or another
         * this device knows, which is switched to and the link followed there
         * once it is ready -- never a server the link itself could name. */
        const oca_model *cm = ocg_ui_client() ? ocg_ui_model() : NULL;
        const char *here = cm ? oca_model_workspace_audience(cm) : "";
        if (!here[0] || strcmp(here, pl.where) != 0) {
            char ws[256] = "";
            const char *sp = ocg_ui_store_path();
            oca_store *st = sp ? oca_store_open(sp) : NULL;
            int found = 0;
            if (st) {
                oca_store_set_secret(st, ocg_workspaces_secret());
                found = oca_store_workspace_by_audience(st, pl.where, ws, sizeof ws);
                oca_store_close(st);
            }
            const char *active = ocg_composer_ws_active() >= 0 ? ocg_workspaces_wss()[ocg_composer_ws_active()].ws : "";
            if (!found) {
                ocg_feedback_failed("This link is for a workspace you're not signed into");
                return 1;
            }
            if (strcmp(ws, active) != 0) {
                snprintf(g_pending_url, sizeof g_pending_url, "%s", text);
                ocg_ui_switch_workspace(hwnd, ws, "");
                return 1;
            }
        }
        if (!ocg_ui_client()) { ocg_feedback_failed("Sign in to open a link."); return 1; }
    } else {
        char *host = pl.where;
        if (!ocg_ui_client()) { ocg_feedback_failed("Sign in to open a link."); return 1; }
        /* A different workspace is a real case and we do not guess: switching would
         * drop what you are reading, and we may not even hold that workspace. */
        char self[288];
        if (ocg_menu_port() && ocg_menu_port() != OCW_DEFAULT_PORT) oca_hostport(ocg_ui_host(), ocg_menu_port(), self, sizeof self);
        else snprintf(self, sizeof self, strchr(ocg_ui_host(), ':') ? "[%s]" : "%s", ocg_ui_host());
        /* Compared against the same string the copy path builds, so the two halves
         * cannot disagree about whether a port is part of the identity. A bare host is
         * accepted too: a link written before the port was included is still ours. */
        if (host[0] && self[0] && SDL_strcasecmp(host, self) != 0 && SDL_strcasecmp(host, ocg_ui_host()) != 0) {
            char msg[256];
            snprintf(msg, sizeof msg, "That link is for %s. Switch workspace first.", host);
            ocg_feedback_failed(msg);
            return 1;
        }
    }
    const oca_model *m = ocg_ui_model();
    if (!m || !oca_model_channel((oca_model *)m, chan)) {
        ocg_feedback_failed("That conversation is not one you can see.");
        return 1;
    }
    ocg_ui_open_conversation_at(hwnd, chan, mid);
    return 1;
}

void ocg_dispatch_menu_run_kind(ocg_window *hwnd, int kind, int cmd) {
    if (kind == OCG_MENU_THREAD)       ocg_thread_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_SCHED)   ocg_composer_sched_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_SUMMARIZE) ocg_summary_sum_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_MSG)     ocg_messagemenu_msg_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_MEMBER)  ocg_members_member_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_AUDIT)   ocg_admin_audit_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_CHANNEL) ocg_sidebar_channel_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_THUMB)   ocg_messagemenu_thumb_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_BOOKMARK) bookmark_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_SPELL)   ocg_composer_spell_menu_run(hwnd, cmd);
    else if (kind == OCG_MENU_HISTORY) ocg_history_recent_menu_run(cmd);
    else                           ocg_ui_command(hwnd, cmd);
}

void ocg_dispatch_view_go(ocg_window *hwnd, int act) {
    /* Leaving Admin closes its report panes: the admin Storage and Audit tabs
     * share the model's pane flags with the channel-tools versions, and a flag
     * left set replaced the Home transcript with a storage report -- no tab
     * selected it, and neither Esc nor a tab click could dismiss it. */
    if (ocg_ui_view() == OCG_VIEW_ADMIN && act != OCG_VIEW_ADMIN) {
        const oca_model *am = ocg_ui_model();
        if (am && am->storage_open) oca_client_toggle_storage(ocg_ui_client(), 0);
        if (am && am->audit_open)   oca_client_toggle_audit(ocg_ui_client(), 0);
    }
    ocg_ui_view_set(act); ocg_composer_layout_composer(hwnd);
    if (act == OCG_VIEW_DIRECTORY) ocg_members_dir_tab_set(OCG_DIR_PEOPLE);
    if (act == OCG_VIEW_ADMIN) ocg_admin_select(ocg_admin_entry_tab(ocg_ui_model()));
    if (act == OCG_VIEW_FILES) { ocg_files_file_chan_set(0); ocg_ui_filelist_from_view_set(1);
                             oca_client_list_files_from(ocg_ui_client(), 0, ocg_files_from_next_take());
                             oca_client_list_file_channels(ocg_ui_client()); }
    if (act == OCG_VIEW_ACTIVITY) oca_client_list_activity(ocg_ui_client(), ocg_activity_act_wire_filter());
    if (act == OCG_VIEW_LATER)  { ocg_thread_later_chan_set(0); oca_client_list_saved(ocg_ui_client());
                                  oca_client_reminder(ocg_ui_client(), 0, OCW_REMINDER_LIST, 0, 0, 0, 0, 0, NULL); }
}

int ocg_dispatch_geom_capture(ocg_window *hwnd) {
    /* The browser's window is the page's, not one to remember: a desktop
     * placement restored from the shared settings must not come from it. */
    if (!ocg_plat_own_windows()) return 0;
    if (!hwnd || !hwnd->sdl) return 0;
    SDL_WindowFlags fl = SDL_GetWindowFlags(hwnd->sdl);
    if (fl & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) return 0;   /* never persist minimised */
    int x, y, w, h;
    SDL_GetWindowPosition(hwnd->sdl, &x, &y);
    SDL_GetWindowSize(hwnd->sdl, &w, &h);
    /* Nor a place no monitor shows: a window parked off-screen (on a display
     * since unplugged) saved there comes back invisible. */
    { SDL_Rect r = { x, y, w, h }; if (!SDL_GetDisplayForRect(&r)) return 0; }
    int mx = (fl & SDL_WINDOW_MAXIMIZED) != 0;
    if (mx) {
        /* The normal rect is what is restored; a maximised window reports the
         * monitor's. Only the flag moves. */
        if (mx == ocg_prefs_win_max()) return 0;
        ocg_prefs_win_max_set(mx);
        return 1;
    }
    if (mx == ocg_prefs_win_max() && x == ocg_prefs_win_x() && y == ocg_prefs_win_y() && w == ocg_prefs_win_w() && h == ocg_prefs_win_h()) return 0;
    ocg_prefs_win_max_set(mx); ocg_prefs_win_x_set(x); ocg_prefs_win_y_set(y); ocg_prefs_win_w_set(w); ocg_prefs_win_h_set(h);
    return 1;
}

void ocg_dispatch_main_contrast_sys_read(void) { ocg_ui_sys_contrast_set(ocg_plat_high_contrast()); ocg_prefs_contrast_apply(); }

void ocg_dispatch_main_scene_scale_apply(void) {
    float s = (float)ocg_ui_dpi() / 96.0f;
    if (ocg_draw_gfx()) ocg_gfx_set_scale(ocg_draw_gfx(), s);
    if (ocg_draw_st() && st_ctx_scale(ocg_draw_st()) != s) {
        st_ctx_set_scale(ocg_draw_st(), s);
        ocg_draw_txt_drop_all();
        ocg_composer_ed_invalidate_layout();
    }
}

void ocg_dispatch_main_close_overlays(void) {
    const oca_model *mm = ocg_ui_model();
    if (!ocg_dispatch_modal_entering) ocg_composer_n_modal_stack_set(0);
    ocg_ui_prefs_open_set(0);
    ocg_ui_sessions_open_set(0);
    ocg_members_profile_close();
    ocg_ui_notify_open_set(0);
    ocg_ui_keys_open_set(0);
    ocg_ui_about_open_set(0);
    ocg_ui_wsmgr_open_set(0);
    if (!ocg_dispatch_modal_entering) ocg_calls_newcall_close_open();
    if (!mm) return;
    if (mm->thread_open && !ocg_dispatch_modal_keep_thread) oca_client_close_thread(ocg_ui_client());
    if (mm->search_open)    oca_client_close_search(ocg_ui_client());
    if (mm->reactlist_open) oca_client_close_reactions(ocg_ui_client());
    if (mm->voterlist_open) oca_client_close_poll_voters(ocg_ui_client());
    if (mm->pinlist_open)   oca_client_close_pins(ocg_ui_client());
    if (mm->weblist_open)   oca_client_close_webhooks(ocg_ui_client());
    if (mm->storage_open)   oca_client_toggle_storage(ocg_ui_client(), 0);
    if (mm->audit_open)     oca_client_toggle_audit(ocg_ui_client(), 0);
}

void ocg_dispatch_draft_delete(uint64_t cid, uint64_t root) {
    if (!ocg_ui_client()) return;
    /* The daemon does not echo a draft to the connection that wrote it, so this
     * client's copy is updated here, as ocg_composer_draft_flush does for a save. */
    oca_model *dm = (oca_model *)ocg_ui_model();
    /* Kept, so the toast's Undo can put it back exactly. */
    g_undo_draft.valid = 0;
    if (dm) {
        const char *body = oca_model_draft(dm, cid, cid ? root : 0);
        const char *to = cid ? NULL : oca_model_draft_recipients(dm);
        if (body && body[0]) {
            g_undo_draft.cid = cid; g_undo_draft.root = root;
            snprintf(g_undo_draft.body, sizeof g_undo_draft.body, "%s", body);
            snprintf(g_undo_draft.to, sizeof g_undo_draft.to, "%s", to ? to : "");
            g_undo_draft.valid = 1;
        }
    }
    if (!cid) {
        oca_client_set_draft_to(ocg_ui_client(), "", "");
        if (dm) oca_model_draft_local_to(dm, "", "");
        if (ocg_composer_ed_is_newmsg()) ocg_composer_ed_clear();
        if (g_undo_draft.valid) ocg_feedback_undo("Draft deleted.", OCG_FBA_UNDO_DRAFT); else ocg_feedback_confirm("Draft deleted.");
        return;
    }
    oca_client_set_draft(ocg_ui_client(), cid, root, "");
    if (dm) oca_model_draft_local(dm, cid, root, "");
    if (root == 0 && cid == ocg_ui_sel() && !ocg_composer_ed_is_newmsg() && !ocg_composer_edit_msg()) {
        ocg_composer_ed_clear();
        ocg_composer_draft_sent_cid_set(cid);
        ocg_composer_draft_sent()[0] = 0;
        ocg_composer_draft_dirty_set(0);
    }
    if (g_undo_draft.valid) ocg_feedback_undo("Draft deleted.", OCG_FBA_UNDO_DRAFT); else ocg_feedback_confirm("Draft deleted.");
}

void ocg_dispatch_draft_delete_ask(ocg_window *hwnd, uint64_t cid, uint64_t root) {
    (void)hwnd;
    ocg_dispatch_draft_delete(cid, root);
}

/* "Leave what I haven't seen unread" (Preferences > Messages): the
 * conversation opened, where its unread began, whether it has been taken
 * there yet, and the read position last sent. */
static uint64_t g_rm_cid, g_rm_from, g_rm_sent;
static int      g_rm_jumped;

int ocg_dispatch_read_holding(uint64_t cid) { return g_rm_cid && g_rm_cid == cid; }

void ocg_dispatch_read_tick(void) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_prefs_read_mode() || !ocg_ui_client()) return;
    uint64_t sel = ocg_ui_sel();
    const oca_channel *c = sel ? oca_model_channel((oca_model *)m, sel) : NULL;
    if (!c) return;
    if (g_rm_cid && g_rm_cid != sel) g_rm_cid = 0;            /* left it */
    if (g_rm_cid == sel) {
        if (!g_rm_jumped) {
            /* To the first unread, once its history is here. */
            uint64_t first = 0;
            for (size_t i = 0; i < c->n_msgs && !first; i++)
                if (c->msgs[i].message_id > g_rm_from && !c->msgs[i].parent_id) first = c->msgs[i].message_id;
            if (!first) return;
            ocg_history_jump_mid_set(first);
            ocg_history_jump_deadline_set(ocg_ui_now_ms() + 1500);
            ocg_history_hist_jump(sel, first);
            g_rm_jumped = 1;
            return;
        }
        if (ocg_history_jump_mid()) return;                   /* still on its way */
        g_rm_cid = 0;                                         /* there: from now, what is seen is read */
    }
    if (!ocg_ui_transcript_shell() || ocg_composer_edit_msg() || ocg_draw_preview()) return;
    /* The messages wholly on screen, and the read position to the newest of them. */
    uint64_t on[OCG_HISTORY_MSGROWS_MAX];
    size_t n = 0;
    ocg_rectf reg = ocg_history_msglist_reg();
    for (int i = 0; i < ocg_history_n_msgrows() && n < OCG_HISTORY_MSGROWS_MAX; i++) {
        const ocg_msgrow *r = &ocg_history_msgrows()[i];
        if (r->mid && r->top >= reg.top - 0.5f && r->bot <= reg.bottom + 0.5f) on[n++] = r->mid;
    }
    uint64_t base = c->read_marker > g_rm_sent ? c->read_marker : g_rm_sent;
    uint64_t upto = oca_read_upto(on, n, base);
    if (upto > base) { oca_client_set_read_cursor(ocg_ui_client(), sel, upto); g_rm_sent = upto; }
}

void ocg_dispatch_main_select_channel(uint64_t cid) {
    ocg_sidebar_sel_clear();     /* a conversation chosen, however: the several chosen are not */
    if (!ocg_ui_client() || !cid) return;
    ocg_crash_crumb("select_channel %llu", (unsigned long long)cid);
    /* If the New message pane still holds the editor, it gives it up HERE --
     * before the flush below, which would otherwise file the pane's text as this
     * channel's draft. */
    ocg_composer_nm_editor_release();
    ocg_composer_cmp_hint()[0] = '\0';                 /* the hint was about the conversation left */
    ocg_composer_bc_drop_box();                        /* and so was a send waiting on its size */
    if (ocg_ui_sel() && ocg_ui_sel() != cid) ocg_composer_draft_flush(ocg_ui_sel());   /* leaving writes it, if changed */
    {   /* A closed DM opened: open again, here and on the person's other devices. */
        const oca_channel *oc = ocg_ui_model() ? oca_model_channel((oca_model *)ocg_ui_model(), cid) : NULL;
        if (oc && oc->closed) oca_client_set_closed(ocg_ui_client(), cid, 0);
    }
    ocg_ui_close_overlays();
    ocg_msgtext_has_sel_set(0);                       /* drop any transcript text selection */

    /* Snapshot where the read marker stood BEFORE the mark-read below, so the
     * "New" divider survives entering the channel. */
    const oca_model *sm = ocg_ui_model();
    const oca_channel *sc = sm ? oca_model_channel((oca_model *)sm, cid) : NULL;
    ocg_msgtext_unread_from_set((sc && sc->high_water > sc->read_marker) ? sc->read_marker : 0);
    ocg_msgtext_unread_chan_set(cid);
    ocg_composer_unread_count_set(sc ? sc->unread : 0);

    ocg_ui_sel_set(cid);
    ocg_history_scroll_set(0);
    {   /* The new conversation may not have the tab that was open. */
        const oca_model *tm2 = ocg_ui_model();
        const oca_channel *tc2 = tm2 ? oca_model_channel((oca_model *)tm2, cid) : NULL;
        if (tc2 && !ocg_ui_tab_applies(tc2, ocg_ui_tab())) ocg_ui_tab_set(OCG_TAB_MESSAGES);
    }
    if (!ocg_ui_already_backfilled(cid)) {
        oca_client_backfill(ocg_ui_client(), cid);
        if (ocg_ui_n_backfilled() < OCG_UI_BACKFILLED_MAX)
            { ocg_ui_backfilled()[ocg_ui_n_backfilled()] = cid; ocg_ui_n_backfilled_set(ocg_ui_n_backfilled() + 1); }
    }
    /* "Leave what I haven't seen unread": nothing marked on the way in; it
     * opens at the first unread, and what comes on screen is read (the tick). */
    if (ocg_prefs_read_mode() && sc && sc->unread > 0 && sc->high_water > sc->read_marker) {
        g_rm_cid = cid; g_rm_from = sc->read_marker; g_rm_jumped = 0; g_rm_sent = sc->read_marker;
    } else {
        g_rm_cid = 0;
        oca_client_mark_read(ocg_ui_client(), cid);
    }
    oca_client_channel_visited(ocg_ui_client(), cid, ocs_clock_wall_ms());   /* for tidying up */
    /* This channel's own roster (REQ-031). Asked on every switch rather than
     * cached: membership changes from other clients, a client stores nothing
     * (ARCH-88), and the list is small. */
    oca_client_list_members(ocg_ui_client(), cid);
    ocg_members_mem_scroll_set(0);                    /* another roster starts at its top */
    ocg_msgtext_kb_mid_set(0);                        /* ...and the keyboard on no message */
    ocg_ui_tab_set(OCG_TAB_MESSAGES);                /* a new channel opens on its transcript */
    ocg_composer_draft_restore(cid);
    ocg_composer_ac_close();
}

void ocg_dispatch_main_call_forget(oca_client *c) {
    if (!c || !ocg_calls_call_engine()) return;
    if (ocg_ui_call_client() == c && ocg_calls_share_on()) ocg_calls_share_end(0);
    oca_client_set_call_media(c, NULL, NULL);
    if (ocg_ui_call_client() == c) { ocg_ui_call_client_set(NULL); ocg_calls_call_ptt_set(0); }
}

void ocg_dispatch_main_pdm_start(uint64_t uid, const char *text) {
    if (!ocg_ui_client() || !uid) return;
    free(ocg_calls_pdm_ask_text());
    ocg_calls_pdm_ask_text_set(text && text[0] ? strdup(text) : NULL);
    ocg_calls_pdm_ask_peer_set(uid);
    oca_client_open_dm(ocg_ui_client(), uid, 1);
}

/* Create a channel's template chosen: its topic and description into the form's
 * fields, over what the one chosen before put there but not over anything the
 * person wrote. */
enum { NEWCHAN_F_TEMPLATE = 2, NEWCHAN_F_TOPIC, NEWCHAN_F_DESCRIPTION };
static const oca_channel_template *g_tpl_shown;
static void template_picked(int field, int val) {
    if (field != NEWCHAN_F_TEMPLATE) return;
    const oca_channel_template *t = val > 0 ? oca_channel_template_at((size_t)val - 1) : NULL;
    for (int k = NEWCHAN_F_TOPIC; k <= NEWCHAN_F_DESCRIPTION; k++) {
        ocg_field *e = ocg_field_form_edit()[k];
        const char *had = !g_tpl_shown ? "" : k == NEWCHAN_F_TOPIC ? g_tpl_shown->topic : g_tpl_shown->description;
        if (e && !strcmp(e->buf, had)) ocg_field_set(e, !t ? "" : k == NEWCHAN_F_TOPIC ? t->topic : t->description);
    }
    g_tpl_shown = t;
    ocg_ui_invalidate();
}

void ocg_dispatch_menu_dispatch(ocg_window *hwnd, int cmd) {
    const oca_model *m = ocg_ui_model();
    if ((cmd >= OCG_CC_MUTE && cmd <= OCG_CC_LAST) || (cmd >= OCG_CH_MORE && cmd <= OCG_CH_LAST) ||
        (cmd >= OCG_CC_HAND && cmd <= OCG_CC_SIG_LAST)) { ocg_calls_call_cmd(hwnd, cmd); return; }
    if (cmd >= OCG_PD_FIRST && cmd <= OCG_PD_LAST) { ocg_calls_pdm_cmd(hwnd, cmd); return; }
    if (cmd >= OCG_HELP_CMD_ART0 && cmd <= OCG_HELP_CMD_ART_LAST) {
        /* A help article, in the About card. */
        size_t i = (size_t)(cmd - OCG_HELP_CMD_ART0);
        if (i < ocg_help_n) {
            ocg_about_whatsnew_set(0);
            ocg_about_article_set((int)i);
            if (!ocg_ui_about_open()) ocg_ui_modal_enter(hwnd, ocg_ui_about_open_ref());
            ocg_ui_invalidate();
        }
        return;
    }
    if (cmd >= OCG_FOLDER_CMD_ADD && cmd < OCG_FOLDER_CMD_ADD + (int)OCW_MAX_FOLDER_ROWS) {
        ocg_files_folder_cmd(hwnd, cmd);       /* a file into one of my folders (REQ-143) */
        return;
    }
    switch (cmd) {
    case 88:     /* REQ-310: the header's Summarize menu, from the palette too */
        if (ocg_ui_sel()) {
            ocg_rectf a = ocg_header_sum_hdr_btn();
            if (a.right <= a.left) { ocg_irect cr; ocg_ui_client_rect(hwnd, &cr); a = ocg_draw_rf(0, 40, OCG_DIPF(cr.right) - 16, 40); }
            ocg_summary_sum_menu_open(a, ocg_ui_sel());
        }
        break;
    case 90: ocg_composer_poll_compose_open(hwnd, ocg_ui_sel(), 0); break;   /* REQ-225 */
    case 96: {   /* REQ-226: what is in the message box, as a snippet */
        char *t = ocg_composer_ed_md_all();
        if (!ocg_ui_sel()) ocg_feedback_failed("Open a conversation first.");
        else if (!t || !t[0]) ocg_feedback_failed("Write or paste the snippet's text in the message box first.");
        else { ocg_composer_snippet_compose(hwnd, t); ocg_composer_ed_clear(); }
        free(t);
        break; }
    case 97: {   /* a to-do list: its title and tasks, sent as the "/todo" message that makes it */
        if (!ocg_ui_client() || !ocg_ui_sel()) { ocg_feedback_failed("Open a conversation first."); break; }
        ocg_text_field f[2] = {
            { OCG_FF_TEXT, "Title", "What the list is for.", "" },
            { OCG_FF_MULTILINE, "Tasks", "One a line, in order. \"name: description\" gives one a description.", "" },
        };
        if (!ocg_modal_form_dialog(hwnd, "New to-do list", f, 2) || !f[0].value[0]) break;
        size_t cap = strlen(f[0].value) + strlen(f[1].value) * 2 + 32;
        char *body = malloc(cap);
        if (!body) break;
        size_t k = (size_t)snprintf(body, cap, "/todo %s", f[0].value);
        for (const char *q = f[1].value; *q; ) {
            const char *e = strchr(q, '\n');
            size_t n = e ? (size_t)(e - q) : strlen(q);
            const char *t = q; size_t tn = n;   /* a line typed as "- name" is the task "name" */
            while (tn && (*t == ' ' || *t == '\t')) { t++; tn--; }
            if (tn && (*t == '-' || *t == '*')) { t++; tn--; }
            if (tn && !oct_todo_blank(t, tn)) k += (size_t)snprintf(body + k, cap - k, "\n- %.*s", (int)tn, t);
            q += n + (e ? 1 : 0);
        }
        oct_todo_parsed tp;
        int pr = oct_todo_parse(body, k, &tp);
        if (pr == OCT_TODO_DUP) ocg_feedback_failed("Two tasks have the same name.");
        else if (pr != OCT_TODO_OK) ocg_feedback_failed("A title or a task is too long, or there are more than 200 tasks.");
        else oca_client_send(ocg_ui_client(), ocg_ui_sel(), body);
        free(body);
        break; }
    case 91:     /* the poll composer's Post poll / Save */
        if (ocg_ui_pc_open()) ocg_composer_poll_compose_submit();
        break;
    case 93:     /* the table editor's Insert / Save (MARKDOWN.md §6) */
        if (ocg_ui_te_open()) ocg_composer_te_submit();
        break;
    case 92:     /* the poll composer's Close poll now */
        if (ocg_ui_pc_open()) ocg_composer_poll_compose_close_now();
        break;
    case 1: {   /* the wire has always carried is_public; now so does the UI. */
        static char offered[256];     /* Blank, then each template by name */
        size_t ol = (size_t)snprintf(offered, sizeof offered, "Blank");
        for (size_t i = 0; oca_channel_template_at(i) && ol < sizeof offered; i++)
            ol += (size_t)snprintf(offered + ol, sizeof offered - ol, "|%s", oca_channel_template_at(i)->name);
        ocg_text_field f[5] = {
            { OCG_FF_TEXT,   "Channel name", "Lower-case, no spaces. Names are unique.", "" },
            { OCG_FF_CHOICE, "Visibility",   "Public|Private",                            "0" },
            { OCG_FF_SELECT, "Start from a template", offered,                            "0" },
            { OCG_FF_TEXT,   "Topic",        "Optional. One line in the channel's header.", "" },
            { OCG_FF_MULTILINE, "Description", "Optional. What the channel is for, on its About tab.", "" },
        };
        static char prefixes[1024];   /* the workspace's name prefixes, suggested */
        if (oca_model_workspace_setting(ocg_ui_model(), "channel_prefixes", prefixes, sizeof prefixes)) ocg_modal_form_suggest_arm(0, prefixes);
        g_tpl_shown = NULL;
        ocg_modal_form_on_pick_set(template_picked);
        int ok = ocg_modal_form_dialog(hwnd, "Create a channel", f, 5);
        ocg_modal_form_on_pick_set(NULL);
        if (ok && f[0].value[0]) {
            /* Then, as Slack does, it opens with Add people, and the rest of its
             * template is set (ocg_members_created_tick). */
            int t = atoi(f[2].value);
            oca_client_create_channel_with(ocg_ui_client(), f[0].value, atoi(f[1].value) == 0, f[3].value, f[4].value);
            ocg_members_await_created(f[0].value, t > 0 ? oca_channel_template_at((size_t)t - 1) : NULL);
        }
        break; }
    case OCG_CERT_CMD_COPY: ocg_workspaces_cert_q_copy(hwnd); break;
    case OCG_CERT_CMD_VIEW: ocg_workspaces_cert_q_view(hwnd); break;
    case OCG_CMD_UNSEND_LAST: {                        /* Ctrl+Z in an empty message box */
        const oca_model *um = ocg_ui_model();
        const oca_msg *em = ocg_ui_newest_editable(um);
        if (em) ocg_messagemenu_delete(um->thread_open ? um->thread_channel : ocg_ui_sel(), em->message_id);
        break; }
    case OCG_CMD_SIDEBAR_RESET:                        /* the sidebar's edge, double-clicked or pressed */
        ocg_ui_sidebar_pts_set(OCG_SIDEBAR_PTS_DEFAULT);
        ocg_ui_sidebar_save();
        ocg_composer_layout_composer(hwnd);
        ocg_ui_invalidate();
        break;
    case OCG_CMD_FOCUS: {                              /* Focus...: how long, then start */
        if (ocg_ui_focus()->active) { ocg_ui_command(hwnd, OCG_CMD_FOCUS_END); break; }
        ocg_text_field f[1] = { { OCG_FF_CHOICE, "Focus for", "30 minutes|1 hour|2 hours|Until I turn it off", "0" } };
        if (!ocg_modal_form_dialog(hwnd, "Focus", f, 1)) break;
        static const uint32_t MINS[4] = { 30, 60, 120, 0 };
        int k = atoi(f[0].value);
        if (k < 0 || k > 3) break;
        const oca_model *fm = ocg_ui_model();
        const char *em = "", *tx = ""; uint64_t ex = 0;
        for (size_t i = 0; fm && i < fm->n_users; i++)
            if (fm->users[i].user_id == fm->user_id) { em = fm->users[i].status_emoji; tx = fm->users[i].status_text; ex = fm->users[i].status_expires; break; }
        oca_focus_start(ocg_ui_focus(), MINS[k], ocg_ui_wall_ms(), em, tx, ex);
        oca_client_set_snooze(ocg_ui_client(), MINS[k] ? MINS[k] : OCA_FOCUS_FOREVER_MIN);
        oca_client_set_status(ocg_ui_client(), OCA_FOCUS_EMOJI, OCA_FOCUS_TEXT, ocg_ui_focus()->until_ms);
        ocg_ui_invalidate();
        break; }
    case OCG_CMD_FOCUS_END: {                          /* End focus, or its time up */
        const oca_model *fm = ocg_ui_model();
        const char *tx = "";
        for (size_t i = 0; fm && i < fm->n_users; i++)
            if (fm->users[i].user_id == fm->user_id) { tx = fm->users[i].status_text; break; }
        if (!ocg_ui_focus()->active) break;
        int back = oca_focus_end(ocg_ui_focus(), tx);
        oca_client_set_snooze(ocg_ui_client(), 0);
        if (back) {
            /* The earlier status, as it was -- unless its own end has passed meanwhile. */
            uint64_t pe = ocg_ui_focus()->prev_expires;
            if (pe && pe <= ocg_ui_wall_ms()) oca_client_set_status(ocg_ui_client(), "", "", 0);
            else oca_client_set_status(ocg_ui_client(), ocg_ui_focus()->prev_emoji, ocg_ui_focus()->prev_text, pe);
        }
        ocg_ui_invalidate();
        break; }
    case 2600:                                         /* DRAFT_CMD_OPEN */
        if (!g_dmenu_cid) ocg_composer_open_new_message(hwnd);
        else { ocg_ui_select_channel(g_dmenu_cid); ocg_ui_view_set(OCG_VIEW_HOME); }
        break;
    case 2601:                                         /* DRAFT_CMD_DELETE */
        if (g_dmenu_did) ocg_dispatch_named_draft_delete(g_dmenu_cid, g_dmenu_did);
        else ocg_dispatch_draft_delete_ask(hwnd, g_dmenu_cid, g_dmenu_root);
        break;
    case 900: case 901: case 902: case 903: case 904: ocg_files_file_filter_set(cmd - 900); break;
    case OCG_FOLDER_CMD_STAR:
    case OCG_FOLDER_CMD_NEW: ocg_files_folder_cmd(hwnd, cmd); break;
    case 950: case 951: case 952: case 953: case 954: case 955: case 956: case 957:
    case 970: case 971: case 972: case 973: case 974: case 975: case 976: case 977:
        ocg_composer_vm_pick_device(hwnd, cmd < 970, cmd < 970 ? cmd - 950 : cmd - 970);
        break;
    case 958:                                          /* a screen recording without the camera box */
        if (!ocg_composer_vm_nocam()) { ocg_composer_vm_nocam_set(1); ocg_composer_vm_reopen(hwnd); }
        break;
    case 2040: case 2041: case 2042: case 2043:
        if (ocg_composer_vm_corner() != cmd - 2040) { ocg_composer_vm_corner_set(cmd - 2040); ocg_composer_vm_reopen(hwnd); }
        break;
    case 2000: case 2001: case 2002: case 2003: case 2004: case 2005: case 2006: case 2007: case 2008: case 2009: case 2010: case 2011: case 2012: case 2013: case 2014: case 2015: case 2016: case 2017: case 2018: case 2019: case 2020: case 2021: case 2022: case 2023: case 2024:
        /* What to record: 2000 the camera, 2001+ a screen or window. */
        if (ocg_ui_vm() == OCG_VM_REC && (ocg_bars_rec_phase() == OCG_REC_PREVIEW || ocg_bars_rec_phase() == OCG_REC_ERROR)) {
            int k = cmd - 2001;
            const char *id = k >= 0 && k < ocg_composer_vm_nscreens() ? ocg_composer_vm_screens()[k].id : "";
            if (strcmp(id, ocg_composer_vm_src())) {
                snprintf(ocg_composer_vm_src(), OCG_COMPOSER_VM_SRC_CAP, "%s", id);
                ocg_composer_vm_reopen(hwnd);
            }
        }
        break;
    case 990: case 991: case 992: {
        int q = cmd == 990 ? 360 : cmd == 991 ? 720 : 1080;
        if (q != ocg_composer_vm_quality()) {
            ocg_composer_vm_quality_set(q);
            ocg_prefs_save();
            if (ocg_ui_vm() == OCG_VM_REC && (ocg_bars_rec_phase() == OCG_REC_PREVIEW || ocg_bars_rec_phase() == OCG_REC_ERROR)) {
                if (ocg_bars_rec()) { ocv_recorder_close(ocg_bars_rec()); ocg_bars_rec_set(NULL); }
                ocg_composer_vm_tex_drop();
                ocg_composer_rec_open_devices(hwnd);
            }
        }
        break;
    }
    case 910: case 911: case 912:           ocg_files_file_sort_set(cmd - 910); break;
    case 920: case 921: case 922:           ocg_files_file_scope_set(cmd - 920); break;
    case 1000: ocg_field_show_and_focus(hwnd); break;
    case 1001: ocg_ui_app_quit(hwnd); break;
    case 8:  ocg_palette_open(hwnd); break;                    /* */
    case 9:  /* Browse channels (REQ-038): the directory's Channels tab */
        ocg_ui_close_overlays();
        ocg_dispatch_view_go(hwnd, OCG_VIEW_DIRECTORY);
        ocg_members_dir_tab_set(OCG_DIR_CHANNELS);
        oca_client_list_channels(ocg_ui_client());
        break;
    /* Pausing notifications (REQ-278). Presets are durations, as Slack's
     * are; "until tomorrow" resolves against the LOCAL clock here, which is the
     * whole reason the wire carries minutes rather than an instant. */
    case 57: oca_client_set_snooze(ocg_ui_client(), 0);   ocg_feedback_confirm("Notifications resumed."); break;
    case 58: oca_client_set_snooze(ocg_ui_client(), 30);  break;
    case 59: oca_client_set_snooze(ocg_ui_client(), 60);  break;
    case 62: oca_client_set_snooze(ocg_ui_client(), 120); break;
    /* Slack's "until tomorrow" means tomorrow MORNING, not midnight — the point
     * is to be reachable when the day starts, not the moment the date changes. */
    case 63: oca_client_set_snooze(ocg_ui_client(), ocg_status_minutes_until_local(9, 0, 1)); break;
    case 64: {   /* Custom: an end TIME, because that is how the thought arrives
                  * ("until 5") — the duration is arithmetic, not the decision. */
        /* Picked, not typed: the half-hour slots every other time in the app
         * offers (the quiet-hours schedule, send later), in the user's own 12- or
         * 24-hour format. A typed HH:MM asked people to know the format, and
         * rejected "5pm" with a toast after the fact. */
        static char opts[48 * 12];
        opts[0] = '\0';
        for (int k = 0; k < 48; k++) {
            char lbl[16]; ocg_ui_sched_time_label((uint16_t)(k * 30), lbl, sizeof lbl);
            size_t at = strlen(opts);
            snprintf(opts + at, sizeof opts - at, "%s%s", k ? "|" : "", lbl);
        }
        /* Open on the next slot after now, which is the likeliest answer. */
        int first = 0;
        {
            time_t now = ocg_ui_app_time(); struct tm tv;
            if (ocs_localtime_r(&now, &tv)) first = ((tv.tm_hour * 60 + tv.tm_min) / 30 + 1) % 48;
        }
        ocg_text_field f[1] = { { OCG_FF_SELECT, "Pause until", opts, "" } };
        snprintf(f[0].value, sizeof f[0].value, "%d", first);
        if (!ocg_modal_form_dialog(hwnd, "Pause notifications", f, 1)) break;
        int slot = atoi(f[0].value);
        if (slot < 0 || slot > 47) break;
        int hh = slot / 2, mm = slot % 2 ? 30 : 0;
        /* Today, or tomorrow if that time has passed — said back, since the list
         * itself does not say which day it means. */
        uint32_t mins = ocg_status_minutes_until_local(hh, mm, 0);
        if (!mins) break;
        oca_client_set_snooze(ocg_ui_client(), mins);
        {
            char lbl[16], msg[96];
            ocg_ui_sched_time_label((uint16_t)(slot * 30), lbl, sizeof lbl);
            time_t now = ocg_ui_app_time(); struct tm tv;
            int tomorrow = ocs_localtime_r(&now, &tv) && (hh * 60 + mm) <= (tv.tm_hour * 60 + tv.tm_min);
            snprintf(msg, sizeof msg, "Notifications paused until %s%s.", lbl, tomorrow ? " tomorrow" : "");
            ocg_feedback_confirm(msg);
        }
        break;
    }
    case 2:  oca_client_reconnect(ocg_ui_client()); break;
    case 3:  oca_client_logout(ocg_ui_client(), OCW_LOGOUT_THIS); ocg_workspaces_logging_out_set(1); break;
    case 5:  oca_client_logout(ocg_ui_client(), OCW_LOGOUT_ALL);  ocg_workspaces_logging_out_set(1); break;
    case 4:  ocg_search_open(hwnd); break;
    case 6: {
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Username",
                            "Who to open a direct message with.", "" } };
        if (!m || !ocg_modal_form_dialog(hwnd, "New direct message", f, 1) || !f[0].value[0]) break;
        uint64_t id = oca_model_user_id(m, f[0].value);
        /* An unknown name used to do nothing at all, which looked like a bug. */
        if (!id) { ocg_feedback_failed("No such user in this workspace."); break; }
        ocg_ui_view_set(OCG_VIEW_HOME);
        ocg_dms_open_dm_go(id);
        break; }
    case 7:  ocg_ui_view_set(OCG_VIEW_HOME); ocg_composer_upload_file(hwnd); break;
    /* By hand: an away of the person's own, never undone by input; active
     * ends either kind. */
    case 10: ocg_ui_away_manual_set(0); ocg_ui_away_auto_set(0); oca_client_set_presence(ocg_ui_client(), OCW_PRESENCE_ONLINE); break;
    case 11: ocg_ui_away_manual_set(1); ocg_ui_away_auto_set(0); oca_client_set_presence(ocg_ui_client(), OCW_PRESENCE_AWAY); break;
    case 51:     /* the status dialog — bespoke modal, see ocg_status_open */
        ocg_status_open(hwnd);
        break;
    case 66:     /* out of office (REQ-122): dates and a message */
        ocg_status_ooo_dialog(hwnd);
        break;
    case 67:
        if (ocg_ui_client()) oca_client_set_out_of_office(ocg_ui_client(), 0, 0, "");
        break;
    case 34:     /* deactivate your own account (REQ-033), said before it happens */
        ocg_modal_confirm_open(hwnd, OCG_CONF_DEACTIVATE_SELF, 0, "Deactivate your account?",
                     "You will be signed out on every device, and you will not be able to sign in. "
                     "Your messages stay. An owner or admin can bring your account back. If you are "
                     "this workspace's only owner, make someone else an owner first.",
                     "Deactivate");
        break;
    case 54:     /* REQ-182 */
        oca_client_list_sessions(ocg_ui_client());
        ocg_ui_modal_enter(hwnd, ocg_ui_sessions_open_ref());
        break;
    case 65: {   /* Profile — your own card in the context pane */
        const oca_model *m65 = ocg_ui_model();
        if (m65) { ocg_ui_view_set(OCG_VIEW_HOME); ocg_members_profile_open(m65->user_id); }
        break; }
    case 311:   /* the jump-to-date calendar's Jump: the day picked, where it was opened */
        if (!ocg_ui_jc_open()) break;
        if (!ocg_jumpcal_jc_d()) {
            if (!ocg_jumpcal_jc_err())
                ocg_jumpcal_jc_err_set(ocg_jumpcal_jc_edit() && ocg_jumpcal_jc_edit()->buf[0] ? "That is not a date OpenChime can read. Try 2026-05-03."
                                                          : "Pick a day first.");
            ocg_ui_invalidate();
            break;
        }
        {
            uint64_t cid = ocg_jumpcal_jc_cid(), parent = ocg_jumpcal_jc_parent(), day = ocg_ui_sch_ms(ocg_jumpcal_jc_y(), ocg_jumpcal_jc_m(), ocg_jumpcal_jc_d(), 0);
            ocg_ui_modal_finish(0);
            ocg_jumpcal_date_jump(cid, parent, day);
        }
        break;
    case 310:   /* the custom range card's Summarize (REQ-310) */
        if (!ocg_ui_sr_open()) break;
        {
            uint64_t rs, re;
            if (oca_sumcal_range(ocg_summary_sr_cal(), &rs, &re) != 0) { ocg_ui_invalidate(); break; }
            ocg_ui_modal_finish(0);
            ocg_summary_summarize_start(hwnd, ocg_summary_sr_cid(), OCW_SUM_RANGE, rs, re);
        }
        break;
    case 305:   /* the same card's Insert, opened by Insert a time */
        if (!ocg_ui_sch_open() || !ocg_ui_sch_insert()) break;
        {
            uint64_t at = ocg_ui_sch_ms(ocg_ui_sch_y(), ocg_ui_sch_m(), ocg_ui_sch_d(), ocg_composer_sch_min());
            ocg_ui_modal_finish(0);
            ocg_ui_sch_insert_set(0);
            ocg_composer_time_insert_commit(hwnd, at);
        }
        break;
    case 304:   /* the custom send-later card's Schedule */
        if (!ocg_ui_sch_open()) break;
        {
            uint64_t at = ocg_ui_sch_ms(ocg_ui_sch_y(), ocg_ui_sch_m(), ocg_ui_sch_d(), ocg_composer_sch_min());
            if (!ocg_ui_sch_future(at)) { ocg_composer_sch_err_set(1); ocg_ui_invalidate(); break; }
            ocg_ui_modal_finish(0);
            ocg_composer_sched_at(hwnd, at);
        }
        break;
    case 52:     /* clear — and when invoked from the status dialog's own
                  * footer, close the card: the clear IS the outcome. */
        oca_client_set_status(ocg_ui_client(), "", "", 0);
        if (ocg_ui_status_open()) ocg_ui_modal_finish(0);
        break;
    case 53: {   /* Edit profile — ONE screen owning identity (REQ-240) */
        /* Five fields, in the reference product's order: who you are, what you
         * are called here, what you do, how to refer to you, how to reach you,
         * and where you are. Display name is on this card rather than in a
         * dialog of its own — there were two sheets both titled "Edit profile",
         * which is one more than a person can be expected to tell apart. */
        ocg_text_field f[OCG_FORM_MAX_FIELDS] = {
            { OCG_FF_TEXT,   "Full name",    "Your name, as people would write it.", "" },
            { OCG_FF_TEXT,   "Display name", "How you appear to everyone in this workspace.", "" },
            { OCG_FF_TEXT,   "Title",        "Your role, shown on your profile.", "" },
            { OCG_FF_TEXT,   "Pronouns",     "Shown beside your name.", "" },
            { OCG_FF_TEXT,   "Phone",        "Only people in this workspace can see it.", "" },
            { OCG_FF_SELECT, "Timezone",     OCG_TZ_OPTIONS, "" },
            { OCG_FF_SELECT, "Read-aloud voice", OCG_VOICE_AUTO, "" },
        };
        /* The voice is only a ocg_field where the daemon speaks (REQ-295); against
         * one that does not, the form is the six it always was. */
        const oca_model *vm2 = ocg_ui_model();
        int has_voice = vm2 && oca_model_tts_available(vm2);
        int nfields = has_voice ? 7 : 6;
        if (has_voice) f[6].hint = ocg_prefs_voice_options(vm2);
        /* How the name is said (REQ-240), after the fields above so theirs keep
         * their places. */
        int pron_at = nfields++;
        f[pron_at].kind = OCG_FF_TEXT;
        f[pron_at].label = "Name pronunciation";
        f[pron_at].hint = "How your name is said, for example DAH-na LEE.";
        f[pron_at].value[0] = '\0';
        /* The whole profile, fresh, before the fields are filled: Save sends
         * every ocg_field back (SET_PROFILE replaces them all), so a phone this
         * device was never told would otherwise be saved as empty. Two seconds
         * at most; offline, the form opens on what is held. */
        if (ocg_ui_client() && vm2) {
            uint32_t seq0 = vm2->self_profile_seq;
            uint64_t until = ocg_ui_now_ms() + 2000;
            oca_client_get_profile(ocg_ui_client(), 0);
            while (ocg_ui_model() && ocg_ui_model()->self_profile_seq == seq0 && ocg_ui_model()->authed && ocg_ui_now_ms() < until) ocg_ui_pump_once();
        }
        const oca_model *pm2 = ocg_ui_model();
        const char *had_name = "";
        if (pm2) for (size_t i = 0; i < pm2->n_users; i++)
            if (pm2->users[i].user_id == pm2->user_id) {
                snprintf(f[0].value, sizeof f[0].value, "%s", pm2->users[i].full_name);
                snprintf(f[1].value, sizeof f[1].value, "%s", pm2->users[i].name);
                snprintf(f[2].value, sizeof f[2].value, "%s", pm2->users[i].title);
                snprintf(f[3].value, sizeof f[3].value, "%s", pm2->users[i].pronouns);
                snprintf(f[4].value, sizeof f[4].value, "%s", pm2->users[i].phone);
                /* A SELECT holds an INDEX, so the stored zone is looked up —
                 * and the list is built around it, so a zone this build does
                 * not ship still appears and still round-trips. Index 0 is
                 * "Not set", which is also where an empty value lands. */
                f[5].hint = ocg_prefs_tz_options_for(pm2->users[i].timezone);
                { int ti = ocg_prefs_tz_find(f[5].hint, pm2->users[i].timezone);
                  snprintf(f[5].value, sizeof f[5].value, "%d", ti < 0 ? 0 : ti); }
                snprintf(f[pron_at].value, sizeof f[pron_at].value, "%s", pm2->users[i].pronunciation);
                if (has_voice)
                    snprintf(f[6].value, sizeof f[6].value, "%d",
                             ocg_prefs_voice_index_of(pm2, pm2->users[i].voice_id));
                had_name = pm2->users[i].name;
                break;
            }
        /* Then the workspace's own fields (department, location...), in its
         * order, each with what I gave it. Copied out of the model: the form
         * pumps the loop, and the model may change under it. */
        static char pf_lbl[OCW_MAX_PROFILE_FIELDS][OCW_PROFILE_FIELD_LABEL_MAX + 1];
        static char pf_had[OCW_MAX_PROFILE_FIELDS][OCW_PROFILE_FIELD_VALUE_MAX + 1];
        enum { PPL_MAX = 256 };
        static char ppl_opts[16384];
        static uint64_t ppl_ids[PPL_MAX];
        int n_ppl = 0;
        int pf_person[OCW_MAX_PROFILE_FIELDS] = { 0 };
        uint64_t pf_ids[OCW_MAX_PROFILE_FIELDS];
        int nbuilt = nfields, npf = 0;
        if (pm2) for (uint8_t k = 0; k < pm2->n_pfields && nfields < OCG_FORM_MAX_FIELDS; k++) {
            const oca_pfield *pf = &pm2->pfields[k];
            snprintf(pf_lbl[npf], sizeof pf_lbl[npf], "%s", pf->label);
            snprintf(pf_had[npf], sizeof pf_had[npf], "%s", oca_model_profile_value(pm2, pm2->user_id, pf->id));
            pf_ids[npf] = pf->id;
            f[nfields].kind  = OCG_FF_TEXT;
            f[nfields].label = pf_lbl[npf];
            f[nfields].hint  = pf->kind == OCW_PROFILE_FIELD_LINK ? "A link, starting https://"
                             : pf->kind == OCW_PROFILE_FIELD_DATE ? "A date, as YYYY-MM-DD (such as 2026-06-01)" : "";
            snprintf(f[nfields].value, sizeof f[nfields].value, "%s", pf_had[npf]);
            pf_person[npf] = pf->kind == OCW_PROFILE_FIELD_PERSON;
            if (pf_person[npf]) {
                /* A person: picked from the workspace's people, the row the
                 * value names chosen (REQ-240). */
                if (!n_ppl) {
                    size_t o = (size_t)snprintf(ppl_opts, sizeof ppl_opts, "Nobody");
                    for (size_t u = 0; u < pm2->n_users && n_ppl < PPL_MAX; u++) {
                        const oca_member *mb = &pm2->users[u];
                        if (mb->disabled || mb->agent || oca_model_is_workspace_sender(pm2, mb->user_id)) continue;
                        int w = snprintf(ppl_opts + o, sizeof ppl_opts - o, "|%s", mb->full_name[0] ? mb->full_name : mb->name);
                        if (w <= 0 || (size_t)w >= sizeof ppl_opts - o) break;
                        o += (size_t)w;
                        ppl_ids[n_ppl++] = mb->user_id;
                    }
                }
                f[nfields].kind = OCG_FF_SELECT;
                f[nfields].hint = ppl_opts;
                int at = 0;
                uint64_t had = strtoull(pf_had[npf], NULL, 10);
                for (int u = 0; u < n_ppl; u++) if (had && ppl_ids[u] == had) at = u + 1;
                snprintf(f[nfields].value, sizeof f[nfields].value, "%d", at);
            }
            nfields++; npf++;
        }
        /* The photo sits beside the fields rather than behind a separate action:
         * one screen owns identity, and identity includes the picture. Not armed
         * over a form that is already open — that one would inherit the column. */
        if (!ocg_ui_form_open() && pm2) {
            ocg_modal_form_side()->on = 1;
            ocg_modal_form_side()->uid = pm2->user_id;
            ocg_modal_form_side()->upload_cmd = 55;
            ocg_modal_form_side()->remove_cmd = 56;
        }
        /* Hear each voice as it is picked, rather than choosing a name blind and
         * finding out on every message afterwards. */
        ocg_modal_form_on_pick_set(has_voice ? ocg_voice_profile_voice_picked : NULL);
        if (has_voice) {
            ocg_modal_form_action_field_set(6);
            ocg_modal_form_action_label_set("Play");
            ocg_modal_form_action_busy_label_set("Playing\u2026");
            ocg_modal_form_on_action_set(ocg_voice_profile_voice_play);
            ocg_modal_form_action_busy_set(0);
        }
        int saved = ocg_modal_form_dialog(hwnd, "Edit profile", f, nfields);
        ocg_modal_form_on_pick_set(NULL);
        ocg_modal_form_on_action_set(NULL);
        ocg_modal_form_action_field_set(-1);
        ocg_modal_form_action_busy_set(0);
        ocg_voice_preview_drop();
        if (!saved) break;
        char tz[64]; ocg_ui_sel_opt(f[5].hint, atoi(f[5].value), tz, sizeof tz);
        if (!strcmp(tz, OCG_TZ_UNSET)) tz[0] = '\0';
        /* An empty voice keeps whatever is set, which is exactly what
         * "Automatic" means to the daemon: it picks, once, and that choice then
         * shows here as the voice it chose. */
        const char *voice = has_voice ? ocg_ui_voice_id_at(ocg_ui_model(), atoi(f[6].value)) : "";
        oca_client_set_profile(ocg_ui_client(), f[0].value, f[2].value, f[3].value, f[4].value, tz, voice, f[pron_at].value);
        /* The workspace's fields are one value each on the wire: only those that
         * changed are sent, each answered by my whole profile. */
        for (int k = 0; k < npf; k++) {
            if (pf_person[k]) {   /* the row picked, as the person's id ("" for Nobody) */
                int at = atoi(f[nbuilt + k].value);
                if (at > 0 && at <= n_ppl) snprintf(f[nbuilt + k].value, sizeof f[nbuilt + k].value, "%llu", (unsigned long long)ppl_ids[at - 1]);
                else f[nbuilt + k].value[0] = '\0';
            }
            if (strcmp(f[nbuilt + k].value, pf_had[k]))
                oca_client_set_profile_field_value(ocg_ui_client(), pf_ids[k], f[nbuilt + k].value);
        }
        /* The display name is its own op on the wire (SET_DISPLAY_NAME), so the
         * one screen makes two calls — and only when it CHANGED, because a
         * rename fans a PROFILE_UPDATED to every connection in the workspace and
         * doing that on every Save would announce a change nobody made. */
        if (f[1].value[0] && strcmp(f[1].value, had_name))
            oca_client_set_display_name(ocg_ui_client(), f[1].value);
        break; }
    case 55: {   /* choose an image, upload it, claim it as the avatar */
        if (!ocg_ui_client()) break;
        char path[1024];
        if (!ocg_plat_pick_files(hwnd->sdl, "Images|*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp", 0, path, sizeof path)) break;
        /* The bytes need A channel to be uploaded into (the wire requires one) and
         * nothing is posted there. The SELF-DM is the honest choice: it is the one
         * conversation that is unambiguously the user's own space. Falling back to
         * the open conversation would put a stray attachment row in a shared
         * channel's storage accounting. */
        uint64_t up = 0;
        const oca_model *um = ocg_ui_model();
        if (um) for (size_t i = 0; i < um->n_channels; i++)
            if (um->channels[i].kind == OCW_CHANNEL_KIND_DM &&
                um->channels[i].peer_id == um->user_id) { up = um->channels[i].channel_id; break; }
        if (!up) up = ocg_ui_sel();
        if (!up) { ocg_feedback_confirm("Open a conversation first."); break; }
        oca_client_upload_avatar(ocg_ui_client(), up, path);
        break; }
    case 56:                                   /* */
        oca_client_set_avatar(ocg_ui_client(), 0);
        break;
    case 31: {   /* the workspace's own page, in the browser (AUTH.md §8.10) */
        char url[1200];
        if (oca_client_open_page(ocg_ui_client(), "account/password", NULL, url, sizeof url) == 0) ocg_workspaces_signin_open_url(url);
        else ocg_feedback_failed("Couldn't open the password page. Try again once you're connected.");
        break; }
    case 33: {   /* a local account's own address (REQ-240) */
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Email address",
                            "Shown on your profile; empty removes it. It does not sign you in anywhere.", "" } };
        if (ocg_modal_form_dialog(hwnd, "Change email address", f, 1)) oca_client_set_email(ocg_ui_client(), f[0].value);
        break; }
    case 32: {   /* the second step's page, in the browser (AUTH.md §8.6) */
        char url[1200];
        if (oca_client_open_page(ocg_ui_client(), "account/security", NULL, url, sizeof url) == 0) ocg_workspaces_signin_open_url(url);
        else ocg_feedback_failed("Couldn't open the two-step sign-in page. Try again once you're connected.");
        break; }
    case 40: ocg_members_invite_people(hwnd, OCW_ROLE_MEMBER); break;
    case 41: ocg_members_invite_people(hwnd, OCW_ROLE_ADMIN);  break;
    case 60: ocg_ui_view_set(OCG_VIEW_HOME); ocg_ui_close_overlays(); oca_client_toggle_storage(ocg_ui_client(), 1); oca_client_storage_status(ocg_ui_client()); break;
    case 61: ocg_ui_view_set(OCG_VIEW_HOME); ocg_ui_close_overlays(); ocg_admin_audit_focus_set(-1);   /* a fresh opening: no row chosen */
        oca_client_toggle_audit(ocg_ui_client(), 1); oca_client_audit_query(ocg_ui_client(), 0); break;
    case 87:   /* Admin > Groups (REQ-307) */
        ocg_ui_close_overlays();
        ocg_ui_view_set(OCG_VIEW_ADMIN); ocg_composer_layout_composer(hwnd);
        ocg_admin_select(OCG_ADM_GROUPS);
        break;
    case OCG_CMD_DEVICE_CHECK_MIC:   /* before voice input: the preferred microphone */
        ocg_calls_device_check(hwnd, 0);
        break;
    case 94:   /* Admin > Custom emoji (REQ-072), which a member is shown too */
        ocg_admin_emoji_manage_open(hwnd);
        break;
    case 74:  /* Threads (REQ-062), the same destination the shelf row opens.
               * 51/52 belong to the profile menu's status items — the dispatch
               * space is shared, which is exactly the collision the context
               * menus were given their own numbering to avoid. */
        ocg_ui_close_overlays();
        ocg_ui_view_set(OCG_VIEW_THREADS);
        oca_client_list_threads(ocg_ui_client(),
            ocg_thread_threads_unread() ? OCW_THREADF_UNREAD : OCW_THREADF_ALL);
        break;
    case OCG_RAIL_CMD_HIDE: {
        const oca_model *hm = ocg_ui_model();
        const char *nm = NULL;
        for (int k = 0; k < OCG_RAIL_N_ITEMS; k++) if ((uint64_t)ocg_ui_rail_items[k].act == ocg_menu_target()) nm = ocg_ui_rail_items[k].name;
        if (!nm || !strcmp(nm, "home")) break;
        if (!hm || !hm->settings_synced) { ocg_feedback_failed("Your settings are still loading. Try again in a moment."); break; }
        for (int j = 0; j < ocg_ui_rail()->n; j++)
            if (!strcmp(ocg_ui_rail()->v[j].name, nm)) ocg_ui_rail()->v[j].shown = 0;
        ocg_ui_rail_opts_save(hm);
        ocg_feedback_confirm("Hidden from the rail. It is still in the command palette (Ctrl+K).");
        ocg_ui_invalidate();
        break; }
    case OCG_RAIL_CMD_CUSTOMIZE:
        ocg_prefs_pref_cat_set(OCG_PC_APPEARANCE);
        ocg_ui_modal_enter(hwnd, ocg_ui_prefs_open_ref());
        ocg_prefs_nav_jump_set(1);
        break;
    case OCG_GOTO_CMD_DMS:      ocg_ui_close_overlays(); ocg_dispatch_view_go(hwnd, OCG_VIEW_DMS);      break;
    case OCG_GOTO_CMD_ACTIVITY: ocg_ui_close_overlays(); ocg_dispatch_view_go(hwnd, OCG_VIEW_ACTIVITY); break;
    case OCG_GOTO_CMD_FILES:    ocg_ui_close_overlays(); ocg_dispatch_view_go(hwnd, OCG_VIEW_FILES);    break;
    case OCG_GOTO_CMD_LATER:    ocg_ui_close_overlays(); ocg_dispatch_view_go(hwnd, OCG_VIEW_LATER);    break;
    case OCG_GOTO_CMD_ADMIN: {
        const oca_model *gm = ocg_ui_model();
        if (gm && ocg_ui_self_role(gm) >= OCW_ROLE_ADMIN) { ocg_ui_close_overlays(); ocg_dispatch_view_go(hwnd, OCG_VIEW_ADMIN); }
        break; }
    case 75:  /* The people directory (REQ-289). */
        ocg_ui_close_overlays();
        ocg_ui_view_set(OCG_VIEW_DIRECTORY);
        ocg_members_dir_tab_set(OCG_DIR_PEOPLE);
        oca_client_list_users(ocg_ui_client());
        break;
    case 50:  /* The schedule lives in the Notifications overlay now (REQ-136),
               * inline as Slack keeps it — so this entry, and the palette's, open
               * that rather than a dialog that could disagree with it. */
        oca_client_list_notify_prefs(ocg_ui_client());
        ocg_ui_modal_enter(hwnd, ocg_ui_notify_open_ref());
        break;
    case 70: ocg_ui_modal_enter(hwnd, ocg_ui_prefs_open_ref()); break;
    case 76:   /* a person's AI clients (AUTH.md §8.13): Preferences, at their category */
        ocg_prefs_pref_cat_set(OCG_PC_AICLIENTS);
        ocg_prefs_conns_refresh();
        ocg_ui_modal_enter(hwnd, ocg_ui_prefs_open_ref());
        break;
    case 73: {   /* catch-up, in ONE frame (MARK_ALL_READ). This was a loop over
                  * CLIENT_ACK, which cost a round trip per unread conversation
                  * and made the one menu item that exists for a busy workspace
                  * most expensive exactly there. The count is still read from
                  * the model, because it is what to SAY -- the daemon decides
                  * what to mark, and may reach one message further. */
        if (!m) break;
        /* What the sidebar shows unread, by the same rule as its badges and
         * dots. Comparing the newest message seen with the read marker counted
         * a conversation whose newest was a thread reply, your own message or
         * anything else that is no one's unread, so a second Shift+Esc said
         * "Marked 1 conversation read." with nothing unread anywhere. */
        int n = 0;
        for (size_t i = 0; i < m->n_channels; i++) {
            int an = 0, adot = 0;
            oca_model_badge(m, &m->channels[i], &an, &adot);
            if (an || adot) n++;
        }
        if (n && ocg_prefs_confirm_all()) {   /* asked first: the answer clears them (OCG_CONF_MARK_ALL) */
            char q[80];
            snprintf(q, sizeof q, "Mark %d conversation%s as read?", n, n == 1 ? "" : "s");
            ocg_modal_confirm_open(hwnd, OCG_CONF_MARK_ALL, (uint64_t)n, "Mark all as read", q, "Mark read");
            break;
        }
        if (n) oca_client_mark_all_read(ocg_ui_client());
        char msg[64];
        snprintf(msg, sizeof msg, n ? "Marked %d conversation%s read." : "Nothing unread.",
                 n, n == 1 ? "" : "s");
        ocg_feedback_confirm(msg);
        break; }
    case 71: oca_client_list_notify_prefs(ocg_ui_client()); ocg_ui_modal_enter(hwnd, ocg_ui_notify_open_ref()); break;   /* */
    case 72: ocg_ui_modal_enter(hwnd, ocg_ui_keys_open_ref()); break;   /* */
    case 89: ocg_about_whatsnew_set(0); ocg_about_article_set(-1); ocg_ui_modal_enter(hwnd, ocg_ui_about_open_ref()); break;
    case OCG_HELP_CMD_LIST:
        /* The articles: the palette, in its help mode, over whatever is open. */
        if (ocg_ui_about_open()) { ocg_ui_about_open_set(0); ocg_about_article_set(-1); }
        ocg_palette_open_help(hwnd);
        break;
    case OCG_HELP_CMD_TOUR: ocg_ui_close_overlays(); ocg_tour_start(); break;
    case OCG_ABOUT_CMD_WHATSNEW:
        ocg_about_article_set(-1);
        /* This build's notes, asked of the workspace's daemon by its build id,
         * which asks central (PROTOCOL.md §5.16r); a source build is not a
         * release and is not asked about. */
        ocg_about_whatsnew_set(1);
        if (!oca_releasenotes_askable(OCW_BUILD_ID)) ocg_about_wn_set(OCG_WN_NOTRELEASE);
        else if (!ocg_ui_client()) ocg_about_wn_set(OCG_WN_FAILED);
        else { ocg_about_wn_set(OCG_WN_LOADING); oca_client_get_release_notes(ocg_ui_client(), OCW_BUILD_ID); }
        if (!ocg_ui_about_open()) ocg_ui_modal_enter(hwnd, ocg_ui_about_open_ref());
        ocg_ui_invalidate();
        break;
    case OCG_WN_CMD_OPEN: {
        char url[200];
        snprintf(url, sizeof url, "%s%s", OCA_RN_PAGE_URL, OCW_BUILD_ID);
        ocg_workspaces_signin_open_url(oca_releasenotes_askable(OCW_BUILD_ID) ? url : OCA_RN_INDEX_URL);
        break; }
    case OCG_WSM_CMD_UNUSED:    ocg_workspaces_wsu_open(hwnd); break;
    case OCG_WSM_CMD_UNUSED_GO: ocg_workspaces_wsu_continue(hwnd); break;
    case OCG_WSM_CMD_UNREACH:   ocg_workspaces_wsp_start(); break;
    case OCG_WSM_CMD_REMOVE_ALL: {
        if (ocg_workspaces_n_sw() <= 0) break;
        char what[48], body[320];
        if (ocg_workspaces_n_sw() == 1) snprintf(what, sizeof what, "the 1 remembered workspace");
        else             snprintf(what, sizeof what, "all %d remembered workspaces", ocg_workspaces_n_sw());
        snprintf(body, sizeof body,
                 "Remove %s from this device?\n\n"
                 "Each one's saved sign-in is deleted, the one you are signed in to "
                 "included, which signs you out. You can add any of them again by "
                 "entering its address.", what);
        ocg_modal_confirm_open(hwnd, OCG_CONF_WS_FORGET_ALL, 0, "Remove all workspaces?", body, "Remove all");
        break; }
    case OCG_CHP_CMD_COPY: {               /* Channel properties' footer: the channel's id */
        char t[32];
        snprintf(t, sizeof t, "%llu", (unsigned long long)ocg_chprops_cid());
        ocg_ui_copy_to_clipboard(hwnd, t);
        ocg_feedback_confirm("Channel ID copied.");
        break; }
    case OCG_ABOUT_CMD_COPY: {
        char t[256];
        ocg_about_text(ocg_ui_model(), t, sizeof t);
        ocg_ui_copy_to_clipboard(hwnd, t);
        ocg_feedback_confirm("Copied");
        break; }
    case OCG_SV_CMD_COPY: {                /* a snippet's whole text (REQ-226) */
        const char *t = ocg_msgtext_snip_text(ocg_transcript_sv_aid(), NULL);
        if (t) { ocg_ui_copy_to_clipboard(hwnd, t); ocg_feedback_confirm(ocg_transcript_sv_is_file() ? "Copied." : "Snippet copied."); }
        else ocg_feedback_failed("The snippet has not loaded yet.");
        break; }
    case OCG_SV_CMD_EDIT: {                /* its uploader's: the viewer makes way for the dialog */
        uint64_t mid = ocg_transcript_sv_mid(), aid = ocg_transcript_sv_aid();
        ocg_ui_modal_finish(0);
        ocg_composer_snippet_edit(hwnd, mid, aid);
        break; }
    case OCG_SRC_CMD_COPY:                 /* a message's source, every byte as stored */
        if (ocg_transcript_src_text()) { ocg_ui_copy_to_clipboard(hwnd, ocg_transcript_src_text()); ocg_feedback_confirm("Source copied."); }
        break;
    case OCG_SV_CMD_SAVE: {                /* ...or its file, as any download */
        oca_attachment a; memset(&a, 0, sizeof a);
        a.id = ocg_transcript_sv_aid();
        snprintf(a.filename, sizeof a.filename, "%s", ocg_transcript_sv_file());
        snprintf(a.mime, sizeof a.mime, "text/plain");
        ocg_draw_download_attachment(hwnd, &a);
        break; }
    /* "Add a workspace…" drops the current session and goes to the same sign-in
     * view the app starts on — one sign-in implementation, not two. */
    /* Adding a workspace must not sign you out of the one you are in — which is
     * exactly what ocg_workspaces_reset_session() here used to do. Park the current one and
     * sign in alongside it. */
    case 85:     /* the sidebar's Unreads-only toggle, from its chip or the palette */
        ocg_menu_sb()->unreads_only = !ocg_menu_sb()->unreads_only;
        ocg_sidebar_sb_scroll_set(0);              /* the list just changed length under the scroll */
        ocg_sidebar_opts_save();
        ocg_ui_invalidate();
        break;
    case 86: {   /* talking mode, from its header button or a screen reader */
        const oca_model *lm = ocg_ui_model();
        if (lm && oca_model_tts_available(lm) && ocg_ui_sel())
            ocg_voice_listen_set(hwnd, oca_model_listening_channel(lm) != ocg_ui_sel());
        break; }
    case 84: {   /* REQ-072: upload an image and register it as :name: */
        if (!ocg_ui_client()) break;
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Shortcode",
                            "Letters, digits, - and _ . Used as :name: in messages.", "" } };
        if (!ocg_modal_form_dialog(hwnd, "Add custom emoji", f, 1) || !f[0].value[0]) break;
        char name[OCW_EMOJI_NAME_MAX + 1];      /* 48 bytes and the terminator, as the daemon takes */
        snprintf(name, sizeof name, "%s", f[0].value);
        for (char *q2 = name; *q2; q2++) if (*q2 >= 'A' && *q2 <= 'Z') *q2 += 32;
        char path[1024];
        if (!ocg_plat_pick_files(hwnd->sdl, "Images|*.png;*.gif;*.jpg;*.jpeg;*.webp", 0, path, sizeof path)) break;
        /* Uploaded into the self-DM for the same reason an avatar is: the bytes need
         * a channel and that is the user's own space. Nothing is posted there. */
        uint64_t up = 0;
        const oca_model *em = ocg_ui_model();
        if (em) for (size_t i = 0; i < em->n_channels; i++)
            if (em->channels[i].kind == OCW_CHANNEL_KIND_DM &&
                em->channels[i].peer_id == em->user_id) { up = em->channels[i].channel_id; break; }
        if (!up) up = ocg_ui_sel();
        if (!up) { ocg_feedback_confirm("Open a conversation first."); break; }
        oca_client_upload_emoji(ocg_ui_client(), up, name, path);
        ocg_admin_emoji_add_wait(name);
        break; }
    case 83:      /* REQ-056: a group DM — open the picker */
        /* This was a one-line form asking for "two to eight usernames, comma
         * separated". It worked, and it was the wrong shape: you had to know and
         * spell names the app was already listing on screen, an unknown one
         * failed the whole thing, and ARCH-82 says this GUI is affordance-driven.
         * The picker is the same list of people, with a tick. */
        ocg_ui_close_overlays();
        ocg_composer_nm_editor_take();
        ocg_ui_view_set(OCG_VIEW_NEWMSG); ocg_composer_nm_to_focus_set(1);
        ocg_composer_tgt_clear();
        ocg_composer_newmsg_restore();
        ocg_composer_layout_composer(hwnd);
        break;
    case 82: {   /* 82 because 10 and 11 are the presence items */
        if (ocg_menu_sb()->n_custom >= (int)OCA_SB_CUSTOM_MAX) {
            ocg_feedback_failed("You already have 8 sections.");
            break;
        }
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Section name",
                            "A heading in your sidebar. Only you see it.", "" } };
        if (!ocg_modal_form_dialog(hwnd, "New section", f, 1) || !f[0].value[0]) break;
        if (oca_sidebar_section_add(ocg_menu_sb(), f[0].value) < 0)
            ocg_feedback_failed("That name is not usable.");
        else
            ocg_sidebar_opts_save();
        break; }
    case 80: ocg_workspaces_signin_begin_add(hwnd); break;
    case 81:
        /* A fresh opening starts at the top with no row chosen; coming BACK to it
         * from a confirmation keeps both (ocg_ui_modal_finish). */
        ocg_workspaces_sw_book_load(); ocg_wsmgr_focus_set(-1); ocg_draw_ovl_kind_set(0);
        if (ocg_field_wsm_q()) ocg_field_set(ocg_field_wsm_q(), "");
        ocg_ui_modal_enter(hwnd, ocg_ui_wsmgr_open_ref());
        /* The keyboard starts in the filter box: typing filters at once. */
        if (ocg_field_wsm_q()) { ocg_field_show(ocg_field_wsm_q(), 1); ocg_field_focus_set(ocg_field_wsm_q()); }
        break;
    default:
        /* Section Filter/Sort (see SEC_CMD). */
        /* The range covers the custom sections too (numbered from
         * OCA_SB_CUSTOM_BASE), which is why it is not OCA_SB_SECTIONS * 16. */
        if (cmd >= 200 && cmd < 200 + (OCA_SB_CUSTOM_BASE + (int)OCA_SB_CUSTOM_MAX) * 16) {
            int sec = (cmd - 200) / 16, slot = (cmd - 200) % 16;
            if (slot == 0)                   oca_sb_set_collapsed(ocg_menu_sb(), sec, (uint8_t)!oca_sb_collapsed_of(ocg_menu_sb(), sec));
            else if (slot >= 1 && slot <= 3) oca_sb_set_sort(ocg_menu_sb(), sec, (uint8_t)(slot - 1));
            else if (slot >= 4 && slot <= 6) oca_sb_set_filter(ocg_menu_sb(), sec, (uint8_t)(slot - 4));
            else if (slot == 7) {                       /* rename */
                int ci = oca_sb_custom_index(sec);
                if (ci >= 0 && ci < ocg_menu_sb()->n_custom) {
                    ocg_text_field f[1] = { { OCG_FF_TEXT, "Section name",
                                        "A heading in your sidebar. Only you see it.", "" } };
                    snprintf(f[0].value, sizeof f[0].value, "%s", ocg_menu_sb()->custom[ci].name);
                    ocg_sidebar_sb_menu_sec_set(-1);
                    if (ocg_modal_form_dialog(hwnd, "Rename section", f, 1) && f[0].value[0])
                        oca_sidebar_section_rename(ocg_menu_sb(), ci, f[0].value);
                }
            } else if (slot >= 9 && slot <= 11) {       /* the display options, whichever menu */
                oca_sidebar_opts *so = ocg_menu_sb();
                if (slot == 9)       so->hide_muted = (uint8_t)!so->hide_muted;
                else if (slot == 10) so->private_apart = (uint8_t)!so->private_apart;
                else                 so->mentions_first = (uint8_t)!so->mentions_first;
            } else if (slot == 8) {                     /* remove */
                int ci = oca_sb_custom_index(sec);
                /* No confirmation: a section is a view, its conversations return to
                 * Channels/DMs, and nothing is lost. Confirming a reversible display
                 * change teaches people to click through confirmations. */
                if (ci >= 0) oca_sidebar_section_remove(ocg_menu_sb(), ci);
            }
            ocg_sidebar_sb_menu_sec_set(-1);
            ocg_sidebar_opts_save();
            break;
        }
        if (cmd >= 100 && cmd - 100 < ocg_workspaces_n_sw() && !ocg_workspaces_sw()[cmd - 100].current) {
            int i = cmd - 100;
            int slot = ocg_workspaces_ws_find(ocg_workspaces_sw()[i].ws);
            /* Open, or with its session still saved: back to it, signing in only
             * when there is no session to go back with. */
            if ((slot >= 0 && ocg_workspaces_wss()[slot].client) || ocg_workspaces_have_stored_token(ocg_workspaces_sw()[i].ws))
                ocg_ui_switch_workspace(hwnd, ocg_workspaces_sw()[i].ws, "");
            else ocg_workspaces_signin_begin_known(hwnd, ocg_workspaces_sw()[i].ws, ocg_workspaces_sw()[i].user);
        }
        break;
    }
    ocg_ui_invalidate();
}

int ocg_dispatch_main_main_is_conversation(void) {
    /* The call view's side panel is the call's conversation, typed into. */
    if (ocg_ui_view() == OCG_VIEW_CALL) {
        ocg_irect rc; ocg_ui_client_rect(ocg_bars_main(), &rc);
        return ocg_ui_call_chat_left(OCG_DIPF(rc.right)) > 0;
    }
    if (!ocg_ui_transcript_shell()) return 0;
    const oca_model *m = ocg_ui_model();
    /* A middle-column surface that is not a conversation: search results, the
     * Pins/Files/About tabs, the admin reports. You cannot type into any of
     * them, so a composer sitting under them is an input with nothing behind it.
     *
     * A THREAD is the exception and must stay: its pane is a conversation and
     * the composer is how you reply to it. */
    if (m && !m->thread_open &&
        (m->search_open || m->pinlist_open || m->filelist_open || m->weblist_open ||
         m->storage_open || m->audit_open))
        return 0;
    if (ocg_ui_tab() == OCG_TAB_ABOUT) return 0;
    if (ocg_ui_tab() == OCG_TAB_LINK && m && !m->thread_open) return 0;   /* a link on its card */
    return !ocg_ui_dm_index_view();
}

void ocg_dispatch_main_layout_find(ocg_window *hwnd) {
    (void)hwnd;   /* the sidebar has a fixed width; geometry is constant */
    if (!ocg_field_find()) return;
    /* Shown only when the column actually holds the channel list this box
     * filters -- see ocg_dispatch_sidebar_kind(). Asking "does this view have a sidebar" is
     * what let it leak into the DMs and Activity lists. */
    ocg_field_show(ocg_field_find(), ocg_dispatch_sidebar_kind() == OCG_SBK_CHANNELS && !ocg_ui_window_is_covered());
}

void ocg_dispatch_main_palette_close(ocg_window *hwnd) {
    (void)hwnd;
    /* Dismissing the picker cancels the forward. Leaving ocg_palette_fwd_mid() set would turn
     * the NEXT palette open — a plain jump-to — into a silent forward. */
    /* Said, as choosing no conversation says it: closed in silence, a person
     * could not tell a cancelled forward from one still on its way. */
    if (ocg_palette_fwd_mid() && !ocg_palette_pal_accepting()) {
        ocg_palette_fwd_mid_set(0); ocg_palette_fwd_cid_set(0); ocg_feedback_confirm("Forward cancelled.");
    }
    if (ocg_palette_move_mid() && !ocg_palette_pal_accepting()) {
        ocg_palette_move_mid_set(0); ocg_palette_move_cid_set(0); ocg_feedback_confirm("Move cancelled.");
    }
    ocg_ui_pal_open_set(0); ocg_palette_pal_sel_set(0);
    if (ocg_field_pal_edit()) ocg_field_show(ocg_field_pal_edit(), 0);
    ocg_composer_ed_focus(ocg_bars_main());
    ocg_ui_invalidate();
}

void ocg_dispatch_main_layout_signin(ocg_window *hwnd) {
    (void)hwnd;
    if (!ocg_field_si_e_ws()) return;
    int on = (ocg_ui_view() == OCG_VIEW_SIGNIN && !ocg_workspaces_si_connecting() && !ocg_ui_modal_open());
    ocg_field_show(ocg_field_si_e_ws(), on && ocg_workspaces_si_step() == 1);
    /* No credentials are typed here any more (AUTH.md §8.10): the fields stay
     * hidden, and the page in the browser asks. */
    ocg_field_show(ocg_field_si_e_user(), 0);
    ocg_field_show(ocg_field_si_e_pass(), 0);
}

void ocg_dispatch_main_switch_workspace(ocg_window *hwnd, const char *ws, const char *cred) {
    if (!ws || !ws[0]) return;
    int existing = ocg_workspaces_ws_find(ws);
    if (existing >= 0 && ocg_workspaces_wss()[existing].client) {
        ocg_workspaces_ws_save_active();
        ocg_ui_close_overlays();
        ocg_workspaces_ws_load(existing);
        ocg_workspaces_announce_current();   /* said, as Ctrl+N's switch is: from the switcher it was silent */
        ocg_ui_view_set(OCG_VIEW_HOME);
        ocg_ui_layout_signin(hwnd);
        ocg_composer_layout_composer(hwnd);
        ocg_ui_invalidate();
        return;
    }
    ocg_workspaces_ws_save_active();          /* keep the current one running */
    ocg_ui_close_overlays();
    ocg_ui_client_set(NULL);           /* not a stop: the old client lives on in its slot */
    ocg_ui_sel_set(0); ocg_history_scroll_set(0); ocg_workspaces_post_auth_set(0); ocg_prefs_read_set(0); ocg_msgtext_has_sel_set(0);
    ocg_ui_n_backfilled_set(0); ocg_composer_edit_msg_set(0); ocg_feedback_fb()->n = 0; ocg_workspaces_err_seen()[0] = '\0';
    ocg_ui_view_set(OCG_VIEW_HOME);
    if (!ocg_workspaces_connect_start(ws, cred ? cred : "")) {
        /* Nothing is running now, so the sign-in view is where the user can act:
         * it words an unresolvable workspace already. */
        ocg_ui_view_set(OCG_VIEW_SIGNIN);
        ocg_workspaces_signin_begin(hwnd, ws, cred);
        snprintf(ocg_workspaces_si_err(), OCG_WORKSPACES_SI_ERR_CAP, "'%s' not found: does not resolve in DNS", ws);
    }
    ocg_ui_layout_signin(hwnd);
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

void ocg_dispatch_open_profile_menu(ocg_window *hwnd) {
    /* The reference's profile popover, item for item (its shape, not a copy):
     * identity header, an input-look status row, ONE away/active toggle worded
     * from live presence, "Pause notifications \xE2\x80\xBA" whose durations
     * live in the app's one deliberate flyout (drawn beside this panel), then
     * Profile / Preferences / Sign out. The commands this menu no longer
     * lists — photo, display name, password, sessions — live as buttons on
     * the SELF profile card, where Slack keeps their equivalents too. */
    const oca_model *pm = ocg_ui_model();
    uint8_t pres = pm ? oca_model_presence_of((oca_model *)pm, pm->user_id) : 0;
    ocg_menu_n_mi_set(0);
    mi_userheader();
    mi_statusrow(51);
    /* Out of office (REQ-122), beside the status rather than in it: set, or
     * when set, its end and the way to clear it. */
    {
        static char ool[96];
        const oca_member *me = pm ? oca_model_ooo_active(pm, pm->user_id, ocg_ui_wall_ms()) : NULL;
        /* One set to start later is cleared the same way, before it starts. */
        const oca_member *later = NULL;
        for (size_t i = 0; pm && !me && i < pm->n_users; i++)
            if (pm->users[i].user_id == pm->user_id && pm->users[i].ooo_end > ocg_ui_wall_ms() &&
                pm->users[i].ooo_start > ocg_ui_wall_ms())
                later = &pm->users[i];
        if (me) {
            oca_model_ooo_label(me, ool, sizeof ool);
            OCG_MI_ITEM(66, ool);
            OCG_MI_ITEM(67, "Clear out of office");
        } else if (later) {
            time_t ts = (time_t)(later->ooo_start / 1000);
            struct tm lt;
            char from[32] = "";
            if (ocs_localtime_r(&ts, &lt)) strftime(from, sizeof from, "%d %b", &lt);
            snprintf(ool, sizeof ool, "Out of office from %s\xE2\x80\xA6", from[0] == '0' ? from + 1 : from);
            OCG_MI_ITEM(66, ool);
            OCG_MI_ITEM(67, "Clear out of office");
        } else {
            OCG_MI_ITEM(66, "Set out of office\xE2\x80\xA6");
        }
    }
    OCG_MI_ITEM(pres == OCW_PRESENCE_ONLINE ? 11 : 10,
            pres == OCW_PRESENCE_ONLINE ? "Set yourself as away"
                                       : "Set yourself as active");
    if (pm && oca_model_snoozed(pm)) {
        char lbl[64];
        ocg_status_snooze_until_sentence(pm->snooze_until_ms, lbl, sizeof lbl);
        mi_subitem(SUBCMD_PAUSE, lbl);
    } else {
        mi_subitem(SUBCMD_PAUSE, "Pause notifications");
    }
    OCG_MI_ITEM(OCG_CMD_FOCUS, ocg_ui_focus()->active ? "End focus" : "Focus\xE2\x80\xA6");
    OCG_MI_SEP();
    OCG_MI_ITEM(65, "Profile");
    OCG_MI_ITEM(70, "Preferences  (Ctrl+,)");
    if (pm && oca_model_connections_on(pm)) OCG_MI_ITEM(76, "AI clients");
    OCG_MI_SEP();
    OCG_MI_ITEM_D(3, "Sign out");
    ocg_ui_menu_set(OCG_MENU_PROFILE); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(248);
    ocg_menu_submenu_close();
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    /* OCG_DIPF, as every other anchor does — raw pixels put the menu low at >100%.
     * The You slot grows when a status emoji is stacked above the avatar, and
     * the menu anchors to the slot's true top. */
    float profile_top = OCG_DIPF(rc.bottom) - OCG_RAIL_IH - 6 - ocg_sidebar_you_slot_extra(ocg_ui_model());
    ocg_menu_x_set(OCG_RAIL_W + 8);
    ocg_menu_y_set(profile_top - ocg_menu_total_height());
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
}

void ocg_dispatch_open_new_menu(ocg_window *hwnd) {
    ocg_menu_n_mi_set(0);
    OCG_MI_ITEM(1, "New channel");
    OCG_MI_ITEM(6, "New direct message");
    OCG_MI_ITEM(83, "New group message");   /* REQ-056 */
    if (ocg_msgtext_poll_offered(ocg_ui_model())) OCG_MI_ITEM(90, "New poll");   /* REQ-225 */
    if (ocg_ui_sel()) OCG_MI_ITEM(96, "New snippet");               /* REQ-226 */
    if (ocg_msgtext_poll_offered(ocg_ui_model())) OCG_MI_ITEM(97, "New to-do list");
    OCG_MI_ITEM(7, "Upload a file");
    OCG_MI_SEP();
    OCG_MI_ITEM(4, "Search messages");
    /* the palette had exactly one caller — Ctrl+K. No
     * menu entry, no button, nothing. ARCH-82 says this GUI is affordance-driven,
     * and the palette was the one surface reachable only by a keystroke. */
    OCG_MI_ITEM(8, "Jump to  (Ctrl+K)");
    OCG_MI_ITEM(9, "Browse channels");
    OCG_MI_ITEM(82, "New sidebar section");   /* */
    /* REQ-072: only for whom the workspace lets add one (custom_emoji_add). */
    if (ocg_ui_model() && oca_model_may_add_emoji(ocg_ui_model())) OCG_MI_ITEM(84, "Add custom emoji");
    ocg_ui_menu_set(OCG_MENU_NEW); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(224);
    ocg_menu_x_set(OCG_RAIL_W + 8);
    /* Bottom-aligned to the New button, so the menu grows upward out of the thing
     * you clicked. Falls back to the window bottom only if the rail has not been
     * painted yet. */
    float btop = 0, bbot = 0;
    if (ocg_sidebar_rail_rect_of(OCG_NAV_NEW, &btop, &bbot)) {
        ocg_menu_y_set(bbot - ocg_menu_total_height());
    } else {
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        ocg_menu_y_set(OCG_DIPF(rc.bottom) - 8 - ocg_menu_total_height());
    }
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
}

void ocg_dispatch_fields_create(void) {
    ocg_split_fields_create();
    static ocg_field find, efind, srch, pal, pick, si[3], csubj, sfd[3];
    for (int i = 0; i < 3; i++) {
        ocg_field_init(&sfd[i], "YYYY-MM-DD", 0, 0);
        sfd[i].key = ocg_search_sf_date_key; sfd[i].maxlen = 10; ocg_field_sf_date()[i] = &sfd[i];
    }
    ocg_field_init(&csubj, "What is the call about? (optional)", 0, 0);
    csubj.maxlen = OCW_CALL_SUBJECT_MAX; ocg_calls_cpick_subject_set(&csubj);
    static ocg_field cq;
    ocg_field_init(&cq, "Add people, a group or a channel", 0, 0);
    cq.maxlen = 79; ocg_calls_cpick_q_set(&cq);
    ocg_field_cpick_set(&csubj, &cq);
    ocg_field_init(&find, "Find a conversation", 0, 0);
    find.key = ocg_header_find_key; find.changed = ocg_header_find_changed; find.maxlen = 63; ocg_field_find_set(&find);
    ocg_field_init(&efind, "Search custom emoji", 0, 0);
    efind.key = ocg_emoji_efind_key; efind.changed = ocg_emoji_efind_changed; efind.maxlen = 47; ocg_field_efind_set(&efind);
    static ocg_field wsmq;
    ocg_field_init(&wsmq, "Filter by name or address", 0, 0);
    wsmq.key = ocg_wsmgr_wsm_q_key; wsmq.changed = ocg_wsmgr_wsm_q_changed; wsmq.maxlen = 79; ocg_field_wsm_q_set(&wsmq);
    ocg_field_init(&srch, "Search messages", 0, 0);
    srch.key = ocg_search_srch_key; srch.changed = ocg_search_srch_changed; srch.maxlen = 255; ocg_field_srch_set(&srch);
    ocg_field_init(&pal, "Run an action or jump to a conversation", 0, 0);
    pal.key = ocg_palette_pal_key; pal.changed = ocg_palette_pal_changed; pal.maxlen = 511; ocg_field_pal_edit_set(&pal);
    ocg_field_init(&pick, "Search emoji", 0, 0);
    pick.key = ocg_dms_pick_key; pick.changed = ocg_dms_pick_changed; pick.maxlen = 63; ocg_field_pick_edit_set(&pick);
    ocg_field_init(&si[0], "your-workspace", 0, 0);
    si[0].key = ocg_workspaces_si_key; si[0].changed = ocg_workspaces_si_ws_changed; si[0].maxlen = 319; ocg_field_si_e_ws_set(&si[0]);
    ocg_field_init(&si[1], NULL, 0, 0); si[1].key = ocg_workspaces_si_key; si[1].maxlen = 319; ocg_field_si_e_user_set(&si[1]);
    ocg_field_init(&si[2], NULL, 0, 1); si[2].key = ocg_workspaces_si_key; si[2].maxlen = 319; ocg_field_si_e_pass_set(&si[2]);
    ocg_ui_layout_find(ocg_bars_main());
    ocg_ui_layout_signin(ocg_bars_main());
}

int ocg_dispatch_main_picker_click(ocg_window *hwnd, int x, int y) {
    if (ocg_draw_in_rect(ocg_emoji_pick_panel(), (float)x, (float)y)) {
        if (ocg_draw_in_rect(ocg_emoji_pick_manage(), (float)x, (float)y)) { ocg_admin_emoji_manage_open(hwnd); return 1; }
        /* A tone is a preference, so choosing one re-renders the picker
         * and stays open — it is a change to what you are looking at, not
         * a selection. Saved immediately: it survives to the next window
         * and the next device through the settings bucket. */
        for (int i = 0; i < ocg_emoji_n_pick_tones(); i++)
            if (ocg_draw_in_rect(ocg_emoji_pick_tones()[i].r, (float)x, (float)y)) {
                ocg_ui_skin_tone_set(ocg_emoji_pick_tones()[i].tone);
                ocg_prefs_save();
                ocg_ui_invalidate();
                return 1;
            }
        for (int i = 0; i < ocg_emoji_n_pick_cells(); i++)
            if (ocg_draw_in_rect(ocg_emoji_pick_cells()[i].r, (float)x, (float)y)) {
                ocg_ui_picker_choose(hwnd, ocg_emoji_pick_cells()[i].emoji);
                return 1;
            }
        return 1;   /* inside the panel but not on a cell: stay open */
    }
    ocg_ui_picker_close(hwnd);
    return 1;
}

void ocg_dispatch_main_toast_action_perform(char *p2) {
    char *nl = strchr(p2, '\n');
    const char *reply = nl ? nl + 1 : "";
    if (nl) *nl = '\0';
    char verb[16] = "", extra[80] = "";
    unsigned long long ws = 0, cid = 0;
    { char *t = p2, *f[4] = { NULL, NULL, NULL, NULL }; int nf = 0;
      f[nf++] = t;
      for (char *q = t; *q && nf < 4; q++) if (*q == '|') { *q = '\0'; f[nf++] = q + 1; }
      if (nf >= 3) { snprintf(verb, sizeof verb, "%s", f[0]);
                     ws = strtoull(f[1], NULL, 10); cid = strtoull(f[2], NULL, 10);
                     if (nf >= 4) snprintf(extra, sizeof extra, "%s", f[3]); } }
    if (cid && ocg_ui_client()) {
        /* The workspace the notification came from, not the one on
         * screen: replying from a toast must not post into whichever
         * conversation happened to be open. */
        if ((int)ws != ocg_composer_ws_active() && (int)ws < ocg_workspaces_n_wss()) { ocg_workspaces_ws_save_active(); ocg_workspaces_ws_load((int)ws); }
        if (!strcmp(verb, "join") || !strcmp(verb, "decline")) {
            /* An invitation's buttons (REQ-302). */
            ocg_window *h = ocg_bars_main();
            if (!strcmp(verb, "join")) {
                ocg_field_show_and_focus(h);
                ocg_calls_call_join_here(h, cid);
            } else {
                oca_client_call_decline(ocg_ui_client(), ocg_calls_call_id_from(ocg_ui_model(), cid));
            }
        } else if (!strcmp(verb, "reply") && reply[0]) {
            ocg_composer_toast_reply_send((uint64_t)cid, reply);
        } else if (!strcmp(verb, "react") && extra[0]) {
            const oca_model *am = ocg_ui_model();
            const oca_channel *ac = am ? oca_model_channel((oca_model *)am, cid) : NULL;
            /* The newest message is what the notification was about. */
            if (ac && ac->n_msgs)
                oca_client_react(ocg_ui_client(), cid, ac->msgs[ac->n_msgs - 1].message_id,
                                extra, OCW_REACT_ADD);
        }
    }
}

void ocg_dispatch_main_toast_action_run(int action) {
    if (action == OCG_FBA_UNDO_DRAFT && g_undo_draft.valid && ocg_ui_client()) {
        oca_model *dm = (oca_model *)ocg_ui_model();
        if (!g_undo_draft.cid) {
            oca_client_set_draft_to(ocg_ui_client(), g_undo_draft.to, g_undo_draft.body);
            if (dm) oca_model_draft_local_to(dm, g_undo_draft.to, g_undo_draft.body);
        } else {
            oca_client_set_draft(ocg_ui_client(), g_undo_draft.cid, g_undo_draft.root, g_undo_draft.body);
            if (dm) oca_model_draft_local(dm, g_undo_draft.cid, g_undo_draft.root, g_undo_draft.body);
        }
        g_undo_draft.valid = 0;
        ocg_feedback_confirm("Draft restored.");
    } else if (action == OCG_FBA_UNDO_DELETE && ocg_messagemenu_undo_delete()->mid && ocg_ui_client()) {
        oca_client_restore_message(ocg_ui_client(), ocg_messagemenu_undo_delete()->cid, ocg_messagemenu_undo_delete()->mid);
        ocg_messagemenu_undo_delete()->cid = ocg_messagemenu_undo_delete()->mid = 0;
    } else if (action == OCG_FBA_SAY_HELLO && g_hello_user && ocg_ui_client()) {
        oca_client_open_dm(ocg_ui_client(), g_hello_user, 0);   /* the DM, opened as from a profile */
        g_hello_user = 0;
    } else if (action == OCG_FBA_DEVICE || action == OCG_FBA_DEVICE + 1) {
        ocg_calls_device_notice_act(ocg_bars_main(), action - OCG_FBA_DEVICE);   /* */
    } else if (action >= OCG_FBA_SUMMARY && action < OCG_FBA_SUMMARY + 8 && ocg_ui_client()) {
        /* A summary notice: View opens it; Try again asks for its span anew. */
        const oca_summary_notice n = g_sum_toasts[action - OCG_FBA_SUMMARY];
        if (!n.id) return;
        g_sum_toasts[action - OCG_FBA_SUMMARY].id = 0;
        if (n.status == OCW_SUM_OK) ocg_summary_open_notice(ocg_bars_main(), n.id, n.channel_id, n.scope);
        else {
            oca_client_summary_dismiss(ocg_ui_client(), n.id);
            ocg_summary_summarize_start(ocg_bars_main(), n.channel_id, n.scope, n.start_ms, n.end_ms);
        }
    }
}

/* A refusal of the keyring's, said once for each one the workspace's model
 * counts: its sign-in or trusted certificate was not kept, so the person will
 * be asked again at the next launch. Kept per model, so switching between
 * workspaces neither repeats one nor loses one. */
#define KEYRING_TOLD_MAX 16
static struct { const oca_model *m; uint32_t seen; } g_keyring_told[KEYRING_TOLD_MAX];


void ocg_dispatch_invitee_tick(const oca_model *m) {
    if (!m) return;
    if (m != g_hello_m) { g_hello_m = m; g_hello_seen = m->invitee_joined_seq; return; }   /* a workspace's old news is not new */
    if (m->invitee_joined_seq == g_hello_seen) return;
    g_hello_seen = m->invitee_joined_seq;
    g_hello_user = m->invitee_joined_user;
    const char *who = oca_model_user_name((oca_model *)m, g_hello_user);
    char t[160];
    snprintf(t, sizeof t, "%s joined. Say hello?", who && who[0] ? who : "Someone you invited");
    ocg_feedback_action(t, "Message", OCG_FBA_SAY_HELLO);
}

/* A send the workspace's content check refused (DLP.md): said at the composer,
 * and its text put back there to change and send again, when that composer is
 * the one shown and holds nothing new. Kept per model, as the toast above. */
static const oca_model *g_refused_m;
static uint32_t         g_refused_seen;

void ocg_dispatch_refused_tick(const oca_model *m) {
    if (!m) return;
    if (m != g_refused_m) { g_refused_m = m; g_refused_seen = m->refused_seq; return; }
    if (m->refused_seq == g_refused_seen) return;
    g_refused_seen = m->refused_seq;
    if (m->refused_text && m->refused_channel && m->refused_channel == ocg_ui_sel() && ocg_composer_ed_len() == 0)
        ocg_composer_ed_set_md(m->refused_text);
    ocg_composer_hint(m->last_error, 1);
}

void ocg_dispatch_keyring_tick(const oca_model *m) {
    if (!m) return;
    int at = -1, free_at = -1;
    for (int i = 0; i < KEYRING_TOLD_MAX; i++) {
        if (g_keyring_told[i].m == m) { at = i; break; }
        if (!g_keyring_told[i].m && free_at < 0) free_at = i;
    }
    if (at < 0) {
        if (!m->keyring_refused_seq || free_at < 0) return;
        at = free_at;
        g_keyring_told[at].m = m;
        g_keyring_told[at].seen = 0;
    }
    if (m->keyring_refused_seq == g_keyring_told[at].seen) return;
    g_keyring_told[at].seen = m->keyring_refused_seq;
    ocg_feedback_failed("Your sign-in could not be saved to this computer's keyring. "
                        "You will be asked to sign in again next time.");
}

void ocg_dispatch_main_picker_open(ocg_window *hwnd, uint64_t mid) {
    (void)hwnd;
    ocg_emoji_usage_load(ocg_ui_model());
    ocg_ui_pick_open_set(1); ocg_emoji_pick_mid_set(mid); ocg_emoji_pick_scroll_set(0);
    ocg_emoji_pick_target_set(mid ? OCG_PICK_REACT : OCG_PICK_COMPOSER);
    ocg_composer_ac_close();
    if (ocg_field_pick_edit()) {
        ocg_field_set(ocg_field_pick_edit(), "");
        ocg_field_show(ocg_field_pick_edit(), 1);
        ocg_field_focus_set(ocg_field_pick_edit());
    }
    ocg_ui_invalidate();
}

void ocg_dispatch_main_picker_close(ocg_window *hwnd) {
    int was = ocg_emoji_pick_target();
    ocg_ui_pick_open_set(0); ocg_emoji_pick_mid_set(0);
    ocg_emoji_pick_target_set(OCG_PICK_COMPOSER);
    ocg_emoji_pick_quick_slot_set(-1);
    if (ocg_field_pick_edit()) ocg_field_show(ocg_field_pick_edit(), 0);
    /* Focus goes back to whoever the picker was working for. Preferences has
     * no ocg_field of its own, so it gets the window: never the composer under
     * the card. */
    if (was == OCG_PICK_STATUS) { if (ocg_field_status_edit()) ocg_field_focus_set(ocg_field_status_edit()); }
    else if (was == OCG_PICK_QUICK) { ocg_field_focus_set(NULL); }
    else ocg_composer_ed_focus(hwnd);
    if (hwnd) ocg_ui_invalidate();
}

void ocg_dispatch_main_picker_choose(ocg_window *hwnd, const char *emoji) {
    if (!emoji || !ocg_ui_client()) { ocg_ui_picker_close(hwnd); return; }
    if (ocg_emoji_pick_target() == OCG_PICK_QUICK) {
        /* Only the catalogue can be a quick reaction (the set is stored as
         * shortcodes), which is why this picker offers no workspace emoji. */
        const char *nm = ocg_reactions_quick_name_for(emoji);
        if (nm) ocg_reactions_quick_slot_set(ocg_emoji_pick_quick_slot(), nm);
        ocg_ui_picker_close(hwnd);
        return;
    }
    if (ocg_emoji_pick_target() == OCG_PICK_STATUS) {
        snprintf(ocg_status_emoji(), OCG_STATUS_EMOJI_CAP, "%s", emoji);
        ocg_ui_picker_close(hwnd);
        return;
    }
    if (ocg_emoji_pick_mid()) {
        const oca_model *m = ocg_ui_model();
        const oca_channel *c = m ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
        const oca_msg *msg = ocg_ui_find_msg(c, ocg_emoji_pick_mid());
        uint64_t chan = ocg_ui_sel();
        if (!msg && m && m->thread_open)          /* the target may be a reply */
            for (size_t i = 0; i < m->n_thread_msgs; i++)
                if (m->thread_msgs[i].message_id == ocg_emoji_pick_mid()) {
                    msg = &m->thread_msgs[i]; chan = m->thread_channel; break;
                }
        int add = !(msg && ocg_reactions_reaction_is_mine(msg, emoji));
        oca_client_react(ocg_ui_client(), chan, ocg_emoji_pick_mid(), emoji, add ? 1 : 0);
        if (add) ocg_emoji_usage_note(emoji);            /* taking one back is no use */
    } else {
        ocg_wch w[16];
        if (ocg_ui_to_w(emoji, w, 16) > 0) {
            ocg_composer_ed_insert(w);
            ocg_emoji_usage_note(emoji);
        }
    }
    ocg_ui_picker_close(hwnd);
}

static int win_visible(const ocg_window *w) {
    if (!w || !w->sdl) return 0;
    if (ocg_notify_harness()) return g_hs_front;       /* the driver's, not the desktop's: the same on every run */
    SDL_WindowFlags fl = SDL_GetWindowFlags(w->sdl);
    return !(fl & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
}

int ocg_dispatch_win_front(const ocg_window *w) {
    if (ocg_notify_harness()) return w && w->sdl && g_hs_front;
    return win_visible(w) && (SDL_GetWindowFlags(w->sdl) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

/* This component's state, as the other components reach it. */
oca_summary_notice *ocg_dispatch_sum_toasts(void) { return g_sum_toasts; }
char *ocg_dispatch_pending_url(void) { return g_pending_url; }
#ifdef OC_HARNESS
void ocg_dispatch_harness_front_set(int on) { g_hs_front = on; }
#endif
uint64_t ocg_dispatch_dmenu_cid(void) { return g_dmenu_cid; }
void     ocg_dispatch_dmenu_cid_set(uint64_t cid) { g_dmenu_cid = cid; }
uint64_t ocg_dispatch_dmenu_root(void) { return g_dmenu_root; }
void     ocg_dispatch_dmenu_root_set(uint64_t root) { g_dmenu_root = root; }

/* A day `days` from today's, at `hour`:00 local time, in ms. */
static uint64_t local_day_at(int days, int hour) {
    time_t now = (time_t)(ocs_clock_wall_ms() / 1000);
    struct tm tv;
    if (!ocs_localtime_r(&now, &tv)) return 0;
    tv.tm_mday += days; tv.tm_hour = hour; tv.tm_min = 0; tv.tm_sec = 0; tv.tm_isdst = -1;
    time_t t = mktime(&tv);
    return t > 0 ? (uint64_t)t * 1000 : 0;
}

void ocg_dispatch_todo_dialog(ocg_window *hwnd, uint64_t id) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    const oca_task_view *t = NULL;
    for (size_t i = 0; id && i < m->n_tasks; i++) if (m->tasks[i].id == id) t = &m->tasks[i];
    if (id && !t) return;
    /* Due at 17:00 of the day; reminded at 9:00 of the due day (of tomorrow
     * with none), or in an hour. An edit offers to keep what it has. */
    ocg_text_field f[3] = {
        { OCG_FF_TEXT, "To-do", "", "" },
        { OCG_FF_CHOICE, "Due", t ? "As it is|None|Today|Tomorrow|Next Monday" : "None|Today|Tomorrow|Next Monday", "0" },
        { OCG_FF_CHOICE, "Remind me", t ? "As it is|None|At 9:00 on the due day|In an hour" : "None|At 9:00 on the due day|In an hour", "0" },
    };
    if (t) snprintf(f[0].value, sizeof f[0].value, "%s", t->text);
    if (!ocg_modal_form_dialog(hwnd, t ? "Edit to-do" : "New to-do", f, 3) || !f[0].value[0]) return;
    int dc = atoi(f[1].value) - (t ? 1 : 0), rc = atoi(f[2].value) - (t ? 1 : 0);
    uint64_t due = t ? t->due_at : 0, remind = t ? t->remind_at : 0;
    if (dc >= 0) {
        time_t now = (time_t)(ocs_clock_wall_ms() / 1000);
        struct tm tv;
        int to_monday = ocs_localtime_r(&now, &tv) ? (8 - tv.tm_wday) % 7 : 7;
        if (!to_monday) to_monday = 7;
        due = dc == 0 ? 0 : local_day_at(dc == 1 ? 0 : dc == 2 ? 1 : to_monday, 17);
    }
    if (rc >= 0) {
        if (rc == 0) remind = 0;
        else if (rc == 2) remind = ocs_clock_wall_ms() + 3600000ull;
        else if (due) remind = due - 8ull * 3600000ull;                /* 9:00 on the day it is due at 17:00 */
        else remind = local_day_at(1, 9);
    }
    oca_client_set_todo(ocg_ui_client(), t ? OCW_TODO_EDIT : OCW_TODO_ADD, id, f[0].value, due, remind);
}
void     ocg_dispatch_dmenu_did_set(uint64_t did) { g_dmenu_did = did; }

void ocg_dispatch_named_draft_delete(uint64_t cid, uint64_t did) {
    if (!ocg_ui_client() || !cid || !did) return;
    oca_client_set_named_draft(ocg_ui_client(), cid, did, "Draft", "");
    ocg_feedback_confirm("Named draft deleted.");
}
