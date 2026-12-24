/* Workspaces: the book of workspaces, connecting and switching, certificates a
 * person must judge, unread counts elsewhere, and removing unused ones
 * (REQ-012-015). */

#include "ocg/workspaces.h"
#include "ocg/workspaces.priv.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/prefs.h"
#include "ocg/summary.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "oca/lookup.h"
#include "ocg/voice.h"

/* Most-recently-used workspace from the book — for silent reconnect + prefill. */
struct last_ws { char ws[256], user[128]; uint64_t at; int found; };

#define CERT_Q_P2 "Check this fingerprint (SHA-256) with your workspace's administrator:"

#define CERT_Q_P3 "OpenChime will remember this server if you trust it."

#define CERT_Q_ICON OCG_UIS(36.0f)

/* ---- Remove unreachable: who answers ----------------------------------------
 *
 * Each remembered workspace not connected now is looked up and asked how it
 * signs people in (lookup.h, as the sign-in card asks), all at once. Nothing
 * here counts time: a workspace is checking until it answers, refuses, drops
 * the connection or is not found, however long that is, and the person may
 * pick any of them to remove at any moment; closing the dialog gives up the
 * rest. One found not reachable is picked as it is found. */
typedef struct { char ws[256]; unsigned char fp[32]; int have_fp; int state, picked; oca_lookup *l; } wsp_item;

typedef struct { wsp_item *it; int n, on; } wsp;

/* Collect the remembered workspaces, so boot can connect them all. */
typedef struct { char (*ws)[256]; int n, cap; } ws_book;

static uint32_t g_app_evtype;      /* the app's own posts to itself: the trust question's resume */

static ocp_secret *g_secret;

static char       g_cred[264];

static char       g_cur_ws[OCG_WORKSPACES_CUR_WS_CAP];        /* the workspace string we connected with */

static uint8_t  g_post_auth;        /* one-shot post-auth roster/channel refresh */

static ocg_wslot g_wss[OCG_WS_OPEN_MAX];

static int g_n_wss;

static int g_logging_out;            /* a LOGOUT is in flight */

static int g_forget_after_logout;    /* remove the entry once that sign-out lands */

static ocg_sw_entry *g_sw;

static int   g_n_sw;

static int   g_cap_sw;

static ocg_rectf  g_wsu_erect;

static const char *g_wsu_err;

/* The workspaces a bulk removal's confirmation is about (OCG_CONF_WS_FORGET_SET),
 * by address: the list can be reloaded between asking and answering. */
static char (*g_wsx)[256];

static int    g_n_wsx;

static char g_err_seen[OCG_WORKSPACES_ERR_SEEN_CAP];                 /* last `last_error` we turned into a toast */

static int  g_n_notify_hw;

static ocg_osn_track g_osn_track[OCG_OSN_TRACK];

static int   g_si_step = 1;       /* 1 = workspace, 2 = credentials */

static oca_client *g_si_client;

char  ocg_workspaces_remember_ws[256];


static ocg_trust g_trust;

static wsp g_wsp;

static void sw_book_cb(void *ctx, const char *workspace, const char *label,
                       const char *username, uint64_t last) {
    (void)ctx;
    if (g_n_sw == g_cap_sw) {
        int cap = g_cap_sw ? g_cap_sw * 2 : 16;
        ocg_sw_entry *sw = realloc(g_sw, (size_t)cap * sizeof *sw);
        if (!sw) return;
        g_sw = sw; g_cap_sw = cap;
    }
    snprintf(g_sw[g_n_sw].ws, sizeof g_sw[g_n_sw].ws, "%s", workspace ? workspace : "");
    snprintf(g_sw[g_n_sw].label, sizeof g_sw[g_n_sw].label, "%s",
             (label && label[0]) ? label : (workspace ? workspace : "?"));
    /* Kept so a signed-out workspace can go straight to its password. */
    snprintf(g_sw[g_n_sw].user, sizeof g_sw[g_n_sw].user, "%s", username ? username : "");
    g_sw[g_n_sw].current = (ocg_ui_client() != NULL && strcmp(g_sw[g_n_sw].ws, g_cur_ws) == 0);
    g_sw[g_n_sw].last_used = last;
    g_n_sw++;
}

void ocg_workspaces_sw_book_load(void) {
    g_n_sw = 0;
    const char *sp = ocg_ui_store_path();
    oca_store *st = sp ? oca_store_open(sp) : NULL;
    if (!st) return;
    oca_store_set_secret(st, g_secret);
    oca_store_workspace_each(st, sw_book_cb, NULL);
    oca_store_close(st);
}

void ocg_workspaces_open_ws_menu(ocg_window *hwnd) {
    (void)hwnd;
    const oca_model *m = ocg_ui_model();
    int admin = m && ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
    ocg_menu_n_mi_set(0);
    /* Admins invite members; only an owner invites admins (the daemon refuses
     * an admin's admin invitation, so it is not offered). */
    if (admin) {
        OCG_MI_ITEM(40, "Invite people as member");
        if (ocg_ui_self_role(m) == OCW_ROLE_OWNER) OCG_MI_ITEM(41, "Invite people as admin");
        OCG_MI_SEP();
    }
    /* No "Preferences" here: they are a person's, so they live on the profile menu
     * (with Ctrl+, and the palette as the keyboard routes). Listing them in both
     * menus was two doors a click apart to one sheet. */
    OCG_MI_ITEM(71, "Notifications");
    OCG_MI_ITEM(73, "Mark all as read");
    OCG_MI_ITEM(72, "Keyboard shortcuts");
    OCG_MI_ITEM(89, "About OpenChime");
    OCG_MI_ITEM(OCG_ABOUT_CMD_WHATSNEW, "What's new");
    if (admin) { OCG_MI_SECTION("TOOLS & SETTINGS"); OCG_MI_ITEM(60, "Storage usage"); OCG_MI_ITEM(61, "Audit log");
                 OCG_MI_ITEM(87, "Groups"); }
    else if (ocg_ui_groups_may_create(m)) OCG_MI_ITEM(87, "Groups");   /* members make their own (REQ-307) */
    OCG_MI_SEP();
    OCG_MI_ITEM(2, "Reconnect now");
    /* Plain "Sign out" is the profile menu's, like Preferences above; this menu
     * keeps only the workspace-wide variant, which nothing else offers. */
    OCG_MI_ITEM_D(5, "Sign out everywhere");
    ocg_ui_menu_set(OCG_MENU_WS); ocg_menu_headerblock_set(1); ocg_menu_hover_set(-1);
    ocg_menu_x_set(OCG_RAIL_W + 8); ocg_menu_y_set(OCG_EMOJI_HEADER_H - 6); ocg_menu_w_set(268);
}

