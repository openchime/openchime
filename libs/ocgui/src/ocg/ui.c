/* The graphical client's shared state and the hooks main.c sets: the window,
 * the client and its model, the selection and the view, the scale, the
 * preferences' values, the clock, invalidation, and the dispatchers features
 * reach through ocg_ui_command and the trampolines (CLIENT.md, "Components"). */

#include "ocg/ui.h"
#include "oca/permalink.h"

#define OCG_APP_H

#define STBI_WRITE_NO_STDIO

#define APP_PATH_MAX 1024

/* The narrowest the conversation column may become before the members pane gives
 * way. Below this the transcript is unreadable and the composer has less width
 * than its own buttons — at 732 DIP (a 1098px window at 150% DPI, which is simply
 * the default window on a scaled display) the rail, sidebar and a fixed 300px
 * members pane left the composer with NEGATIVE width, so `ocg_composer_ed_box().right` fell
 * below `.left` and the message box silently disappeared. A responsive pane
 * yields; it does not push the primary content off the window. */
#define MAIN_MIN_W  OCG_UIS(380.0f)

/* Which backend actually carried the last notification -- not which one was
 * asked for. The chain below falls back, so these differ on a machine without
 * identity, and a test that cannot tell them apart is not testing the chain. */
enum { DELIVERED_NONE = 0, DELIVERED_WINRT, DELIVERED_BALLOON, DELIVERED_OWN };

/* What a second process, or the toast activator, hands to the running client. */
#define COPYDATA_URL    0x4F43  /* a UTF-8 openchime:// URL */

#define COPYDATA_ACTION 0x4F44  /* a toast button: "arg\nreply" */

typedef char sndv_matches_osn[((int)OCG_SNDV_DEFAULT == (int)OCP_OSN_SOUND_DEFAULT && (int)OCG_SNDV_IM == (int)OCP_OSN_SOUND_IM &&
                               (int)OCG_SNDV_MAIL == (int)OCP_OSN_SOUND_MAIL &&
                               (int)OCG_SNDV_REMINDER == (int)OCP_OSN_SOUND_REMINDER &&
                               (int)OCG_SNDV_SILENT == (int)OCP_OSN_SOUND_SILENT &&
                               (int)OCG_SNDV_COUNT == (int)OCP_OSN_SOUND_COUNT) ? 1 : -1];

/* The rail as this person arranges it (oca_rail_opts): its own key in the GUI's
 * synced bucket, beside `sidebar` and `prefs`, so it follows the account to
 * another desktop or web client. Read whenever the stored value changes
 * (ocg_ui_rail_opts_load), written only once the account's settings have arrived. */
#define RAIL_SETTING_KEY "rail"

/* The draft mirror declared far above must hold everything this ocg_field can, or a
 * long draft would be compared against a truncated copy and rewritten forever. */
typedef char draft_mirror_fits_the_field[(OCG_DRAFT_TEXT_MAX == OCG_ED_MAX + 1) ? 1 : -1];

static int g_dirty;

static float g_scene_dy;

static float g_scene_inset;    /* FRAME_INSET while the frame is drawn, else 0 */

static unsigned g_dpi = 96;    /* 96 x the window's display scale (SDL), as DIPs need it */

static float g_text_scale = 1.0f;

static float g_shell_scale = 1.0f;

static int        g_form_open;                       /* a form is on the frame */

static int g_skin_tone = OCA_SKIN_DEFAULT;

static oca_client *g_client;

static char       g_host[OCG_UI_HOST_CAP];

static uint64_t g_sel;              /* selected channel id (0 = none) */

static uint64_t g_backfilled[OCG_UI_BACKFILLED_MAX];  /* channels we've already asked history for */

static int      g_n_backfilled;

static int g_prefs_open;

static uint64_t g_profile_uid;

static int g_pref_time24    = 1;   /* 24-hour timestamps */

static int   g_menu;                     /* which menu is open (OCG_MENU_NONE = none) */

static int    g_wsu_open;
static int    g_chprops_open;      /* Channel properties (chprops.h) */

static int   g_pref_motion = OCG_MOTION_SYSTEM;

static int   g_sys_motion = -1;        /* ocg_plat_reduce_motion(): 1, 0, -1 unknown */

static int   g_pref_contrast = OCG_HC_SYSTEM;

static int   g_sys_contrast = -1;        /* ocg_plat_high_contrast(): 1, 0, -1 unknown */

static ocg_hooks g_main_hooks;

static oca_client      *g_call_client;       /* the client whose call the engine serves */

static uint64_t        g_call_view_ch;      /* ...and beside it its chat (CALLS.md §1) */

static int      g_pj_open;           /* the screen is up */

static int             g_cpick_open;        /* the picker is up in the call view */

static int             g_call_chat_hidden;  /* the call view's conversation panel is folded away */

static int   g_sch_y;     /* the chosen day */

static int   g_sch_m;

static int   g_sch_d;

static int      g_rp_mode;

static int g_event_mods = -1;

static int g_filelist_from_view;

static oca_rail_opts g_rail;

static char         g_rail_seen[OCW_SETTING_VALUE_MAX] = "\x01";   /* nothing read yet */

static uint64_t g_lightbox;

static int g_vm;

static int g_vm_away;

/* Whether this machine has a camera, asked once: enumerating capture devices is
 * not something to do per frame. */
static int g_have_camera = -1;

static int        g_sv_open;

static int   g_src_open;


static int      g_sessions_open;   /* REQ-182 */

static int      g_confirm_open;

static int   g_pal_open;

static int g_wsmgr_open;

static int g_notify_open;

static int g_keys_open;

static int g_about_open;

static int   g_status_open;

static int   g_sch_open;              /* the send-later date and time card */

static int   g_sch_insert;            /* ...opened by Insert a time: any moment, and
                                       * Insert puts its token in the message */

static int   g_sr_open;               /* a summary's custom date range (REQ-310) */

static int   g_jc_open;               /* Jump to date's calendar: one day to open at */

static int   g_pc_open;              /* the poll composer, new or editing (REQ-225) */

static int   g_te_open;               /* the table editor, a new table or a card's (MARKDOWN.md §6) */

static int         g_tp_open;

static int      g_show_members = 1;     /* members pane visible */

static int g_tab;                       /* the selected channel tab */

static int      g_pick_open;

static int g_view = OCG_VIEW_HOME;          /* current primary view (rail selection) */

static int g_more_open;

int ocg_ui_transcript_shell(void) {
    return g_view == OCG_VIEW_HOME || g_view == OCG_VIEW_DMS || g_view == OCG_VIEW_ACTIVITY;
}

int ocg_ui_dm_index_view(void) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = (m && g_sel) ? oca_model_channel((oca_model *)m, g_sel) : NULL;
    return g_view == OCG_VIEW_DMS && !(c && c->kind == OCW_CHANNEL_KIND_DM);
}

uint64_t ocg_ui_now_ms(void) { return ocs_clock_mono_ms(); }

time_t   ocg_ui_app_time(void) { return ocs_clock_wall_s(); }


void ocg_ui_invalidate(void) { g_dirty = 1; }

