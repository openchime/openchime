/* Notifications: the operating system's, their sounds, the taskbar badge and
 * flash, and start at login. */

#include "ocg/notify.h"
#include "ocg/emoji.h"
#include "ocg/menu.h"
#include "ocg/prefs.h"
#include "ocg/toasts.h"
#include "ocg/ui.h"
#include "ocg/workspaces.h"

/* The OS notification is told the same choice by meaning (OCP_OSN_SOUND_*, in
 * this order) and names it the platform's way; only our own window plays one,
 * by alias. */
typedef struct { const char *label, *alias; } sndv;

#define OSN_SOUND_GAP_MS 5000

static void own_toast_show(const char *title, const char *body,
                           uint64_t ws_slot, uint64_t channel_id);

#ifdef OC_HARNESS
static int       g_harness;
#endif

static uint64_t g_last_notify_ws;

static uint64_t g_last_notify_cid;

/* ---- notification sounds (REQ-138) ---------------------------------------
 * The client was silent. A notification you have to be looking at the screen to
 * receive is half a notification, and the audible half is the one that works
 * when the window is behind something.
 *
 * PER EVENT, not one sound for everything, because REQ-138 argues the point
 * directly: a cue is only useful if it distinguishes, and one sound for
 * everything trains you to ignore it. An empty path means "the system default
 * for this event", which on the OS backend means letting Windows play the
 * toast's own sound rather than layering a second one over it. */
/* THE SYSTEM'S OWN SOUNDS, named rather than shipped. Windows already has a set
 * of notification sounds, the user has already chosen how they should behave,
 * and both surfaces can ask for one BY NAME -- the toast XML through
 * `ms-winsoundevent:`, PlaySound through SND_ALIAS. So there is nothing to
 * bundle, nothing to install, and a person who has quietened or changed their
 * notification sound is followed rather than talked over.
 *
 * The alternative was shipping .wav files, which would have meant carrying
 * audio in the installer to reproduce, worse, a sound the machine already had.
 *
 * Per event, because REQ-138 argues the point directly: a cue is only useful if
 * it distinguishes, and one sound for everything trains you to ignore it. The
 * names are Windows' own event names, so "a message" and "a mention" differ the
 * way the OS already differentiates them. */
static const sndv g_sndv[OCG_SNDV_COUNT] = {
    /* label        PlaySound SND_ALIAS */
    { "Default",   "Notification.Default"  },
    { "Message",   "Notification.IM"       },
    { "Mail",      "Notification.Mail"     },
    { "Reminder",  "Notification.Reminder" },
    { "Silent",    NULL                    },
};

static int  g_snd_choice[OCG_OCSND_COUNT] = { OCG_SNDV_IM, OCG_SNDV_REMINDER, OCG_SNDV_MAIL, OCG_SNDV_DEFAULT };

static int  g_badge_shown = -1;     /* overlay count last applied; -1 = never */

void ocg_notify_tray_menu_open(void) {
    ocg_menu_n_mi_set(0);
    OCG_MI_ITEM(1000, "Open OpenChime");
    OCG_MI_SEP();
    OCG_MI_ITEM(71, "Notifications");
    OCG_MI_SEP();
    OCG_MI_ITEM_D(1001, "Quit OpenChime");
    ocg_ui_menu_set(OCG_MENU_WS); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_x_set(OCG_RAIL_W + 8); ocg_menu_y_set(OCG_EMOJI_HEADER_H - 6); ocg_menu_w_set(268);
}

int ocg_notify_sound_choice_for(int is_priority, int is_dm) {
    if (ocg_prefs_snd_muted()) return OCG_SNDV_SILENT;
    int which = is_priority ? OCG_OCSND_PRIORITY : is_dm ? OCG_OCSND_DM : OCG_OCSND_MESSAGE;
    return g_snd_choice[which];
}

/* Play one ourselves. Only the client's OWN notification window needs this: the
 * OS toast is told which sound to use and Windows plays it, which is both one
 * fewer thing to get wrong and the only way the sound obeys Focus Assist. */
static void sound_play(int v) {
    if (v < 0 || v >= OCG_SNDV_COUNT || !g_sndv[v].alias) return;
    /* A registered system event by name, so a user who has silenced
     * notification sounds is silenced here too (the platform plays it). */
    ocg_plat_sound(g_sndv[v].alias);
}

int ocg_notify_plain(const char *title, const char *body) {
    ocp_osn n = { title, body, NULL, NULL, NULL, NULL, OCP_OSN_SOUND_SILENT, NULL, NULL, NULL, 0 };
    return ocp_osn_show(&n) != OCP_OSN_NOT_SHOWN;
}