void ocg_workspaces_open_switcher(ocg_window *hwnd) {
    (void)hwnd;
    ocg_workspaces_sw_book_load();
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("WORKSPACES");
    /* The menu holds a few more than sixteen rows, and Add and Manage come
     * after the list: the signed-in workspaces always, and the rest up to
     * sixteen rows. Manage workspaces lists every one. */
    int shown = 0;
    for (int i = 0; i < g_n_sw; i++) {
        /* Say which are actually connected and what is waiting in them — the
         * point of holding N clients is that you can see it without switching. */
        int slot = ocg_workspaces_ws_find(g_sw[i].ws);
        if (!(slot >= 0 && g_wss[slot].client) && shown >= 16) continue;
        shown++;
        int unread = 0;
        if (slot >= 0 && g_wss[slot].client) {
            const oca_model *wm = oca_client_model(g_wss[slot].client);
            if (wm) for (size_t c = 0; c < wm->n_channels; c++) unread += wm->channels[c].unread;
        }
        char lbl[140], key[16] = "";
        /* The digit Ctrl reaches it by -- its place among the signed-in
         * workspaces, which is what ocg_workspaces_ws_go counts. It REPLACES "(connected)"
         * rather than following it: the two say the same thing, and both
         * together ran the row past the menu's edge. A remembered workspace that
         * is not signed in has no digit, and says none. */
        if (slot >= 0 && slot < 9) snprintf(key, sizeof key, "  Ctrl+%d", slot + 1);
        if (g_sw[i].current)
            snprintf(lbl, sizeof lbl, "%s  \xE2\x9C\x93%s", g_sw[i].label, key);
        else if (unread > 0)
            snprintf(lbl, sizeof lbl, "%s  \xE2\x80\xA2 %d%s", g_sw[i].label, unread, key);
        else if (slot >= 0 && g_wss[slot].client)
            snprintf(lbl, sizeof lbl, key[0] ? "%s%s" : "%s  (connected)%s", g_sw[i].label, key);
        else
            /* Remembered but not signed in — the state a sign-out now leaves
             * behind, and a click away from being live again. */
            snprintf(lbl, sizeof lbl, "%s  (signed out)", g_sw[i].label);
        OCG_MI_ITEM(100 + i, lbl);
    }
    if (g_n_sw == 0) OCG_MI_ITEM(-1, "(no remembered workspaces)");
    OCG_MI_SEP();
    OCG_MI_ITEM(80, "Add a workspace");
    OCG_MI_ITEM(81, "Manage workspaces");
    ocg_ui_menu_set(OCG_MENU_SWITCHER); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_x_set(OCG_RAIL_W + 8); ocg_menu_y_set(12); ocg_menu_w_set(244);
}

static void last_ws_cb(void *ctx, const char *workspace, const char *label,
                       const char *username, uint64_t last_used_ms) {
    (void)label;
    struct last_ws *l = ctx;
    if (l->found && last_used_ms < l->at) return;
    l->found = 1; l->at = last_used_ms;
    snprintf(l->ws,   sizeof l->ws,   "%s", workspace ? workspace : "");
    snprintf(l->user, sizeof l->user, "%s", username  ? username  : "");
}

int ocg_workspaces_pick_last_workspace(char *ws, size_t wscap, char *user, size_t ucap) {
    const char *sp = ocg_ui_store_path();
    oca_store *s = sp ? oca_store_open(sp) : NULL;
    if (!s) return 0;
    oca_store_set_secret(s, g_secret);   /* the book + token live in the credential store */
    struct last_ws l; memset(&l, 0, sizeof l);
    oca_store_workspace_each(s, last_ws_cb, &l);
    oca_store_close(s);
    if (!l.found || !l.ws[0]) return 0;
    snprintf(ws, wscap, "%s", l.ws);
    if (user) snprintf(user, ucap, "%s", l.user);
    return 1;
}

void ocg_workspaces_ws_key(const char *ws, char *out, size_t cap) {
    if (oca_workspace_key(ws, oca_default_suffix(), out, cap) != 0) snprintf(out, cap, "%s", ws ? ws : "");
}

/* The question's body: its paragraphs, in order, for drawing and measuring. */
static void cert_q_text(char *p1, size_t c1, char *fp, size_t cfp) {
    if (g_trust.changed)
        snprintf(p1, c1, "The server for %s is showing a different certificate from the one you trusted "
                 "before. Someone may be intercepting the connection: if your administrator didn't tell "
                 "you it was changing, don't connect.", g_trust.shown_ws);
    else
        snprintf(p1, c1, "The certificate for %s isn't from an authority this computer trusts. That's "
                 "normal for a server your organisation runs itself \xE2\x80\x94 and also what an "
                 "impostor's server would look like.", g_trust.shown_ws);
    if (oca_fingerprint_format(g_trust.fp, 16, fp, cfp) != 0) fp[0] = '\0';
}