int ocg_ui_to_w(const char *s, ocg_wch *out, int cap) {
    int n = 0;
    if (cap <= 0) return 0;
    if (!s) { out[0] = 0; return 0; }
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n < cap - 1) {
        uint32_t cp; int len;
        if      (*p < 0x80)              { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0)    { cp = *p & 0x1F; len = 2; }
        else if ((*p & 0xF0) == 0xE0)    { cp = *p & 0x0F; len = 3; }
        else if ((*p & 0xF8) == 0xF0)    { cp = *p & 0x07; len = 4; }
        else { p++; continue; }
        int ok = 1;
        for (int i = 1; i < len; i++) {
            if ((p[i] & 0xC0) != 0x80) { ok = 0; break; }
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        if (!ok) { p++; continue; }
        p += len;
        if (cp >= 0x10000) {
            if (n + 2 > cap - 1) break;
            cp -= 0x10000;
            out[n++] = (ocg_wch)(0xD800 + (cp >> 10));
            out[n++] = (ocg_wch)(0xDC00 + (cp & 0x3FF));
        } else out[n++] = (ocg_wch)cp;
    }
    out[n] = 0;
    return n;
}

int ocg_ui_to_u8n(const ocg_wch *w, int wn, char *out, size_t cap) {
    size_t o = 0;
    if (!cap) return 0;
    for (int i = 0; i < wn && w[i]; i++) {
        uint32_t cp = w[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < wn && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (w[i + 1] - 0xDC00); i++;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) continue;
        int len = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (o + (size_t)len >= cap) break;
        if      (len == 1) out[o++] = (char)cp;
        else if (len == 2) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
        else if (len == 3) { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
        else { out[o++] = (char)(0xF0 | (cp >> 18)); out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
    }
    out[o] = 0;
    return (int)o;
}

int ocg_ui_to_u8(const ocg_wch *w, char *out, size_t cap) { return ocg_ui_to_u8n(w, 0x7FFFFFFF, out, cap); }

int ocg_ui_wlen(const ocg_wch *w) { int n = 0; if (w) while (w[n]) n++; return n; }

int ocg_ui_wcmp(const ocg_wch *a, const ocg_wch *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)*a - (int)*b;
}

void ocg_ui_wcpyn(ocg_wch *d, const ocg_wch *s, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (s[i] && i < cap - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}

void ocg_ui_client_rect(ocg_window *w, ocg_irect *rc) {
    int pw = 0, ph = 0;
    if (w && w->sdl) SDL_GetWindowSizeInPixels(w->sdl, &pw, &ph);
    rc->left = rc->top = 0; rc->right = pw; rc->bottom = ph;
    int bar = (int)(g_scene_dy * (float)g_dpi / 96.0f + 0.5f);
    if (bar > 0 && bar < ph) rc->bottom = ph - bar;
    /* The frame's margin, right and bottom: the scene's origin is unmoved. */
    int in = (int)(g_scene_inset * (float)g_dpi / 96.0f + 0.5f);
    if (in > 0 && rc->right - in > 0 && rc->bottom - in > 0) { rc->right -= in; rc->bottom -= in; }
}

int ocg_ui_to_w_count(const char *s, int bytes) {
    int n = 0;
    for (int i = 0; i < bytes && s[i]; ) {
        unsigned char c = (unsigned char)s[i];
        int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        n += len == 4 ? 2 : 1;
        i += len;
    }
    return n;
}

void ocg_ui_shell_scale_update(float client_w_dip, float client_h_dip) {
    float s = g_text_scale;
    /* Width: the rail and sidebar together may not take more than half the
     * window, or the conversation has nowhere to live. */
    float cap_w = (client_w_dip * 0.5f) / (70.0f + 250.0f);
    /* Height: the rail's four irreducible items — one destination, More, New and
     * You — must fit between the workspace button and the bottom. Without this
     * they overlapped each other at large scale, which the fit check caught as
     * rail.home+rail.new.
     *
     * This was `68 * 4.6`, and the 4.6 was a guess. ocg_sidebar_draw_rail's real requirement
     * is the workspace block (64) plus FOUR rail rows plus the 6px the bottom
     * cluster is inset by — a factor of 4.94, not 4.6 — so the cap allowed a
     * scale the rail cannot lay out, and More was drawn on top of New
     * (rail.more+rail.new). Spelled as the arithmetic it is, so it
     * moves when OCG_RAIL_IH does. */
    float cap_h = (client_h_dip - 6.0f) / (64.0f + 4.0f * 68.0f);
    float cap = cap_w < cap_h ? cap_w : cap_h;
    if (cap < 1.0f) cap = 1.0f;   /* never below the design size */
    g_shell_scale = s > cap ? cap : s;
}

int ocg_ui_sel_opt(const char *hint, int idx, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (!hint) return 0;
    int k = 0;
    for (const char *p = hint; ; ) {
        const char *e = p;
        while (*e && *e != '|') e++;
        if (k == idx) {
            size_t n = (size_t)(e - p);
            if (n > cap - 1) n = cap - 1;
            if (out && cap) { memcpy(out, p, n); out[n] = '\0'; }
            return 1;
        }
        if (!*e) return 0;
        p = e + 1; k++;
    }
}

const char *ocg_ui_voice_id_at(const oca_model *m, int idx) {
    if (!m || idx <= 0 || idx > (int)oca_model_tts_voice_count(m)) return "";
    return oca_model_tts_voice(m, (uint8_t)(idx - 1))->id;
}

int ocg_ui_sel_count(const char *hint) {
    if (!hint || !hint[0]) return 0;
    int n = 1;
    for (const char *p = hint; *p; p++) if (*p == '|') n++;
    return n;
}

const char *ocg_ui_toned(const oca_emoji *e, char *buf, size_t cap) {
    if (oca_emoji_with_tone(e, (uint8_t)g_skin_tone, buf, cap) > 0) return buf;
    return e ? e->emoji : "";
}

void ocg_ui_motion_sys_read(void) { g_sys_motion = ocg_plat_reduce_motion(); }

static int  motion_sys(void) { return g_sys_motion; }

int  ocg_ui_motion_reduced(void) { return ocg_motion_reduced(g_pref_motion, motion_sys()); }

static int  contrast_sys(void) { return g_sys_contrast; }

int  ocg_ui_contrast_on(void) { return ocg_high_contrast_on(g_pref_contrast, contrast_sys()); }

const oca_model *ocg_ui_model(void) { return g_client ? oca_client_model(g_client) : NULL; }

uint8_t ocg_ui_self_role(const oca_model *m) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id) return m->users[i].role;
    return OCW_ROLE_MEMBER;
}

int ocg_ui_groups_may_create(const oca_model *m) {
    if (!m) return 0;
    if (ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) return 1;
    char v[8] = "";
    return oca_model_workspace_setting(m, "members_create_groups", v, sizeof v) && !strcmp(v, "on");
}

int ocg_ui_group_may_manage(const oca_model *m, uint64_t created_by) {
    if (!m) return 0;
    if (ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) return 1;
    return created_by && created_by == m->user_id && ocg_ui_groups_may_create(m);
}

const char *ocg_ui_role_label(uint8_t role) {
    return role == OCW_ROLE_OWNER ? "owner" : role == OCW_ROLE_ADMIN ? "admin" : "";
}

int ocg_ui_already_backfilled(uint64_t cid) {
    for (int i = 0; i < g_n_backfilled; i++) if (g_backfilled[i] == cid) return 1;
    return 0;
}