static int osn_track_slot(uint64_t ws, uint64_t cid) {
    int free_i = -1, oldest = 0;
    for (int i = 0; i < OCG_OSN_TRACK; i++) {
        if (ocg_workspaces_osn_track()[i].cid == cid && ocg_workspaces_osn_track()[i].ws == ws && cid) return i;
        if (!ocg_workspaces_osn_track()[i].cid && free_i < 0) free_i = i;
        if (ocg_workspaces_osn_track()[i].sound_at < ocg_workspaces_osn_track()[oldest].sound_at) oldest = i;
    }
    int i = free_i >= 0 ? free_i : oldest;
    memset(&ocg_workspaces_osn_track()[i], 0, sizeof ocg_workspaces_osn_track()[i]);
    ocg_workspaces_osn_track()[i].ws = ws; ocg_workspaces_osn_track()[i].cid = cid;
    return i;
}

void ocg_notify_deliver(const char *title, const char *body, const char *source,
                           uint64_t ws_slot, uint64_t channel_id, int snd) {
    /* `snd` is an SNDV_* index: WHICH system sound this event asks for. Who
     * plays it depends on the backend and is decided below -- Windows for the
     * toast, us for our own window -- so exactly one of them ever does, and the
     * two cannot disagree about which sound it was. */
    if (snd < 0 || snd >= OCG_SNDV_COUNT) snd = OCG_SNDV_DEFAULT;
    g_last_notify_ws = ws_slot; g_last_notify_cid = channel_id;
    if (ocg_prefs_pref_deliver() == OCG_DELIVER_NONE) return;
    int tk = channel_id ? osn_track_slot(ws_slot, channel_id) : -1;
    if (tk >= 0 && snd != OCG_SNDV_SILENT) {
        uint64_t now = ocg_ui_now_ms();
        if (ocg_workspaces_osn_track()[tk].sound_at && now - ocg_workspaces_osn_track()[tk].sound_at < OSN_SOUND_GAP_MS) snd = OCG_SNDV_SILENT;
        else ocg_workspaces_osn_track()[tk].sound_at = now;
    }


    if (ocg_prefs_pref_deliver() == OCG_DELIVER_OS) {
        /* Key and group are per conversation, so a second message REPLACES the
         * first rather than stacking three deep for one busy channel, and the
         * conversation's can be withdrawn once it is read. */
        char tag[64], grp[64], arg[96];
        snprintf(tag, sizeof tag, "c%llu", (unsigned long long)channel_id);
        snprintf(grp, sizeof grp, "w%llu", (unsigned long long)ws_slot);
        /* A REAL openchime:// URL, because the app already speaks them: a click
         * opens it, the scheme points at this exe, and the running instance
         * follows it. The conversation, not a line in it: a notification is
         * about the former. */
        snprintf(arg, sizeof arg, "openchime://%s/c/%llu",
                 ocg_ui_host()[0] ? ocg_ui_host() : "workspace", (unsigned long long)channel_id);
        /* Actionable when it names a real conversation: a reply box and the
         * quick reactions, so the two things you most often want to do about a
         * message can be done without opening the app at all.
         *
         * SEND, THEN THE QUICK REACTIONS -- the same ones the message menu
         * offers, so the notification and the app cannot disagree about what
         * your quick reactions are. Windows allows five buttons on a toast,
         * Send takes one, and three reactions fit the row without crowding. */
        #define TOAST_REACTS 3
        static char rargs[TOAST_REACTS][160];
        char send_arg[160];
        const char *labels[1 + TOAST_REACTS];
        const char *args[1 + TOAST_REACTS];
        int nb = 0;
        if (channel_id) {
            snprintf(send_arg, sizeof send_arg, "reply|%llu|%llu|",
                     (unsigned long long)ws_slot, (unsigned long long)channel_id);
            labels[0] = "Send"; args[0] = send_arg;
            nb = 1;
            for (int q = 0; q < ocg_menu_n_quick() && nb < 1 + TOAST_REACTS; q++) {
                /* Never a NULL: ocg_reactions_quick_rebuild leaves an entry empty when a
                 * configured name is not in the catalogue, and a name that does
                 * not resolve would render as literal text in the chip the
                 * reaction creates. */
                if (!ocg_menu_react_emo()[q]) continue;
                snprintf(rargs[nb - 1], sizeof rargs[0], "react|%llu|%llu|%s",
                         (unsigned long long)ws_slot, (unsigned long long)channel_id,
                         ocg_menu_react_emo()[q]);
                labels[nb] = ocg_menu_react_emo()[q];
                args[nb]   = rargs[nb - 1];
                nb++;
            }
            /* A thumb, spelled out, when the catalogue gave us nothing at all. */
            if (nb == 1) {
                snprintf(rargs[0], sizeof rargs[0], "react|%llu|%llu|\xF0\x9F\x91\x8D",
                         (unsigned long long)ws_slot, (unsigned long long)channel_id);
                labels[1] = "\xF0\x9F\x91\x8D"; args[1] = rargs[0]; nb = 2;
            }
        }
        /* The OS plays the sound it is told to, so it obeys Focus Assist; a
         * surface that cannot play one says so and we play it. */
        ocp_osn n = { title, body, source, tag, grp, arg, snd, nb ? "Reply" : NULL, labels, args, nb };
        int r = ocp_osn_show(&n);
        if (r == OCP_OSN_SHOWN) {
            if (tk >= 0) ocg_workspaces_osn_track()[tk].raised = 1;   /* to withdraw once it is read */
            return;
        }
        if (r == OCP_OSN_SHOWN_SILENT) { sound_play(snd); return; }
    }
    own_toast_show(title, body, ws_slot, channel_id);
    sound_play(snd);                       /* our window, our sound */
}