float ocg_workspaces_cert_q_body(ocg_gfx *rt, ocg_rectf body) {
    char p1[640], fp[128];
    cert_q_text(p1, sizeof p1, fp, sizeof fp);
    float x = body.left + 4 + CERT_Q_ICON + OCG_UIS(16), w = body.right - 4 - x, y = body.top + OCG_UIS(8);
    if (rt) ocg_draw_lucide(rt, g_trust.changed ? OCP_ICON_SHIELD_ALERT : OCP_ICON_ALERT,
                        ocg_draw_rf(body.left + 4, y, body.left + 4 + CERT_Q_ICON, y + CERT_Q_ICON),
                        g_trust.changed ? OCG_COL_DANGER : OCG_COL_AWAY);
    const char *paras[3] = { p1, CERT_Q_P2, fp };
    for (int i = 0; i < 3; i++) {
        ocg_fmtw *f = i == 2 ? ocg_draw_ui() : ocg_draw_meta_w();
        float h = ocg_draw_text_height(paras[i], f, w);
        if (rt) ocg_draw_text(rt, paras[i], f, ocg_draw_rf(x, y, x + w, y + h), OCG_COL_TEXT);
        y += h + OCG_UIS(i == 1 ? 6.0f : 12.0f);
    }
    float h = ocg_draw_text_height(CERT_Q_P3, ocg_draw_meta_w(), w);
    if (rt) ocg_draw_text(rt, CERT_Q_P3, ocg_draw_meta_w(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_FAINT);
    return y + h + OCG_UIS(8) - body.top;
}

void ocg_workspaces_cert_q_copy(ocg_window *hwnd) {
    char fp[128];
    if (oca_fingerprint_format(g_trust.fp, 0, fp, sizeof fp) != 0) return;
    ocg_ui_copy_to_clipboard(hwnd, fp);
    ocg_feedback_confirm("Fingerprint copied");
}

void ocg_workspaces_cert_q_view(ocg_window *hwnd) {
    if (!g_trust.der_len) return;
    ocg_plat_view_certificate(hwnd->sdl, g_trust.der, g_trust.der_len);
}

int ocg_workspaces_trust_load(const char *key, unsigned char fp[32]) {
    oca_store *st = oca_store_open(ocg_ui_store_path());
    if (!st) return 0;
    oca_store_set_secret(st, g_secret);
    int have = oca_store_load_pin(st, key, fp);
    oca_store_close(st);
    return have;
}

static void trust_save(const char *key, const unsigned char fp[32]) {
    oca_store *st = oca_store_open(ocg_ui_store_path());
    if (!st) return;
    oca_store_set_secret(st, g_secret);
    oca_store_save_pin(st, key, fp);
    oca_store_close(st);
}

void ocg_workspaces_cert_trust_run(ocg_window *hwnd) {
    unsigned char fp[32];
    if (oca_fingerprint_from_hex(g_trust.fp, fp) != 0) return;
    g_trust.answered = 1;
    if (g_trust.client) {
        if (g_trust.client != g_si_client && g_trust.client != ocg_ui_client()) return;
        oca_client_trust_cert(g_trust.client, g_trust.fp);
        return;
    }
    trust_save(g_trust.key, fp);
    /* Not from here: this runs inside the question's closing, which would then
     * close any question the step asks in turn. */
    (void)hwnd;
    { SDL_Event e; memset(&e, 0, sizeof e); e.type = g_app_evtype; e.user.code = OCG_APP_EV_TRUST_RESUME; SDL_PushEvent(&e); }
}

void ocg_workspaces_cert_trust_resume(ocg_window *hwnd) {
    int r = g_trust.resume;
    g_trust.resume = OCG_TRUST_NONE;
    if (ocg_ui_view() != OCG_VIEW_SIGNIN) return;
    if (r == OCG_TRUST_KNOWN)
        ocg_workspaces_signin_begin_known(hwnd, g_trust.ws, g_trust.user[0] ? g_trust.user : NULL);
    else if (r == OCG_TRUST_SUBMIT && g_si_step == 1)
        ocg_workspaces_signin_submit(hwnd);
}

/* An entry made when the token was filed under the resolved address and the book
 * under whatever was typed: both move to the key, once. */
static void ws_adopt(oca_store *s, const char *key, const char *typed) {
    if (typed && typed[0]) oca_store_adopt(s, key, typed);
}

int ocg_workspaces_have_stored_token(const char *ws) {
    const char *sp = ocg_ui_store_path();
    oca_store *s = sp ? oca_store_open(sp) : NULL;
    if (!s) return 0;
    oca_store_set_secret(s, g_secret);   /* the book + token live in the credential store */
    /* The token lives in the OS credential store, so this probe has to look
     * there too — without the secret attached, oca_store_load_session() correctly
     * reports "no persisted session" and we would show the sign-in screen to a
     * user who is still signed in. */
    oca_store_set_secret(s, g_secret);
    char key[288]; ocg_workspaces_ws_key(ws, key, sizeof key);
    ws_adopt(s, key, ws);
    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    int has = oca_store_load_session(s, key, tok, NULL, (uint64_t)ocg_ui_app_time() * 1000);
    oca_store_close(s);
    return has;
}

void ocg_workspaces_remember_workspace(const char *ws, const char *user) {
    const char *sp = ocg_ui_store_path();
    oca_store *s = sp ? oca_store_open(sp) : NULL;
    if (!s) return;
    oca_store_set_secret(s, g_secret);   /* the book + token live in the credential store */
    char key[288]; ocg_workspaces_ws_key(ws, key, sizeof key);
    ws_adopt(s, key, ws);
    /* The label is what the person typed; a reconnect from the book passes the key
     * itself, and NULL keeps the label already there. */
    oca_store_workspace_remember(s, key, strcmp(key, ws) ? ws : NULL, user, (uint64_t)ocg_ui_app_time() * 1000);
    oca_store_close(s);
}

void ocg_workspaces_moved_tick(const oca_model *m) {
    if (!m || !m->moved_to[0] || !g_cur_ws[0]) return;
    if (ocg_ui_view() == OCG_VIEW_SIGNIN) return;   /* g_cur_ws is the sign-in's then, not this model's */
    char old[288];
    ocg_workspaces_ws_key(g_cur_ws, old, sizeof old);
    if (!strcmp(old, m->moved_to)) return;
    /* The book: the net thread moved what was there when the address came, but
     * the sign-in writes its own entry, under what was typed, when it sees the
     * session -- after the move, as often as before it. */
    const char *sp = ocg_ui_store_path();
    oca_store *s = sp ? oca_store_open(sp) : NULL;
    if (s) {
        oca_store_set_secret(s, g_secret);
        ws_adopt(s, m->moved_to, g_cur_ws);
        oca_store_adopt(s, m->moved_to, old);
        oca_store_close(s);
    }
    int slot = ocg_workspaces_ws_find(g_cur_ws);
    if (slot >= 0) snprintf(g_wss[slot].ws, sizeof g_wss[slot].ws, "%s", m->moved_to);
    if (!strcmp(ocg_workspaces_remember_ws, g_cur_ws))
        snprintf(ocg_workspaces_remember_ws, sizeof ocg_workspaces_remember_ws, "%s", m->moved_to);
    snprintf(g_cur_ws, sizeof g_cur_ws, "%s", m->moved_to);
    /* Said, once: the model wrote it to its status line, which nothing shows. */
    char said[400];
    snprintf(said, sizeof said, "This workspace has moved to %s; it is used from now on.", m->moved_to);
    ocg_feedback_confirm(said);
}

void ocg_workspaces_remember_tick(const oca_model *m) {
    if (!ocg_workspaces_remember_ws[0] || !m || !m->authed) return;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id && m->users[i].name[0]) {
            ocg_workspaces_remember_workspace(ocg_workspaces_remember_ws, m->users[i].name);
            ocg_workspaces_remember_ws[0] = '\0';
            return;
        }
}

int ocg_workspaces_ws_unread_of(const oca_model *m) {
    if (!m) return 0;
    int total = 0;
    for (size_t c = 0; c < m->n_channels; c++) {
        int n = 0;
        oca_model_badge(m, &m->channels[c], &n, NULL);
        total += n;
    }
    total += (int)oca_model_thread_unread(m);
    return total;
}

void ocg_workspaces_osn_withdraw_read(void) {
    for (int i = 0; i < OCG_OSN_TRACK; i++) {
        if (!g_osn_track[i].raised) continue;
        int slot = (int)g_osn_track[i].ws;
        const oca_model *wm = (g_n_wss > 0) ? (slot < g_n_wss && g_wss[slot].client
                                              ? oca_client_model(g_wss[slot].client) : NULL)
                                           : ocg_ui_model();
        const oca_channel *c = wm ? oca_model_channel((oca_model *)wm, g_osn_track[i].cid) : NULL;
        if (c && c->unread > 0) continue;
        char tag[64], grp[64];
        snprintf(tag, sizeof tag, "c%llu", (unsigned long long)g_osn_track[i].cid);
        snprintf(grp, sizeof grp, "w%llu", (unsigned long long)g_osn_track[i].ws);
        ocp_osn_withdraw(tag, grp);
        g_osn_track[i].raised = 0;
    }
}