int ocg_ui_any_overlay(const oca_model *m) {
    return
           (m && (m->thread_open || m->search_open ||
                  m->pinlist_open || m->weblist_open || m->storage_open ||
                  m->audit_open));
}

int ocg_ui_pointer_blocked(void) {
    return g_menu != OCG_MENU_NONE || g_pick_open || g_pal_open || g_more_open ||
           g_tp_open || g_lightbox || OCG_VM_UP() || ocg_ui_modal_open() || g_view == OCG_VIEW_SIGNIN;
}

int ocg_ui_dnd_now(const oca_model *m) { return ocg_ui_dnd_active(m); }

void ocg_ui_channel_label(const oca_model *m, const oca_channel *c, char *out, size_t cap) {
    if (c->kind == OCW_CHANNEL_KIND_DM && c->n_peers > 2) {
        /* A group DM (REQ-056). The people, from the core's one renderer, so the
         * header and the sidebar cannot disagree about who is in it. */
        char names[192];
        oca_model_dm_title(m, c, names, sizeof names);
        snprintf(out, cap, "\xF0\x9F\x91\xA5 %s", names);   /* busts */
    } else if (c->kind == OCW_CHANNEL_KIND_DM) {
        const char *pn = oca_model_user_name(m, c->peer_id);
        snprintf(out, cap, "@ %s", (pn && pn[0]) ? pn : "dm");
    } else if (c->kind == OCW_CHANNEL_KIND_SEARCH) {
        snprintf(out, cap, "\xF0\x9F\x94\x8D %s", c->name ? c->name : "search");   /* a magnifier: what a search finds */
    } else {
        snprintf(out, cap, "%s %s", c->is_public ? "#" : "\xF0\x9F\x94\x92", /* # or lock */
                 c->name ? c->name : "channel");
    }
}

void ocg_ui_ensure_selection(const oca_model *m) {
    if (g_sel) {
        if (oca_model_channel((oca_model *)m, g_sel)) return;   /* still valid */
        g_sel = 0;
    }
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].name && m->channels[i].name[0]) {
            ocg_ui_select_channel(m->channels[i].channel_id);
            return;
        }
}

void ocg_ui_command(ocg_window *w, int cmd) { if (g_main_hooks.dispatch) g_main_hooks.dispatch(w, cmd); }

void ocg_ui_command_kind(ocg_window *w, int kind, int cmd) { if (g_main_hooks.run_kind) g_main_hooks.run_kind(w, kind, cmd); }

void ocg_ui_pump_once(void) { if (g_main_hooks.pump) g_main_hooks.pump(); }

void ocg_ui_confirmed(ocg_window *w) { if (g_main_hooks.confirmed) g_main_hooks.confirmed(w); }

void ocg_ui_modal_enter(ocg_window *hwnd, int *flag) { if (g_main_hooks.modal_enter) g_main_hooks.modal_enter(hwnd, flag); }

void ocg_ui_modal_finish(int save) { if (g_main_hooks.modal_finish) g_main_hooks.modal_finish(save); }

void ocg_ui_close_overlays(void) { if (g_main_hooks.close_overlays) g_main_hooks.close_overlays(); }

void ocg_ui_select_channel(uint64_t cid) { if (g_main_hooks.select_channel) g_main_hooks.select_channel(cid); }

void ocg_ui_scene_scale_apply(void) { if (g_main_hooks.scene_scale_apply) g_main_hooks.scene_scale_apply(); }

void ocg_ui_contrast_sys_read(void) { if (g_main_hooks.contrast_sys_read) g_main_hooks.contrast_sys_read(); }

void ocg_ui_picker_open(ocg_window *hwnd, uint64_t mid) { if (g_main_hooks.picker_open) g_main_hooks.picker_open(hwnd, mid); }

void ocg_ui_picker_close(ocg_window *hwnd) { if (g_main_hooks.picker_close) g_main_hooks.picker_close(hwnd); }

void ocg_ui_picker_choose(ocg_window *hwnd, const char *emoji) { if (g_main_hooks.picker_choose) g_main_hooks.picker_choose(hwnd, emoji); }

int ocg_ui_picker_click(ocg_window *hwnd, int x, int y) { return g_main_hooks.picker_click ? g_main_hooks.picker_click(hwnd, x, y) : 0; }

void ocg_ui_paint_now(void) { if (g_main_hooks.paint_now) g_main_hooks.paint_now(); }

void ocg_ui_layout_natives(ocg_window *hwnd) { if (g_main_hooks.layout_natives) g_main_hooks.layout_natives(hwnd); }

void ocg_ui_app_quit(ocg_window *hwnd) { if (g_main_hooks.app_quit) g_main_hooks.app_quit(hwnd); }

int ocg_ui_main_is_conversation(void) { return g_main_hooks.main_is_conversation ? g_main_hooks.main_is_conversation() : 0; }

void ocg_ui_pdm_start(uint64_t uid, const char *text) { if (g_main_hooks.pdm_start) g_main_hooks.pdm_start(uid, text); }

void ocg_ui_call_forget(oca_client *c) { if (g_main_hooks.call_forget) g_main_hooks.call_forget(c); }

void ocg_ui_palette_close(ocg_window *hwnd) { if (g_main_hooks.palette_close) g_main_hooks.palette_close(hwnd); }

void ocg_ui_open_conversation_at(ocg_window *hwnd, uint64_t chan, uint64_t mid) { if (g_main_hooks.open_conversation_at) g_main_hooks.open_conversation_at(hwnd, chan, mid); }

void ocg_ui_switch_workspace(ocg_window *hwnd, const char *ws, const char *cred) { if (g_main_hooks.switch_workspace) g_main_hooks.switch_workspace(hwnd, ws, cred); }

int ocg_ui_permalink_follow(ocg_window *hwnd, const char *text) { return g_main_hooks.permalink_follow ? g_main_hooks.permalink_follow(hwnd, text) : 0; }

void ocg_ui_layout_signin(ocg_window *hwnd) { if (g_main_hooks.layout_signin) g_main_hooks.layout_signin(hwnd); }

void ocg_ui_toast_action_perform(char *p2) { if (g_main_hooks.toast_action_perform) g_main_hooks.toast_action_perform(p2); }

void ocg_ui_toast_action_run(int action) { if (g_main_hooks.toast_action_run) g_main_hooks.toast_action_run(action); }

void ocg_ui_layout_find(ocg_window *hwnd) { if (g_main_hooks.layout_find) g_main_hooks.layout_find(hwnd); }

void ocg_ui_rel_day(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000), now = ocg_ui_app_time();
    struct tm tv, nv;
    if (!ocs_localtime_r(&t, &tv) || !ocs_localtime_r(&now, &nv)) { if (cap) out[0] = '\0'; return; }
    int dt = tv.tm_yday, dn = nv.tm_yday;
    if (tv.tm_year == nv.tm_year && dt == dn)      snprintf(out, cap, "Today");
    else if (tv.tm_year == nv.tm_year && dt == dn - 1) snprintf(out, cap, "Yesterday");
    else strftime(out, cap, "%d %B %Y", &tv);
}