void ocg_notify_taskbar_badge_apply(ocg_window *hwnd, int count) {
    /* A failed apply is retried, but not at tick rate: the caller re-enters
     * every ~30ms while the count disagrees with what was applied. */
    static uint64_t backoff;
    if (backoff && ocg_ui_now_ms() < backoff) return;
    backoff = 0;
    if (ocg_plat_badge(hwnd->sdl, count, OCG_COL_NOTICE)) g_badge_shown = count;
    else backoff = ocg_ui_now_ms() + 1000;
}

void ocg_notify_taskbar_flash(ocg_window *hwnd) {
    if (ocg_prefs_pref_flash() == OCG_FLASH_NEVER) return;
    /* "When idle": no input for 30 seconds, as the desktop answers it (the
     * harness's desktop included, which used to be skipped, so the rule went
     * unasked there). */
    if (ocg_prefs_pref_flash() == OCG_FLASH_IDLE && ocg_plat_idle_ms() < 30000) return;
    ocg_plat_flash(hwnd->sdl);
}

/* Push one. Newest at the bottom, oldest falls off the top, and a second
 * message in the SAME conversation replaces rather than stacks -- the same rule
 * the OS backend gets from tag/group, so the two backends behave alike. */
static void own_toast_show(const char *title, const char *body,
                           uint64_t ws_slot, uint64_t channel_id) {
    if (!ocg_toasts_nt_create()) return;
    for (int i = 0; i < ocg_toasts_n_nt(); i++)
        if (ocg_toasts_nt()[i].channel_id == channel_id && ocg_toasts_nt()[i].ws_slot == ws_slot) {
            snprintf(ocg_toasts_nt()[i].title, sizeof ocg_toasts_nt()[i].title, "%s", title ? title : "");
            snprintf(ocg_toasts_nt()[i].body,  sizeof ocg_toasts_nt()[i].body,  "%s", body ? body : "");
            ocg_toasts_nt()[i].born = ocg_ui_now_ms();
            ocg_toasts_nt_layout(); ocg_toasts_nt_paint();
            ocg_toasts_nt_report();
            return;
        }
    if (ocg_toasts_n_nt() == OCG_NTOAST_MAX) {
        for (int k = 0; k < OCG_NTOAST_MAX - 1; k++) ocg_toasts_nt()[k] = ocg_toasts_nt()[k + 1];
        ocg_toasts_n_nt_set(ocg_toasts_n_nt() - 1);
    }
    snprintf(ocg_toasts_nt()[ocg_toasts_n_nt()].title, sizeof ocg_toasts_nt()[ocg_toasts_n_nt()].title, "%s", title ? title : "");
    snprintf(ocg_toasts_nt()[ocg_toasts_n_nt()].body,  sizeof ocg_toasts_nt()[ocg_toasts_n_nt()].body,  "%s", body ? body : "");
    ocg_toasts_nt()[ocg_toasts_n_nt()].ws_slot = ws_slot;
    ocg_toasts_nt()[ocg_toasts_n_nt()].channel_id = channel_id;
    ocg_toasts_nt()[ocg_toasts_n_nt()].born = ocg_ui_now_ms();
    ocg_toasts_n_nt_set(ocg_toasts_n_nt() + 1);
    ocg_toasts_nt_layout();
    SDL_ShowWindow(ocg_toasts_nt_win()->sdl);
    ocg_toasts_nt_paint();
    ocg_toasts_nt_report();
}

/* This component's state, as the other components reach it. */
#ifdef OC_HARNESS
int  ocg_notify_harness(void) { return g_harness; }
void ocg_notify_harness_set(int on) { g_harness = on; }
#endif
uint64_t ocg_notify_last_notify_ws(void) { return g_last_notify_ws; }
void     ocg_notify_last_notify_ws_set(uint64_t ws) { g_last_notify_ws = ws; }
uint64_t ocg_notify_last_notify_cid(void) { return g_last_notify_cid; }
void     ocg_notify_last_notify_cid_set(uint64_t cid) { g_last_notify_cid = cid; }
int *ocg_notify_snd_choice(void) { return g_snd_choice; }
int  ocg_notify_badge_shown(void) { return g_badge_shown; }
void ocg_notify_badge_shown_set(int n) { g_badge_shown = n; }