int ocg_workspaces_ws_any_unread(const oca_model *m) {
    for (size_t c = 0; m && c < m->n_channels; c++)
        if (!m->channels[c].muted && m->channels[c].unread > 0) return 1;
    return 0;
}

int ocg_workspaces_ws_unread_elsewhere(void) {
    int total = 0, any = 0;
    for (int i = 0; i < g_n_wss; i++) {
        if (i == ocg_composer_ws_active() || !g_wss[i].client) continue;
        total += ocg_workspaces_ws_unread_of(oca_client_model(g_wss[i].client));
        any |= ocg_workspaces_ws_any_unread(oca_client_model(g_wss[i].client));
    }
    return total ? total : any ? -1 : 0;        /* -1: unread, none of it about you -- a dot */
}

int ocg_workspaces_ws_find(const char *ws) {
    for (int i = 0; i < g_n_wss; i++)
        if (strcmp(g_wss[i].ws, ws) == 0) return i;
    return -1;
}

void ocg_workspaces_ws_register(void) {
    int slot = ocg_workspaces_ws_find(g_cur_ws);
    /* All eight open: the longest-open one behind closes, its sign-in kept, so
     * this one has a slot of its own. Without one it stayed in front unparked,
     * and the next switch filed it over another workspace's slot. */
    if (slot < 0 && g_n_wss >= OCG_WS_OPEN_MAX) {
        int old = -1;
        for (int k = 0; k < g_n_wss && old < 0; k++)
            if (k != ocg_composer_ws_active() && g_wss[k].client != ocg_ui_client()) old = k;
        if (old >= 0) {
            if (g_wss[old].client) {
                ocg_composer_dict_forget(g_wss[old].client); ocg_composer_ftray_forget(g_wss[old].client);
                oca_client_stop(g_wss[old].client);
            }
            for (int k = old; k + 1 < g_n_wss; k++) g_wss[k] = g_wss[k + 1];
            g_n_wss--;
            if (ocg_composer_ws_active() > old) ocg_composer_ws_active_set(ocg_composer_ws_active() - 1);
            g_n_notify_hw = 0;
        }
    }
    if (slot < 0 && g_n_wss < OCG_WS_OPEN_MAX) {
        slot = g_n_wss++;
        memset(&g_wss[slot], 0, sizeof g_wss[slot]);
        snprintf(g_wss[slot].ws, sizeof g_wss[slot].ws, "%s", g_cur_ws);
    }
    if (slot < 0) return;
    snprintf(g_wss[slot].cred, sizeof g_wss[slot].cred, "%s", g_cred);
    snprintf(g_wss[slot].host, sizeof g_wss[slot].host, "%s", ocg_ui_host());
    g_wss[slot].port = ocg_menu_port();
    g_wss[slot].client = ocg_ui_client();
    g_wss[slot].sel = 0; g_wss[slot].scroll = 0;
    g_wss[slot].post_auth = 0; g_wss[slot].n_backfilled = 0;
    ocg_composer_ws_active_set(slot);
}

int ocg_workspaces_ws_first_live(int except) {
    for (int i = 0; i < g_n_wss; i++)
        if (i != except && g_wss[i].client) return i;
    return -1;
}

void ocg_workspaces_ws_clear_session(const char *ws) {
    const char *sp = ocg_ui_store_path();
    oca_store *st = (sp && ws && ws[0]) ? oca_store_open(sp) : NULL;
    if (!st) return;
    oca_store_set_secret(st, g_secret);
    char key[288]; ocg_workspaces_ws_key(ws, key, sizeof key);
    oca_store_clear_session(st, key);
    oca_store_close(st);
}

void ocg_workspaces_ws_forget_begin(const char *ws) {
    /* Re-resolve from the address, never from a remembered index. */
    int slot = ocg_workspaces_ws_find(ws);
    int live = (slot >= 0 && g_wss[slot].client);
    if (live && slot == ocg_composer_ws_active()) {
        ocg_ui_close_overlays();
        oca_client_logout(ocg_ui_client(), OCW_LOGOUT_THIS);
        g_logging_out = 1;
        g_forget_after_logout = 1;      /* delete the entry once it lands */
        return;
    }
    if (live) {                     /* a background one: stop it here */
        ocg_composer_dict_forget(g_wss[slot].client); ocg_composer_ftray_forget(g_wss[slot].client);
        oca_client_stop(g_wss[slot].client);
        for (int k = slot; k + 1 < g_n_wss; k++) g_wss[k] = g_wss[k + 1];
        g_n_wss--;
        if (ocg_composer_ws_active() > slot) ocg_composer_ws_active_set(ocg_composer_ws_active() - 1);
        g_n_notify_hw = 0;
    }
    ocg_workspaces_ws_forget(ws);
    ocg_workspaces_sw_book_load();
}

/* Remove every remembered workspace from this device (the Workspaces dialog's
 * Remove all): each as Remove takes one, background ones first, the one on
 * screen last, since that one is forgotten once its sign-out lands. By address,
 * from a copy: each removal reloads the list. */
static void ws_forget_list(char (*ws)[256], int n) {
    int cur = -1;
    for (int i = 0; i < n; i++) {
        int slot = ocg_workspaces_ws_find(ws[i]);
        if (slot >= 0 && slot == ocg_composer_ws_active() && g_wss[slot].client) cur = i;
    }
    for (int i = 0; i < n; i++) if (i != cur) ocg_workspaces_ws_forget_begin(ws[i]);
    if (cur >= 0) ocg_workspaces_ws_forget_begin(ws[cur]);
}

void ocg_workspaces_ws_forget_all(void) {
    if (g_n_sw <= 0) return;
    char (*ws)[256] = malloc((size_t)g_n_sw * sizeof *ws);
    if (!ws) return;
    for (int i = 0; i < g_n_sw; i++) snprintf(ws[i], sizeof ws[0], "%s", g_sw[i].ws);
    ws_forget_list(ws, g_n_sw);
    free(ws);
}

void ocg_workspaces_ws_forget_set(void) {
    ocg_workspaces_wsp_stop();               /* what it checked is removed, or not to be */
    ws_forget_list(g_wsx, g_n_wsx);
    free(g_wsx); g_wsx = NULL; g_n_wsx = 0;
}