void ocg_ui_rel_time(uint64_t ms, char *out, size_t cap) {
    out[0] = '\0';
    if (!ms) return;
    time_t t = (time_t)(ms / 1000), now = ocg_ui_app_time();
    double d = difftime(now, t);
    if (d < 60)         snprintf(out, cap, "now");
    else if (d < 3600)  snprintf(out, cap, "%d min", (int)(d / 60));
    else if (d < 86400) snprintf(out, cap, "%dh", (int)(d / 3600));
    else if (d < 172800) snprintf(out, cap, "Yesterday");
    else {
        struct tm tv;
        if (ocs_localtime_r(&t, &tv)) strftime(out, cap, "%d %b", &tv);
    }
}

uint32_t ocg_ui_hash32(const char *s) {
    uint32_t h = 2166136261u;
    for (; s && *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h ? h : 1;
}

int ocg_ui_call_here(const oca_model *m) {
    return m && m->in_call && g_call_client == g_client;
}

uint64_t ocg_ui_wall_ms(void) { return (uint64_t)ocg_ui_app_time() * 1000u; }

int ocg_ui_conv_is_e2e(void) {
    const oca_channel *c = g_sel ? oca_model_channel((oca_model *)ocg_ui_model(), g_sel) : NULL;
    return c && c->e2e;
}

int ocg_ui_conv_e2e_locked(void) {
    const oca_channel *c = g_sel ? oca_model_channel((oca_model *)ocg_ui_model(), g_sel) : NULL;
    if (!c || !c->e2e) return 0;
    const oca_pdm_view *v = oca_model_pdm((oca_model *)ocg_ui_model(), c->channel_id);
    return !v || v->state == OCA_PDM_EV_ENDED;
}

float ocg_ui_call_chat_left(float W) {
    const oca_model *m = ocg_ui_model();
    if ((g_view != OCG_VIEW_CALL && g_view != OCG_VIEW_CALLPAGE) || g_call_chat_hidden || !m || !g_call_view_ch ||
        g_sel != g_call_view_ch ||
        !oca_model_channel((oca_model *)m, g_call_view_ch))
        return 0;
    float avail = W - (OCG_RAIL_W + OCG_SIDEBAR_W);
    float pw = avail * 0.36f;
    if (pw < OCG_UIS(300)) pw = OCG_UIS(300);
    if (pw > OCG_UIS(440)) pw = OCG_UIS(440);
    if (avail - pw < OCG_UIS(420)) return 0;       /* the call itself needs the room */
    return W - pw;
}

uint64_t ocg_ui_local_day_start(int days_back) {
    time_t now = ocg_ui_app_time();
    struct tm tv;
    if (!ocs_localtime_r(&now, &tv)) return 0;
    tv.tm_mday -= days_back;
    tv.tm_hour = tv.tm_min = tv.tm_sec = 0;
    tv.tm_isdst = -1;
    time_t t = mktime(&tv);
    return t == (time_t)-1 ? 0 : (uint64_t)t * 1000u;
}

uint64_t ocg_ui_parse_day(const char *s) {
    static const char *const MON[12] = { "jan", "feb", "mar", "apr", "may", "jun",
                                         "jul", "aug", "sep", "oct", "nov", "dec" };
    int y = 0, mo = 0, d = 0;
    char w[16] = "";
    time_t now = ocg_ui_app_time();
    struct tm tv;
    if (!ocs_localtime_r(&now, &tv)) return 0;
    if (sscanf(s, "%d-%d-%d", &y, &mo, &d) == 3) {
        /* ISO */
    } else if ((y = mo = d = 0, sscanf(s, "%d %15s %d", &d, w, &y) >= 2) ||
               (y = mo = d = 0, sscanf(s, "%15s %d %d", w, &d, &y) >= 2)) {
        /* Each try from nothing: a failed ISO read had already taken "3 May"'s
         * 3 as the year, so a day and a month never read. */
        mo = 0;
        for (int i = 0; i < 12; i++)
            if (!SDL_strncasecmp(w, MON[i], 3)) { mo = i + 1; break; }
        if (!y) y = tv.tm_year + 1900;
    } else return 0;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || y < 1970 || y > 9999) return 0;
    struct tm t = {0};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_isdst = -1;
    time_t r = mktime(&t);
    if (r == (time_t)-1 || t.tm_mday != d) return 0;   /* 31 April and the like */
    return (uint64_t)r * 1000u;
}

float ocg_ui_members_w(float client_w_dip) {
    const oca_model *m = ocg_ui_model();
    if (!g_show_members || !m || !m->authed) return 0;
    /* A roster with no conversation beside it is the LAST conversation's roster:
     * in the DMs index with nothing picked, the pane listed the members of the
     * channel you had left, which reads as a fact about the empty pane.
     * The same predicate the composer uses — one question, one answer. */
    /* People is the other place a card opens from: a person chosen there is
     * shown beside the list, or choosing one did nothing to be seen. */
    int people_card = g_view == OCG_VIEW_DIRECTORY && g_rp_mode == OCG_RP_PROFILE && g_profile_uid;
    if (!ocg_ui_main_is_conversation() && !people_card) return 0;
    return (client_w_dip - OCG_RAIL_W - OCG_SIDEBAR_W - OCG_MEMBERS_W < MAIN_MIN_W) ? 0 : OCG_MEMBERS_W;
}

int ocg_ui_window_is_covered(void) {
    return ocg_ui_modal_open() || g_pal_open || g_lightbox || OCG_VM_UP() || g_menu || g_more_open ||
           g_view == OCG_VIEW_SIGNIN;
}

static uint64_t g_tab_link;   /* OCG_TAB_LINK's bookmark */
uint64_t ocg_ui_tab_link(void) { return g_tab_link; }

const oca_bookmark *ocg_ui_tab_bookmark(const oca_channel *c, uint64_t id) {
    for (uint16_t i = 0; c && id && i < c->n_bookmarks; i++)
        if (c->bookmarks[i].id == id) return c->bookmarks[i].as_tab ? &c->bookmarks[i] : NULL;
    return NULL;
}

/* Where the message `address` links to is: OCG_LINK_HERE, in this workspace and
 * a conversation this person can see, with its conversation and it (a thread's
 * root for a reply's link); OCG_LINK_UNSEEN, in one they cannot; else
 * OCG_LINK_ELSEWHERE, another workspace's, or no message's link at all. */
static int link_message(const oca_model *m, const char *address, uint64_t *channel, uint64_t *message) {
    oca_permalink pl;
    if (!m || !address || !oca_permalink_parse(address, &pl) || !pl.message) return OCG_LINK_ELSEWHERE;
    if (pl.kind == OCA_PERMALINK_AUDIENCE) {
        const char *here = oca_model_workspace_audience(m);
        if (!here || strcmp(here, pl.where) != 0) return OCG_LINK_ELSEWHERE;
    } else if (pl.where[0]) {
        /* The address it was copied from, with its port or without. */
        size_t n = strlen(ocg_ui_host());
        if (SDL_strncasecmp(pl.where, ocg_ui_host(), n) != 0 || (pl.where[n] && pl.where[n] != ':')) return OCG_LINK_ELSEWHERE;
    }
    if (!oca_model_channel((oca_model *)m, pl.channel)) return OCG_LINK_UNSEEN;
    *channel = pl.channel;
    *message = pl.thread ? pl.thread : pl.message;
    return OCG_LINK_HERE;
}

int ocg_ui_link_where(const char *address) {
    uint64_t chan, mid;
    return link_message(ocg_ui_model(), address, &chan, &mid);
}

void ocg_ui_select_link_tab(uint64_t id) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = m && g_sel ? oca_model_channel((oca_model *)m, g_sel) : NULL;
    const oca_bookmark *b = ocg_ui_tab_bookmark(c, id);
    if (!b) return;
    ocg_ui_select_tab(OCG_TAB_MESSAGES);          /* puts away whatever else the pane showed */
    g_tab = OCG_TAB_LINK;
    g_tab_link = id;
    uint64_t chan, mid;
    if (link_message(m, b->address, &chan, &mid) == OCG_LINK_HERE) oca_client_open_thread(g_client, chan, mid);
}

void ocg_ui_select_tab(int t) {
    if (t < 0 || t >= OCG_TAB_COUNT) return;
    const oca_model *mm = ocg_ui_model();
    /* A tab that does not exist here cannot be selected — by click or by the palette. Switching from a channel to a DM while About was open
     * would otherwise leave the pane showing a surface with no tab. */
    if (mm && g_sel && !ocg_ui_tab_applies(oca_model_channel((oca_model *)mm, g_sel), t)) t = OCG_TAB_MESSAGES;
    if (mm && mm->pinlist_open)  oca_client_close_pins(g_client);
    if (mm && mm->filelist_open) oca_client_close_files(g_client);
    /* Every OTHER transcript-replacing pane too: picking a tab is picking what
     * the middle column shows, and a webhook list or storage report left open
     * kept the pane while the underline moved — the strip saying Messages over
     * a pane showing Webhooks. */
    if (mm && mm->thread_open)   oca_client_close_thread(g_client);
    if (mm && mm->search_open)   oca_client_close_search(g_client);
    if (mm && mm->weblist_open)  oca_client_close_webhooks(g_client);
    if (mm && mm->storage_open)  oca_client_toggle_storage(g_client, 0);
    if (mm && mm->audit_open)    oca_client_toggle_audit(g_client, 0);
    g_tab = t;
    if (!g_sel) { g_tab = OCG_TAB_MESSAGES; return; }
    if (t == OCG_TAB_PINS)  oca_client_list_pins(g_client, g_sel);
    if (t == OCG_TAB_FILES) { g_filelist_from_view = 0; oca_client_list_files(g_client, g_sel); }
    if (t == OCG_TAB_ABOUT) oca_client_list_members(g_client, g_sel);   /* refresh the count */
}

const oca_msg *ocg_ui_find_msg(const oca_channel *c, uint64_t mid) {
    if (!c) return NULL;
    for (size_t i = 0; i < c->n_msgs; i++)
        if (c->msgs[i].message_id == mid) return &c->msgs[i];
    return NULL;
}

void ocg_ui_copy_to_clipboard(ocg_window *hwnd, const char *utf8) {
    (void)hwnd;
    if (!utf8) return;
    ocg_plat_clipboard_set_text(utf8);
}

int ocg_ui_msg_may_edit(const oca_model *m, const oca_msg *msg) {
    if (!m || !msg || msg->author_id != m->user_id) return 0;
    if (msg->deleted || msg->poll || msg->todo || ocg_ui_conv_e2e_locked()) return 0;
    return oca_model_may_change_own(m, msg->server_time, 1, ocg_ui_wall_ms());
}

const oca_msg *ocg_ui_newest_editable(const oca_model *m) {
    if (!m) return NULL;
    if (m->thread_open) {
        for (size_t i = m->n_thread_msgs; i > 0; i--)
            if (ocg_ui_msg_may_edit(m, &m->thread_msgs[i - 1])) return &m->thread_msgs[i - 1];
        return NULL;
    }
    const oca_channel *c = g_sel ? oca_model_channel((oca_model *)m, g_sel) : NULL;
    for (size_t i = c ? c->n_msgs : 0; i > 0; i--)
        if (ocg_ui_msg_may_edit(m, &c->msgs[i - 1])) return &c->msgs[i - 1];
    return NULL;
}

uint64_t ocg_ui_local_at(int days, int hh, int mm) {
    time_t now = ocg_ui_app_time();
    struct tm tv;
    if (!ocs_localtime_r(&now, &tv)) return 0;
    tv.tm_mday += days; tv.tm_hour = hh; tv.tm_min = mm; tv.tm_sec = 0; tv.tm_isdst = -1;
    time_t t = mktime(&tv);
    return t == (time_t)-1 ? 0 : (uint64_t)t * 1000u;
}

uint64_t ocg_ui_parse_when(const char *s) {
    int y, mo, d, hh, mm;
    if (sscanf(s, "%d-%d-%d %d:%d", &y, &mo, &d, &hh, &mm) == 5) {
        if (mo < 1 || mo > 12 || d < 1 || d > 31 || hh < 0 || hh > 23 || mm < 0 || mm > 59) return 0;
        struct tm t = {0};
        t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = hh; t.tm_min = mm; t.tm_isdst = -1;
        time_t r = mktime(&t);
        return r == (time_t)-1 ? 0 : (uint64_t)r * 1000u;
    }
    if (sscanf(s, "%d:%d", &hh, &mm) == 2 && hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
        uint64_t at = ocg_ui_local_at(0, hh, mm);
        if (at && at <= (uint64_t)ocg_ui_app_time() * 1000u) at = ocg_ui_local_at(1, hh, mm);
        return at;
    }
    return 0;
}

uint64_t ocg_ui_sch_ms(int y, int m, int d, int min) {
    struct tm tv; memset(&tv, 0, sizeof tv);
    tv.tm_year = y - 1900; tv.tm_mon = m; tv.tm_mday = d;
    tv.tm_hour = min / 60; tv.tm_min = min % 60; tv.tm_isdst = -1;
    time_t t = mktime(&tv);
    return t > 0 ? (uint64_t)t * 1000ULL : 0;
}

int ocg_ui_sch_future(uint64_t at) {
    if (g_sch_insert) return at > 0;          /* a time to write about may be past */
    return at > (uint64_t)ocg_ui_app_time() * 1000ULL + 60000ULL;
}