/* Room for `n` addresses in wsx, emptied. 0 when there is none. */
static int wsx_reset(int n) {
    free(g_wsx); g_wsx = NULL; g_n_wsx = 0;
    if (n <= 0) return 1;
    g_wsx = malloc((size_t)n * sizeof *g_wsx);
    return g_wsx != NULL;
}

/* Ask about the set in wsx, saying how many and naming each one. `why` is
 * what they have in common, between commas: ", not used since 3 May 2026,". */
static void wsx_ask(ocg_window *hwnd, const char *why) {
    char names[1500];
    size_t at = 0;
    int cur = 0;
    names[0] = '\0';
    for (int k = 0; k < g_n_wsx; k++) {
        const char *nm = g_wsx[k];
        for (int i = 0; i < g_n_sw; i++)
            if (!strcmp(g_sw[i].ws, g_wsx[k])) { if (g_sw[i].label[0]) nm = g_sw[i].label; break; }
        int slot = ocg_workspaces_ws_find(g_wsx[k]);
        if (slot >= 0 && slot == ocg_composer_ws_active() && g_wss[slot].client) cur = 1;
        /* Each name, while there is room for it and for the count of the rest. */
        size_t room = sizeof names - at;
        int w = room > 40 ? snprintf(names + at, room - 40, "%s%s", k ? ", " : "", nm) : -1;
        if (w < 0 || (size_t)w >= room - 40) {
            names[at] = '\0';
            snprintf(names + at, sizeof names - at, " and %d more", g_n_wsx - k);
            break;
        }
        at += (size_t)w;
    }
    char title[80], ok[32], body[2048];
    if (g_n_wsx == 1) {
        snprintf(title, sizeof title, "Remove 1 workspace?");
        snprintf(ok, sizeof ok, "Remove");
    } else {
        snprintf(title, sizeof title, "Remove %d workspaces?", g_n_wsx);
        snprintf(ok, sizeof ok, "Remove %d", g_n_wsx);
    }
    snprintf(body, sizeof body,
             "Remove %s%s from this device?\n\n%s.\n\n"
             "Each one's saved sign-in is deleted. You can add any of them again by "
             "entering its address.%s",
             g_n_wsx == 1 ? "this workspace" : "these workspaces", why, names,
             cur ? "\n\nYou are signed in to one of them; this signs you out first." : "");
    ocg_modal_confirm_open(hwnd, OCG_CONF_WS_FORGET_SET, 0, title, body, ok);
}

/* The day typed, as its local midnight; 0 with g_wsu_err saying why when it
 * is not one. */
static uint64_t wsu_day(void) {
    g_wsu_err = NULL;
    const char *t = ocg_field_wsu_edit() ? ocg_field_wsu_edit()->buf : "";
    if (!t[0]) { g_wsu_err = "Enter a day first."; return 0; }
    uint64_t day = ocg_ui_parse_day(t);
    if (!day) { g_wsu_err = "That is not a date OpenChime can read. Try 2026-05-03."; return 0; }
    if (day > (uint64_t)ocg_ui_app_time() * 1000) { g_wsu_err = "That day has not happened yet."; return 0; }
    return day;
}

/* How many remembered workspaces were last used before `day`. */
static int wsu_count(uint64_t day) {
    int n = 0;
    for (int i = 0; i < g_n_sw; i++) if (g_sw[i].last_used < day) n++;
    return n;
}

static int wsu_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (!ocg_ui_wsu_open()) return 0;
    if (key == OCG_KEY_RETURN) { ocg_ui_command(ocg_bars_main(), OCG_WSM_CMD_UNUSED_GO); return 1; }
    return 0;
}

static void wsu_changed(ocg_field *f) { (void)f; g_wsu_err = NULL; ocg_ui_invalidate(); }

void ocg_workspaces_wsu_open(ocg_window *hwnd) {
    static ocg_field fld;
    if (!ocg_field_wsu_edit()) {
        ocg_field_init(&fld, "Date (ex. 2026-05-03, or 3 May)", 0, 0);
        fld.key = wsu_key; fld.changed = wsu_changed; fld.maxlen = 47;
        ocg_field_wsu_edit_set(&fld);
    }
    ocg_field_set(ocg_field_wsu_edit(), "");
    g_wsu_err = NULL;
    ocg_ui_modal_enter(hwnd, ocg_ui_wsu_open_ref());
    ocg_field_show(ocg_field_wsu_edit(), 1);
    ocg_field_focus_set(ocg_field_wsu_edit());
}

void ocg_workspaces_draw_wsunused(ocg_gfx *rt, ocg_rectf body) {
    float x0 = body.left + OCG_UIS(4.0f), x1 = body.right - OCG_UIS(4.0f), y = body.top + OCG_UIS(2.0f);
    ocg_draw_text(rt, "Not used since", ocg_draw_meta(), ocg_draw_rf(x0 + OCG_UIS(2.0f), y, x1, y + OCG_SR_LABEL_H), OCG_COL_MUTED);
    y += OCG_SR_LABEL_H;
    ocg_rectf b = ocg_draw_rf(x0, y, x1, y + OCG_SR_FIELD_H);
    int focused = ocg_field_wsu_edit() && ocg_field_focus() == ocg_field_wsu_edit();
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, focused ? OCG_COL_ACCENT : OCG_COL_BORDER, focused ? 2.0f : 1.0f);
    float ih = OCG_UIS(16.0f), iy = (b.top + b.bottom) / 2 - ih / 2;
    ocg_draw_lucide(rt, OCP_ICON_CALENDAR, ocg_draw_rf(b.left + OCG_UIS(11.0f), iy, b.left + OCG_UIS(11.0f) + ih, iy + ih), OCG_COL_MUTED);
    g_wsu_erect = ocg_draw_rf(b.left + OCG_UIS(34.0f), b.top, b.right, b.bottom);
    if (ocg_field_wsu_edit()) ocg_field_draw(rt, ocg_field_wsu_edit(), ocg_draw_rf(g_wsu_erect.left + 2, b.top, b.right - 10, b.bottom), OCG_COL_TEXT);
    y = b.bottom + OCG_UIS(10.0f);
    ocg_rectf line = ocg_draw_rf(x0 + OCG_UIS(2.0f), y, x1, body.bottom);
    if (g_wsu_err) { ocg_draw_text(rt, g_wsu_err, ocg_draw_meta_w(), line, OCG_COL_DANGER); return; }
    char t[160];
    uint64_t day = ocg_field_wsu_edit() && ocg_field_wsu_edit()->buf[0] ? ocg_ui_parse_day(ocg_field_wsu_edit()->buf) : 0;
    if (day) snprintf(t, sizeof t, "%d of the %d remembered workspaces were last used before that day.",
                      wsu_count(day), g_n_sw);
    else     snprintf(t, sizeof t, "Every workspace last used before that day is removed, once you confirm.");
    ocg_draw_text(rt, t, ocg_draw_meta_w(), line, OCG_COL_MUTED);
}