int ocg_ui_sch_days_in(int y, int m) {
    static const int D[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return D[m] + (m == 1 && leap);
}

int ocg_ui_sch_first_future_slot(void) {
    for (int k = 0; k < 48; k++)
        if (ocg_ui_sch_future(ocg_ui_sch_ms(g_sch_y, g_sch_m, g_sch_d, k * 30))) return k * 30;
    return -1;
}

int ocg_ui_dnd_active(const oca_model *m) {
    if (!m || m->dnd_mode == OCW_DND_OFF) return 0;
    time_t now = ocg_ui_app_time(); struct tm tv;
    if (!ocs_localtime_r(&now, &tv)) return 0;
    int local_min = tv.tm_hour * 60 + tv.tm_min, weekday = tv.tm_wday;
    int present = 0, enabled = 0, ds = 0, de = 0;
    for (uint8_t i = 0; i < m->n_sched_days; i++)
        if (m->sched_days[i].weekday == weekday) {
            present = 1; enabled = m->sched_days[i].enabled;
            ds = m->sched_days[i].start_min; de = m->sched_days[i].end_min;
            break;
        }
    return oct_notify_quiet(m->dnd_mode, m->allow_start_min, m->allow_end_min,
                           present, enabled, ds, de, local_min, weekday);
}

void ocg_ui_rp_push(int mode) { g_rp_mode = mode; g_show_members = 1; }

void ocg_ui_rp_pop(void) {
    if (g_rp_mode == OCG_RP_SUMMARY && g_client) oca_client_close_summary(g_client);
    if (g_rp_mode == OCG_RP_VOTERS && g_client) oca_client_close_poll_voters(g_client);
    g_rp_mode = OCG_RP_MEMBERS;
    g_profile_uid = 0;
}

void ocg_ui_sched_time_label(uint16_t mins, char *out, size_t cap) {
    unsigned h = mins / 60u, m = mins % 60u;
    if (g_pref_time24) snprintf(out, cap, "%02u:%02u", h, m);
    else {
        unsigned h12 = h % 12u; if (!h12) h12 = 12u;
        snprintf(out, cap, "%u:%02u %s", h12, m, h < 12u ? "AM" : "PM");
    }
}

int ocg_ui_mod_down(int vk) {
    SDL_Keymod m = g_event_mods >= 0 ? (SDL_Keymod)g_event_mods : SDL_GetModState();
    return vk == OCG_KEY_CONTROL ? (m & SDL_KMOD_CTRL) != 0
         : vk == OCG_KEY_ALT     ? (m & SDL_KMOD_ALT) != 0
         : vk == OCG_KEY_SHIFT   ? (m & SDL_KMOD_SHIFT) != 0 : 0;
}

/* Case-insensitive substring, for the name box. */
static char ascii_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

int ocg_ui_istrstr(const char *hay, const char *needle) {
    if (!needle[0]) return 1;
    for (const char *h = hay; *h; h++) {
        const char *a = h, *b = needle;
        while (*a && *b && ascii_lower(*a) == ascii_lower(*b)) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

uint64_t ocg_ui_msg_channel_of(uint64_t mid) {
    const oca_model *rm = ocg_ui_model();
    if (rm && rm->thread_open && !ocg_ui_find_msg(oca_model_channel((oca_model *)rm, g_sel), mid))
        return rm->thread_channel;
    return g_sel;
}

void ocg_ui_rail_names(const char *names[OCG_RAIL_N_ITEMS]) {
    for (int i = 0; i < OCG_RAIL_N_ITEMS; i++) names[i] = ocg_ui_rail_items[i].name;
}

void ocg_ui_rail_opts_load(const oca_model *m) {
    const char *v = m ? oca_model_setting((oca_model *)m, RAIL_SETTING_KEY) : NULL;
    if (!v) v = "";
    if (!strcmp(v, g_rail_seen)) return;
    snprintf(g_rail_seen, sizeof g_rail_seen, "%s", v);
    const char *names[OCG_RAIL_N_ITEMS];
    ocg_ui_rail_names(names);
    oca_rail_opts_parse(&g_rail, v, names, OCG_RAIL_N_ITEMS);
}

int ocg_ui_rail_opts_save(const oca_model *m) {
    if (!g_client || !m || !m->settings_synced) return 0;
    char enc[OCW_SETTING_VALUE_MAX];
    oca_rail_opts_encode(&g_rail, enc, sizeof enc);
    oca_client_set_setting(g_client, RAIL_SETTING_KEY, enc);
    return 1;
}

void ocg_ui_ws_display_name(const oca_model *m, char *out, size_t cap) {
    const char *nm = m ? oca_model_workspace_name(m) : "";
    if (nm && nm[0]) { snprintf(out, cap, "%s", nm); return; }
    /* An address is its own name, whole: cut at its first dot, 127.0.0.1 read "127". */
    int addr = g_host[0] == '[' || strchr(g_host, ':') != strrchr(g_host, ':');
    if (!addr && g_host[0]) {
        addr = 1;
        for (const char *p = g_host; *p && *p != ':'; p++) if (!((*p >= '0' && *p <= '9') || *p == '.')) addr = 0;
    }
    if (addr) {
        int v6 = g_host[0] == '[' || strchr(g_host, ':') != strrchr(g_host, ':');
        size_t n = g_host[0] == '[' ? strcspn(g_host, "]") + 1 : v6 ? strlen(g_host) : strcspn(g_host, ":");
        snprintf(out, cap, "%.*s", (int)n, g_host);
        return;
    }
    size_t i = 0;
    while (g_host[i] && g_host[i] != '.' && g_host[i] != ':' && i < cap - 1) { out[i] = g_host[i]; i++; }
    out[i] = 0;
    if (!out[0]) snprintf(out, cap, "OpenChime");
}

void ocg_ui_ws_mode_line(const oca_model *m, char *out, size_t cap) {
    const char *dn = m ? oca_model_deployment_name(m) : "self-hosted";
    char cap_dn[24]; snprintf(cap_dn, sizeof cap_dn, "%s", dn);
    if (cap_dn[0] >= 'a' && cap_dn[0] <= 'z') cap_dn[0] -= 32;
    uint32_t mu = m ? oca_model_max_users(m) : 0;
    if (mu > 0) snprintf(out, cap, "%s \xC2\xB7 %u users", cap_dn, mu);
    else        snprintf(out, cap, "%s", cap_dn);
}

int ocg_ui_have_mic(void) {
    static int have = -1;
    if (have < 0) { ocv_audio_device d[1]; have = ocv_audio_list(1, d, 1) > 0; }
    return have;
}

int ocg_ui_have_camera(void) {
    if (g_have_camera < 0) { ocv_capture_device d[1]; g_have_camera = ocv_capture_list(d, 1) > 0; }
    return g_have_camera;
}

int ocg_ui_tab_applies(const oca_channel *c, int tab) {
    if (!c) return 0;
    if (tab == OCG_TAB_LINK) return ocg_ui_tab_bookmark(c, g_tab_link) != NULL;
    if (tab == OCG_TAB_FILES && (c->hidden_tabs & OCW_TAB_FILES)) return 0;
    if (tab == OCG_TAB_PINS && (c->hidden_tabs & OCW_TAB_PINS)) return 0;
    if (tab == OCG_TAB_ABOUT && c->kind == OCW_CHANNEL_KIND_DM) return 0;
    /* An encrypted DM has no files, and its pins would be the server's excerpts
     * of ciphertext (PRIVATE-DM.md). */
    if ((tab == OCG_TAB_FILES || tab == OCG_TAB_PINS) && c->e2e) return 0;
    return 1;
}

int ocg_ui_same_day(uint64_t a_ms, uint64_t b_ms) {
    time_t ta = (time_t)(a_ms / 1000), tb = (time_t)(b_ms / 1000);
    struct tm va, vb;
    if (!ocs_localtime_r(&ta, &va) || !ocs_localtime_r(&tb, &vb)) return 1;
    return va.tm_year == vb.tm_year && va.tm_yday == vb.tm_yday;
}

void ocg_ui_day_label(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000), now = ocg_ui_app_time(), yst = now - 86400;
    struct tm tv, nv, yv;
    if (!ocs_localtime_r(&t, &tv)) { if (cap) out[0] = 0; return; }
    if (ocs_localtime_r(&now, &nv) &&
        tv.tm_year == nv.tm_year && tv.tm_yday == nv.tm_yday) {
        snprintf(out, cap, "Today"); return;
    }
    if (ocs_localtime_r(&yst, &yv) &&
        tv.tm_year == yv.tm_year && tv.tm_yday == yv.tm_yday) {
        snprintf(out, cap, "Yesterday"); return;
    }
    strftime(out, cap, "%A, %B %d", &tv);
}

void ocg_ui_human_bytes(uint64_t b, char *out, size_t cap) {
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)b; int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; i++; }
    snprintf(out, cap, i == 0 ? "%.0f %s" : "%.1f %s", v, u[i]);
}