void ocg_workspaces_wsu_continue(ocg_window *hwnd) {
    if (!ocg_ui_wsu_open()) return;
    uint64_t day = wsu_day();
    if (!day) { ocg_ui_invalidate(); return; }
    ocg_workspaces_sw_book_load();
    int n = wsu_count(day);
    if (n == 0) { g_wsu_err = "No remembered workspace was last used before that day."; ocg_ui_invalidate(); return; }
    if (!wsx_reset(n)) return;
    for (int i = 0; i < g_n_sw; i++)
        if (g_sw[i].last_used < day) snprintf(g_wsx[g_n_wsx++], sizeof g_wsx[0], "%s", g_sw[i].ws);
    char why[96] = ", not used since that day,";
    time_t tt = (time_t)(day / 1000); struct tm tv;
    if (ocs_localtime_r(&tt, &tv)) {
        char d[48];
        strftime(d, sizeof d, "%B %Y", &tv);
        snprintf(why, sizeof why, ", not used since %d %s,", tv.tm_mday, d);
    }
    /* This dialog gives way to the confirmation, which goes back to the
     * Workspaces dialog under it. */
    ocg_ui_wsu_open_set(0);
    if (ocg_field_wsu_edit()) ocg_field_show(ocg_field_wsu_edit(), 0);
    ocg_field_focus_set(NULL);
    wsx_ask(hwnd, why);
}

int ocg_workspaces_wsp_on(void) { return g_wsp.on; }

int ocg_workspaces_wsp_checking(void) {
    int n = 0;
    for (int k = 0; g_wsp.on && k < g_wsp.n; k++) n += g_wsp.it[k].state == OCG_WSP_CHECKING;
    return n;
}

/* The check given up: every lookup let go, the rows as they were. */
void ocg_workspaces_wsp_stop(void) {
    for (int k = 0; k < g_wsp.n; k++) { oca_lookup_end(g_wsp.it[k].l); g_wsp.it[k].l = NULL; }
    free(g_wsp.it); g_wsp.it = NULL; g_wsp.n = 0;
    g_wsp.on = 0;
}

static wsp_item *wsp_find(const char *ws) {
    for (int k = 0; ws && k < g_wsp.n; k++) if (!strcmp(g_wsp.it[k].ws, ws)) return &g_wsp.it[k];
    return NULL;
}

int ocg_workspaces_wsp_state(const char *ws) {
    const wsp_item *it = g_wsp.on ? wsp_find(ws) : NULL;
    return it ? it->state : -1;
}

int ocg_workspaces_wsp_picked(const char *ws) {
    const wsp_item *it = g_wsp.on ? wsp_find(ws) : NULL;
    return it && it->picked;
}

void ocg_workspaces_wsp_pick(const char *ws) {
    wsp_item *it = g_wsp.on ? wsp_find(ws) : NULL;
    if (it) it->picked = !it->picked;
    ocg_ui_invalidate();
}

int ocg_workspaces_wsp_n_picked(void) {
    int n = 0;
    for (int k = 0; g_wsp.on && k < g_wsp.n; k++) n += g_wsp.it[k].picked;
    return n;
}

void ocg_workspaces_wsp_start(void) {
    if (ocg_workspaces_wsp_on()) return;
    ocg_workspaces_sw_book_load();
    free(g_wsp.it); g_wsp.it = NULL; g_wsp.n = 0;
    if (g_n_sw > 0) g_wsp.it = calloc((size_t)g_n_sw, sizeof *g_wsp.it);
    if (g_n_sw > 0 && !g_wsp.it) return;
    for (int i = 0; i < g_n_sw; i++) {
        /* One connected now has answered. */
        int slot = ocg_workspaces_ws_find(g_sw[i].ws);
        oca_client *c = slot < 0 ? NULL : slot == ocg_composer_ws_active() && ocg_ui_client() ? ocg_ui_client() : g_wss[slot].client;
        const oca_model *wm = c ? oca_client_model(c) : NULL;
        if (wm && wm->connected) continue;
        wsp_item *it = &g_wsp.it[g_wsp.n++];
        snprintf(it->ws, sizeof it->ws, "%s", g_sw[i].ws);
        it->have_fp = ocg_workspaces_trust_load(it->ws, it->fp);
        it->l = oca_lookup_start(it->ws, 1, it->have_fp ? it->fp : NULL);
        it->state = it->l ? OCG_WSP_CHECKING : OCG_WSP_GONE;
        it->picked = !it->l;
    }
    if (g_wsp.n == 0) { ocg_feedback_confirm("Every remembered workspace is connected."); return; }
    g_wsp.on = 1;
    ocg_workspaces_wsp_tick(ocg_bars_main());
    ocg_ui_invalidate();
}

/* Remove N: the picked ones, to be confirmed. Said as not reachable when every
 * one of them is; any still checking, or that answered, was the person's pick. */
void ocg_workspaces_wsp_remove(ocg_window *hwnd) {
    int n = ocg_workspaces_wsp_n_picked(), gone = 0;
    if (n == 0 || !wsx_reset(n)) return;
    for (int k = 0; k < g_wsp.n; k++)
        if (g_wsp.it[k].picked) {
            snprintf(g_wsx[g_n_wsx++], sizeof g_wsx[0], "%s", g_wsp.it[k].ws);
            gone += g_wsp.it[k].state == OCG_WSP_GONE;
        }
    wsx_ask(hwnd, gone == n ? ", which could not be reached," : "");
}

void ocg_workspaces_wsp_tick(ocg_window *hwnd) {
    (void)hwnd;
    if (!g_wsp.on) return;
    /* The dialog closed, and not for the question about removing them: given up. */
    if (!ocg_ui_wsmgr_open() && !ocg_ui_confirm_open()) { ocg_workspaces_wsp_stop(); ocg_ui_invalidate(); return; }
    int checking = 0, gone = 0, changed = 0;
    for (int k = 0; k < g_wsp.n; k++) {
        wsp_item *it = &g_wsp.it[k];
        if (it->state == OCG_WSP_CHECKING) {
            const oca_lookup_result *r = oca_lookup_done(it->l);
            if (!r) { checking++; continue; }
            it->state = r->status == OCA_RESOLVE_OK && r->n != OCA_PROBE_UNREACHABLE ? OCG_WSP_ANSWERED : OCG_WSP_GONE;
            if (it->state == OCG_WSP_GONE) it->picked = 1;
            oca_lookup_end(it->l);
            it->l = NULL;
            changed = 1;
        }
        gone += it->state == OCG_WSP_GONE;
    }
    if (changed) ocg_ui_invalidate();
    /* All of them there: nothing to remove, and the rows as they were. */
    if (!checking && !gone && !ocg_workspaces_wsp_n_picked()) {
        ocg_workspaces_wsp_stop();
        if (ocg_ui_wsmgr_open()) ocg_feedback_confirm("Every remembered workspace answered.");
        ocg_ui_invalidate();
    }
}