int ocg_ui_modal_open(void) {
    return g_prefs_open || g_keys_open || g_about_open || g_wsmgr_open || g_notify_open ||
           g_confirm_open || g_sessions_open || g_form_open ||
           g_status_open || g_sch_open || g_sr_open || g_jc_open || g_pc_open || g_te_open || g_sv_open ||
           g_src_open || g_wsu_open || g_cpick_open || g_pj_open || g_chprops_open;
}

const char *ocg_ui_store_path(void) {
    static char path[1024];
    char dir[900];
    const char *base = getenv("LOCALAPPDATA");
    if (!base || !base[0]) base = getenv("APPDATA");
    if (!base || !base[0]) {
        /* Not Windows: the platform's data directory stands in. The path is a
         * flag (persistence on) more than a place, as the comment below says;
         * on the web the credential store itself is what persists. */
        if (!ocg_plat_data_dir(dir, sizeof dir)) return NULL;
        snprintf(path, sizeof path, "%s%cstate", dir, OCS_PATH_SEP);
        return path;
    }
    snprintf(dir, sizeof dir, "%s\\openchime", base);
    /* The client writes NOTHING to disk (ARCH-88), so this directory is never
     * created — the path exists only so a caller can distinguish "persistence
     * on" from NULL. We do still clear anything a pre-ARCH-88 build left, since
     * a stale state.db holds a cache and a plaintext token nobody reads now. */
    char old[1024];
    snprintf(old, sizeof old, "%s\\state.db", dir);     remove(old);
    snprintf(old, sizeof old, "%s\\state.db-wal", dir); remove(old);
    snprintf(old, sizeof old, "%s\\state.db-shm", dir); remove(old);
    SDL_RemovePath(dir);                          /* only succeeds if now empty */
    snprintf(path, sizeof path, "%s\\state", dir);
    return path;
}

/* This component's state, as the other components reach it. */
int ocg_ui_dirty(void) { return g_dirty; }
void ocg_ui_dirty_set(int v) { g_dirty = v; }
float ocg_ui_scene_dy(void) { return g_scene_dy; }
void ocg_ui_scene_dy_set(float v) { g_scene_dy = v; }
float ocg_ui_scene_inset(void) { return g_scene_inset; }
void ocg_ui_scene_inset_set(float v) { g_scene_inset = v; }
unsigned ocg_ui_dpi(void) { return g_dpi; }
void ocg_ui_dpi_set(unsigned v) { g_dpi = v; }
float ocg_ui_text_scale(void) { return g_text_scale; }
void ocg_ui_text_scale_set(float v) { g_text_scale = v; }
float ocg_ui_shell_scale(void) { return g_shell_scale; }

static float g_side_pts = OCG_SIDEBAR_PTS_DEFAULT;   /* the chosen width, points */
static float g_side_win, g_side_winh;                 /* the window's size as last painted (scaled) */

float ocg_ui_sidebar_pts(void) {
    float p = g_side_pts;
    if (p < OCG_SIDEBAR_PTS_MIN) p = OCG_SIDEBAR_PTS_MIN;
    if (p > OCG_SIDEBAR_PTS_MAX) p = OCG_SIDEBAR_PTS_MAX;
    /* The conversation keeps 360 points of the window, beside the rail and the
     * members pane when it shows. */
    float sc = g_shell_scale > 0 ? g_shell_scale : 1.0f;
    if (g_side_win > 0) {
        float room = g_side_win / sc - 70.0f - (g_show_members ? 300.0f : 0.0f) - 360.0f;
        if (p > room) p = room;
    }
    if (p < 120.0f) p = 120.0f;
    return p;
}
void  ocg_ui_sidebar_pts_set(float pts) {
    if (pts < OCG_SIDEBAR_PTS_MIN) pts = OCG_SIDEBAR_PTS_MIN;
    if (pts > OCG_SIDEBAR_PTS_MAX) pts = OCG_SIDEBAR_PTS_MAX;
    g_side_pts = pts;
}
void  ocg_ui_sidebar_window_set(float w, float h) { g_side_win = w; g_side_winh = h; }
int ocg_ui_sidebar_strip(float *l, float *t, float *r, float *b) {
    *l = *t = *r = *b = 0;
    if (!ocg_ui_client() || !ocg_ui_model() || ocg_ui_window_is_covered() || g_side_winh <= 0) return 0;
    float x = OCG_RAIL_W + OCG_SIDEBAR_W, half = OCG_UISW(3.0f);
    *l = x - half; *r = x + half; *b = g_side_winh;
    return 1;
}
void  ocg_ui_sidebar_save(void) {
    char v[16];
    snprintf(v, sizeof v, "%d", (int)(g_side_pts + 0.5f));
    if (ocg_ui_client()) oca_client_set_setting(ocg_ui_client(), OCG_SIDEBAR_SETTING_KEY, v);
}

static oca_focus g_focus;
oca_focus *ocg_ui_focus(void) { return &g_focus; }