void ocg_workspaces_ws_forget(const char *ws) {
    const char *sp = ocg_ui_store_path();
    oca_store *st = (sp && ws && ws[0]) ? oca_store_open(sp) : NULL;
    if (!st) return;
    oca_store_set_secret(st, g_secret);
    /* One key holds all of it, so one delete forgets all of it — and anything an
     * older client left under what was typed goes with it. */
    char key[288]; ocg_workspaces_ws_key(ws, key, sizeof key);
    oca_store_workspace_forget(st, key);
    if (strcmp(key, ws) != 0) oca_store_workspace_forget(st, ws);
    oca_store_close(st);
}

void ocg_workspaces_ws_save_active(void) {
    if (ocg_composer_ws_active() < 0 || ocg_composer_ws_active() >= g_n_wss) return;
    if (ocg_ui_sel() && ocg_ui_client()) ocg_composer_draft_flush(ocg_ui_sel());
    ocg_wslot *w = &g_wss[ocg_composer_ws_active()];
    w->client = ocg_ui_client();
    w->sel = ocg_ui_sel(); w->scroll = ocg_history_scroll(); w->post_auth = g_post_auth;
    w->n_backfilled = ocg_ui_n_backfilled();
    for (int i = 0; i < ocg_ui_n_backfilled() && i < 64; i++) w->backfilled[i] = ocg_ui_backfilled()[i];
    /* Its own address only: a sign-in to another workspace sets the current
     * host and port to that one's while this stays in front, and parking this
     * one when that sign-in succeeds filed them here -- the manager showed the
     * new workspace's port on this one, and its calls looked for the relay there. */
    if (!strcmp(w->ws, g_cur_ws)) {
        snprintf(w->host, sizeof w->host, "%s", ocg_ui_host());
        w->port = ocg_menu_port();
    }
}

void ocg_workspaces_announce_current(void) {
    int i = ocg_composer_ws_active();
    if (i < 0 || i >= g_n_wss) return;
    char said[128], name[80];
    ocg_ui_ws_display_name(ocg_ui_model(), name, sizeof name);
    snprintf(said, sizeof said, "%s", name[0] ? name : g_wss[i].ws);
    ocg_a11y_announce(said);
}

int ocg_workspaces_ws_go(ocg_window *hwnd, int i) {
    if (i < 0 || i >= g_n_wss || i == ocg_composer_ws_active()) return i >= 0 && i < g_n_wss;
    ocg_workspaces_ws_save_active();
    ocg_ui_close_overlays();
    ocg_workspaces_ws_load(i);
    ocg_composer_layout_composer(hwnd);
    ocg_workspaces_announce_current();
    ocg_ui_invalidate();
    return 1;
}

void ocg_workspaces_ws_load(int i) {
    if (i < 0 || i >= g_n_wss) return;
    ocg_wslot *w = &g_wss[i];
    /* Used now: the book's last use moved, so the next start opens this one and
     * the switcher lists it first. Only a sign-in moved it, so the app reopened
     * on the workspace signed in to last, not the one in use. */
    {
        const char *sp = ocg_ui_store_path();
        oca_store *st = sp ? oca_store_open(sp) : NULL;
        if (st) {
            oca_store_set_secret(st, g_secret);
            oca_store_workspace_remember(st, w->ws, NULL, NULL, (uint64_t)ocg_ui_app_time() * 1000);
            oca_store_close(st);
        }
    }

    ocg_composer_ws_active_set(i);
    if (ocg_ui_client() != w->client) ocg_history_hist_reset();
    ocg_ui_client_set(w->client);
    ocg_ui_sel_set(w->sel); ocg_history_scroll_set(w->scroll); g_post_auth = w->post_auth;
    ocg_ui_n_backfilled_set(w->n_backfilled);
    for (int k = 0; k < w->n_backfilled && k < 64; k++) ocg_ui_backfilled()[k] = w->backfilled[k];
    snprintf(g_cur_ws, sizeof g_cur_ws, "%s", w->ws);
    snprintf(g_cred, sizeof g_cred, "%s", w->cred);
    snprintf(ocg_ui_host(), OCG_UI_HOST_CAP, "%s", w->host);
    ocg_menu_port_set(w->port);
    /* Cross-workspace leftovers: a selection, an edit or a toast from the other
     * workspace means nothing here. */
    ocg_msgtext_has_sel_set(0); ocg_composer_edit_msg_set(0); ocg_feedback_fb()->n = 0; g_err_seen[0] = '\0';
    ocg_ui_menu_set(OCG_MENU_NONE); ocg_ui_more_open_set(0); ocg_menu_submenu_close();
    /* And the composer shows THIS workspace's draft for its conversation, or
     * nothing — never the text left over from the one parked above. Restoring also
     * resets what the debounce last wrote, so it cannot re-send the old text
     * under this workspace's channel id. */
    if (ocg_ui_sel() && ocg_ui_client()) ocg_composer_draft_restore(ocg_ui_sel());
    else { ocg_composer_ed_clear(); ocg_composer_draft_sent_cid_set(0); ocg_composer_draft_sent()[0] = 0; ocg_composer_draft_dirty_set(0); }
}

static void boot_book_cb(void *ctx, const char *workspace, const char *label,
                         const char *username, uint64_t last) {
    (void)label; (void)username; (void)last;
    ws_book *b = ctx;
    if (!workspace || !workspace[0]) return;
    if (b->n == b->cap) {
        int cap = b->cap ? b->cap * 2 : 16;
        char (*ws)[256] = realloc(b->ws, (size_t)cap * sizeof *ws);
        if (!ws) return;
        b->ws = ws; b->cap = cap;
    }
    snprintf(b->ws[b->n++], 256, "%s", workspace);
}

int ocg_workspaces_connect_start(const char *ws, const char *cred) {
    /* Where it is named, until its server is found (ocg_workspaces_found_tick). */
    if (oca_resolve_domain(ws, oca_default_suffix(), ocg_ui_host(), OCG_UI_HOST_CAP) != 0) {
        snprintf(ocg_ui_host(), OCG_UI_HOST_CAP, "%s", "?");
        return 0;
    }
    ocg_menu_port_set(0);
    /* The workspace's identity from here on is its key: what the switcher lists,
     * what the slots compare, what the store files it under. */
    char key[288]; ocg_workspaces_ws_key(ws, key, sizeof key);
    snprintf(g_cur_ws, sizeof g_cur_ws, "%s", key);
    snprintf(g_cred, sizeof g_cred, "%s", cred);
    ocg_ui_client_set(oca_client_start_named(key, ws, ocg_ui_store_path(), g_secret, 1));

    ocg_workspaces_ws_register();

    /* Remember this workspace (and the username, where the credential names one) so the next
     * launch reconnects silently via the stored session token. */
    char user[128] = ""; const char *colon = strchr(cred, ':');
    if (colon && colon > cred) {
        size_t n = (size_t)(colon - cred); if (n >= sizeof user) n = sizeof user - 1;
        memcpy(user, cred, n); user[n] = 0;
    }
    ocg_workspaces_remember_workspace(ws, user[0] ? user : NULL);
    return 1;
}

void ocg_workspaces_boot_other_workspaces(const char *skip) {
    const char *sp = ocg_ui_store_path();
    oca_store *s = sp ? oca_store_open(sp) : NULL;
    if (!s) return;
    oca_store_set_secret(s, g_secret);
    ws_book b = { NULL, 0, 0 };
    oca_store_workspace_each(s, boot_book_cb, &b);
    oca_store_close(s);

    int keep = ocg_composer_ws_active();      /* -1 when nothing is up yet; ocg_workspaces_ws_load handles it */
    for (int i = 0; i < b.n && g_n_wss < OCG_WS_OPEN_MAX; i++) {
        if (skip && strcmp(b.ws[i], skip) == 0) continue;
        if (ocg_workspaces_ws_find(b.ws[i]) >= 0) continue;
        if (!ocg_workspaces_have_stored_token(b.ws[i])) continue;
        ocg_workspaces_ws_save_active();
        ocg_ui_client_set(NULL); ocg_ui_sel_set(0); ocg_history_scroll_set(0); g_post_auth = 0; ocg_prefs_read_set(0); ocg_ui_n_backfilled_set(0);
        ocg_workspaces_connect_start(b.ws[i], "");
    }
    free(b.ws);
    /* Back to the one the user last used: the extras are background. */
    ocg_workspaces_ws_save_active();
    if (keep >= 0) ocg_workspaces_ws_load(keep);
}

/* Close slot `i`, whose client is not the one in front. */
static void ws_close_behind(int i) {
    if (g_wss[i].client) {
        ocg_composer_dict_forget(g_wss[i].client); ocg_composer_ftray_forget(g_wss[i].client);
        oca_client_stop(g_wss[i].client);
    }
    for (int k = i; k + 1 < g_n_wss; k++) g_wss[k] = g_wss[k + 1];
    g_n_wss--;
    if (ocg_composer_ws_active() > i) ocg_composer_ws_active_set(ocg_composer_ws_active() - 1);
    g_n_notify_hw = 0;
}

void ocg_workspaces_found_tick(ocg_window *hwnd) {
    for (int i = 0; i < g_n_wss; i++) {
        const oca_model *m = g_wss[i].client ? oca_client_model(g_wss[i].client) : NULL;
        if (!m || m->finding) continue;
        int front = g_wss[i].client == ocg_ui_client();
        if (m->find_status != OCA_RESOLVE_OK) {
            if (!front) { ws_close_behind(i--); continue; }
            char ws[256], why[OCG_WORKSPACES_SI_ERR_CAP];
            snprintf(ws, sizeof ws, "%s", g_cur_ws);
            if (m->find_status == OCA_RESOLVE_BAD_METADATA)
                snprintf(why, sizeof why, "'%.150s' publishes discovery metadata that is not valid", ws);
            else
                snprintf(why, sizeof why, "'%.150s' not found: does not resolve in DNS", ws);
            ocg_workspaces_reset_session();
            int nxt = ocg_workspaces_ws_first_live(-1);
            if (nxt >= 0) {
                ocg_workspaces_ws_load(nxt);
                ocg_ui_view_set(OCG_VIEW_HOME);
                ocg_composer_layout_composer(hwnd);
            }
            ocg_workspaces_signin_begin(hwnd, ws, NULL);
            snprintf(ocg_workspaces_si_err(), OCG_WORKSPACES_SI_ERR_CAP, "%s", why);
            ocg_ui_invalidate();
            return;
        }
        if (!m->host[0] || (g_wss[i].port == m->port && !strcmp(g_wss[i].host, m->host))) continue;
        snprintf(g_wss[i].host, sizeof g_wss[i].host, "%s", m->host);
        g_wss[i].port = m->port;
        if (!front) continue;
        snprintf(ocg_ui_host(), OCG_UI_HOST_CAP, "%s", m->host);
        ocg_menu_port_set(m->port);
        ocg_ui_invalidate();
    }
}

/* This component's state, as the other components reach it. */
uint32_t ocg_workspaces_app_evtype(void) { return g_app_evtype; }
void     ocg_workspaces_app_evtype_set(uint32_t type) { g_app_evtype = type; }
ocp_secret *ocg_workspaces_secret(void) { return g_secret; }
void        ocg_workspaces_secret_set(ocp_secret *s) { g_secret = s; }
char *ocg_workspaces_cred(void) { return g_cred; }
char *ocg_workspaces_cur_ws(void) { return g_cur_ws; }
uint8_t ocg_workspaces_post_auth(void) { return g_post_auth; }
void    ocg_workspaces_post_auth_set(uint8_t done) { g_post_auth = done; }
ocg_wslot *ocg_workspaces_wss(void) { return g_wss; }
int  ocg_workspaces_n_wss(void) { return g_n_wss; }
void ocg_workspaces_n_wss_set(int n) { g_n_wss = n; }
int  ocg_workspaces_logging_out(void) { return g_logging_out; }
void ocg_workspaces_logging_out_set(int on) { g_logging_out = on; }
int  ocg_workspaces_forget_after_logout(void) { return g_forget_after_logout; }
void ocg_workspaces_forget_after_logout_set(int on) { g_forget_after_logout = on; }
ocg_sw_entry *ocg_workspaces_sw(void) { return g_sw; }
int ocg_workspaces_n_sw(void) { return g_n_sw; }
ocg_rectf ocg_workspaces_wsu_erect(void) { return g_wsu_erect; }
char *ocg_workspaces_err_seen(void) { return g_err_seen; }
int  ocg_workspaces_n_notify_hw(void) { return g_n_notify_hw; }
void ocg_workspaces_n_notify_hw_set(int n) { g_n_notify_hw = n; }
ocg_osn_track *ocg_workspaces_osn_track(void) { return g_osn_track; }
int  ocg_workspaces_si_step(void) { return g_si_step; }
void ocg_workspaces_si_step_set(int step) { g_si_step = step; }
oca_client *ocg_workspaces_si_client(void) { return g_si_client; }
void        ocg_workspaces_si_client_set(oca_client *c) { g_si_client = c; ocg_workspaces_si_cancel_forget(); }
ocg_trust *ocg_workspaces_trust(void) { return &g_trust; }