static int g_away_manual, g_away_auto;
int  ocg_ui_away_manual(void) { return g_away_manual; }
void ocg_ui_away_manual_set(int on) { g_away_manual = on ? 1 : 0; }
int  ocg_ui_away_auto(void) { return g_away_auto; }
void ocg_ui_away_auto_set(int on) { g_away_auto = on ? 1 : 0; }
int ocg_ui_form_open(void) { return g_form_open; }
void ocg_ui_form_open_set(int v) { g_form_open = v; }
int *ocg_ui_form_open_ref(void) { return &g_form_open; }
int ocg_ui_skin_tone(void) { return g_skin_tone; }
void ocg_ui_skin_tone_set(int v) { g_skin_tone = v; }
oca_client *ocg_ui_client(void) { return g_client; }
void ocg_ui_client_set(oca_client *v) { g_client = v; }
char *ocg_ui_host(void) { return g_host; }
uint64_t ocg_ui_sel(void) { return g_sel; }
void ocg_ui_sel_set(uint64_t v) { g_sel = v; }
uint64_t *ocg_ui_backfilled(void) { return g_backfilled; }
int ocg_ui_n_backfilled(void) { return g_n_backfilled; }
void ocg_ui_n_backfilled_set(int v) { g_n_backfilled = v; }
int ocg_ui_prefs_open(void) { return g_prefs_open; }
void ocg_ui_prefs_open_set(int v) { g_prefs_open = v; }
int *ocg_ui_prefs_open_ref(void) { return &g_prefs_open; }
uint64_t ocg_ui_profile_uid(void) { return g_profile_uid; }
void ocg_ui_profile_uid_set(uint64_t v) { g_profile_uid = v; }
int ocg_ui_pref_time24(void) { return g_pref_time24; }
void ocg_ui_pref_time24_set(int v) { g_pref_time24 = v; }
int ocg_ui_menu(void) { return g_menu; }
void ocg_ui_menu_set(int v) { g_menu = v; }
int ocg_ui_wsu_open(void) { return g_wsu_open; }
void ocg_ui_wsu_open_set(int v) { g_wsu_open = v; }
int *ocg_ui_wsu_open_ref(void) { return &g_wsu_open; }
int ocg_ui_chprops_open(void) { return g_chprops_open; }
void ocg_ui_chprops_open_set(int v) { g_chprops_open = v; }
int *ocg_ui_chprops_open_ref(void) { return &g_chprops_open; }
int ocg_ui_pref_motion(void) { return g_pref_motion; }
void ocg_ui_pref_motion_set(int v) { g_pref_motion = v; }
int ocg_ui_pref_contrast(void) { return g_pref_contrast; }
void ocg_ui_pref_contrast_set(int v) { g_pref_contrast = v; }
static int g_pref_alt_remind = 1;
int ocg_ui_pref_alt_remind(void) { return g_pref_alt_remind; }
void ocg_ui_pref_alt_remind_set(int v) { g_pref_alt_remind = v ? 1 : 0; }
void ocg_ui_sys_contrast_set(int v) { g_sys_contrast = v; }
ocg_hooks *ocg_ui_main_hooks(void) { return &g_main_hooks; }
oca_client *ocg_ui_call_client(void) { return g_call_client; }
void ocg_ui_call_client_set(oca_client *v) { g_call_client = v; }
uint64_t ocg_ui_call_view_ch(void) { return g_call_view_ch; }
void ocg_ui_call_view_ch_set(uint64_t v) { g_call_view_ch = v; }
int ocg_ui_pj_open(void) { return g_pj_open; }
void ocg_ui_pj_open_set(int v) { g_pj_open = v; }
int *ocg_ui_pj_open_ref(void) { return &g_pj_open; }
int ocg_ui_cpick_open(void) { return g_cpick_open; }
void ocg_ui_cpick_open_set(int v) { g_cpick_open = v; }
int *ocg_ui_cpick_open_ref(void) { return &g_cpick_open; }
int ocg_ui_call_chat_hidden(void) { return g_call_chat_hidden; }
void ocg_ui_call_chat_hidden_set(int v) { g_call_chat_hidden = v; }
int ocg_ui_sch_y(void) { return g_sch_y; }
void ocg_ui_sch_y_set(int v) { g_sch_y = v; }
int ocg_ui_sch_m(void) { return g_sch_m; }
void ocg_ui_sch_m_set(int v) { g_sch_m = v; }
int ocg_ui_sch_d(void) { return g_sch_d; }
void ocg_ui_sch_d_set(int v) { g_sch_d = v; }
int ocg_ui_rp_mode(void) { return g_rp_mode; }
int ocg_ui_event_mods(void) { return g_event_mods; }
void ocg_ui_event_mods_set(int v) { g_event_mods = v; }
int ocg_ui_filelist_from_view(void) { return g_filelist_from_view; }
void ocg_ui_filelist_from_view_set(int v) { g_filelist_from_view = v; }
oca_rail_opts *ocg_ui_rail(void) { return &g_rail; }
uint64_t ocg_ui_lightbox(void) { return g_lightbox; }
void ocg_ui_lightbox_set(uint64_t v) { g_lightbox = v; }
int ocg_ui_vm(void) { return g_vm; }
void ocg_ui_vm_set(int v) { g_vm = v; }
int ocg_ui_vm_away(void) { return g_vm_away; }
void ocg_ui_vm_away_set(int v) { g_vm_away = v; }
int ocg_ui_sv_open(void) { return g_sv_open; }
void ocg_ui_sv_open_set(int v) { g_sv_open = v; }
int *ocg_ui_sv_open_ref(void) { return &g_sv_open; }
int ocg_ui_src_open(void) { return g_src_open; }
void ocg_ui_src_open_set(int v) { g_src_open = v; }
int *ocg_ui_src_open_ref(void) { return &g_src_open; }
int ocg_ui_sessions_open(void) { return g_sessions_open; }
void ocg_ui_sessions_open_set(int v) { g_sessions_open = v; }
int *ocg_ui_sessions_open_ref(void) { return &g_sessions_open; }
int ocg_ui_confirm_open(void) { return g_confirm_open; }
void ocg_ui_confirm_open_set(int v) { g_confirm_open = v; }
int *ocg_ui_confirm_open_ref(void) { return &g_confirm_open; }
int ocg_ui_pal_open(void) { return g_pal_open; }
void ocg_ui_pal_open_set(int v) { g_pal_open = v; }
int ocg_ui_wsmgr_open(void) { return g_wsmgr_open; }
void ocg_ui_wsmgr_open_set(int v) { g_wsmgr_open = v; }
int *ocg_ui_wsmgr_open_ref(void) { return &g_wsmgr_open; }
int ocg_ui_notify_open(void) { return g_notify_open; }
void ocg_ui_notify_open_set(int v) { g_notify_open = v; }
int *ocg_ui_notify_open_ref(void) { return &g_notify_open; }
int ocg_ui_keys_open(void) { return g_keys_open; }
void ocg_ui_keys_open_set(int v) { g_keys_open = v; }
int *ocg_ui_keys_open_ref(void) { return &g_keys_open; }
int ocg_ui_about_open(void) { return g_about_open; }
void ocg_ui_about_open_set(int v) { g_about_open = v; }
int *ocg_ui_about_open_ref(void) { return &g_about_open; }
int ocg_ui_status_open(void) { return g_status_open; }
void ocg_ui_status_open_set(int v) { g_status_open = v; }
int *ocg_ui_status_open_ref(void) { return &g_status_open; }
int ocg_ui_sch_open(void) { return g_sch_open; }
void ocg_ui_sch_open_set(int v) { g_sch_open = v; }
int *ocg_ui_sch_open_ref(void) { return &g_sch_open; }
int ocg_ui_sch_insert(void) { return g_sch_insert; }
void ocg_ui_sch_insert_set(int v) { g_sch_insert = v; }
int ocg_ui_sr_open(void) { return g_sr_open; }
void ocg_ui_sr_open_set(int v) { g_sr_open = v; }
int *ocg_ui_sr_open_ref(void) { return &g_sr_open; }
int ocg_ui_jc_open(void) { return g_jc_open; }
void ocg_ui_jc_open_set(int v) { g_jc_open = v; }
int *ocg_ui_jc_open_ref(void) { return &g_jc_open; }
int ocg_ui_pc_open(void) { return g_pc_open; }
void ocg_ui_pc_open_set(int v) { g_pc_open = v; }
int *ocg_ui_pc_open_ref(void) { return &g_pc_open; }
int ocg_ui_te_open(void) { return g_te_open; }
void ocg_ui_te_open_set(int v) { g_te_open = v; }
int ocg_ui_tp_open(void) { return g_tp_open; }
void ocg_ui_tp_open_set(int v) { g_tp_open = v; }
int ocg_ui_show_members(void) { return g_show_members; }
void ocg_ui_show_members_set(int v) { g_show_members = v; }
int ocg_ui_tab(void) { return g_tab; }
void ocg_ui_tab_set(int v) { g_tab = v; }
int ocg_ui_pick_open(void) { return g_pick_open; }
void ocg_ui_pick_open_set(int v) { g_pick_open = v; }
int ocg_ui_view(void) { return g_view; }
void ocg_ui_view_set(int v) { g_view = v; }
int ocg_ui_more_open(void) { return g_more_open; }
void ocg_ui_more_open_set(int v) { g_more_open = v; }
