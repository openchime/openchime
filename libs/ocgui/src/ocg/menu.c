/* Context menus and dropdowns: their items, layout, keyboard and submenus. */

#include "ocg/menu.h"
#include "ocg/draw.h"
#include "ocg/ui.h"

/* An item with a channel colour's swatch before its label (icon 1000 + colour). */
#define MI_SWATCH 1000

/* A label's row: 16 in from the panel's left, 12 short of its right, and a
 * submenu's chevron beside it -- the numbers ocg_menu_draw_menu draws with. */
#define MI_TEXT_L   16.0f

#define MI_TEXT_R   12.0f

#define MI_CHEVRON  20.0f

static const char *g_react_emo[6];

static int   g_n_quick;

static int        g_port;

static oca_sidebar_opts g_sb;          /* per-section sort/filter/collapse */

/* More than any menu holds: the longest are a message's with OCW_MAX_ATTACH
 * text files on it, and a channel's with every sidebar section made. */
enum { MI_MAX = 80 };
static struct ocg_menuitem g_mi[MI_MAX];

static int   g_n_mi;

static float g_x;   /* panel top-left + width */

static float g_y;

static float g_w;

static int   g_hover = -1;              /* hovered item index */

static int   g_headerblock;             /* draw the workspace header on top */

static uint64_t g_target;               /* what a context menu is about */

static uint64_t g_target2;             /* its channel, for a message */

static ocg_rectf g_emoji[8];         /* per-glyph hit-boxes in OCG_MK_EMOJIROW */

static int   g_n_menu_emoji;

static ocg_mirows g_mirows[MI_MAX];

/* A menu taller than the window stops at its edges and scrolls: how far down
 * its rows are, the most they can be, and where they show. */
static float g_scroll;

static float g_scroll_max;

static float g_view_top, g_view_bot;

static int   g_n_mirows;

static int   g_sub_open;                    /* 0 or SUBCMD_PAUSE */

static int   g_sub_hover = -1;              /* the flyout row the keyboard is on */

static float g_sub_anchor_top;              /* the parent row's top */

static ocg_rectf g_sub_panel;

static ocg_subrows g_subrows[8];

static int   g_n_subrows;

/* Move the highlight through an open menu, skipping what cannot be chosen
 * (sections, separators, the profile popover's identity header). `d` is +1 or -1;
 * from nothing highlighted, +1 lands on the first choosable item and -1 on the
 * last. Returns 0 when the menu holds nothing to choose. */
static int menu_pickable(int i) {
    if (i < 0 || i >= g_n_mi) return 0;
    int k = g_mi[i].kind;
    return k == OCG_MK_ITEM || k == OCG_MK_SUB || k == OCG_MK_STATUSROW || k == OCG_MK_EMOJIROW;
}

/* Scroll until row `i` is in view, for the keyboard. */
static void menu_show(int i) {
    if (g_scroll_max <= 0) return;
    float top = 0, view = g_view_bot - g_view_top;
    for (int k = 0; k < i; k++) top += ocg_menu_item_h(g_mi[k].kind);
    float bot = top + ocg_menu_item_h(g_mi[i].kind);
    if (top < g_scroll) g_scroll = top;
    if (bot > g_scroll + view) g_scroll = bot - view;
}

int ocg_menu_scroll_by(float dy) {
    if (!ocg_ui_menu() || g_scroll_max <= 0) return 0;
    g_scroll += dy;
    if (g_scroll > g_scroll_max) g_scroll = g_scroll_max;
    if (g_scroll < 0) g_scroll = 0;
    ocg_menu_submenu_close();
    g_hover = -1;
    return 1;
}

int ocg_menu_in_view(float y) { return y >= g_view_top && y < g_view_bot; }

int ocg_menu_move(int d) {
    int i = g_hover;
    for (int n = 0; n < g_n_mi; n++) {
        i = (i < 0) ? (d > 0 ? 0 : g_n_mi - 1) : i + d;
        if (i < 0) i = g_n_mi - 1;
        if (i >= g_n_mi) i = 0;
        if (menu_pickable(i)) { g_hover = i; menu_show(i); return 1; }
    }
    return 0;
}

int ocg_menu_about(int kind, uint64_t target) {
    return ocg_ui_menu() == kind && g_target == target;
}

void ocg_menu_show_channel_menu(ocg_window *hwnd, const oca_model *m, uint64_t cid, float cx, float cy) {
    const oca_channel *c = oca_model_channel((oca_model *)m, cid);
    if (!c) return;
    g_n_mi = 0;
    if (!c->joined && c->is_public) {
        OCG_MI_ITEM(1, "Join channel");
    } else {
        OCG_MI_ITEM(30, oca_sidebar_is_starred(&g_sb, cid) ? "Remove from Starred"
                                                      : "Add to Starred");
        if (c->muted && c->muted_until_ms) {   /* a timed mute says when it ends (REQ-137) */
            char ul[64], when[40] = "";
            time_t tt = (time_t)(c->muted_until_ms / 1000); struct tm tv;
            if (ocs_localtime_r(&tt, &tv)) strftime(when, sizeof when, ocg_ui_pref_time24() ? "%a %H:%M" : "%a %I:%M %p", &tv);
            snprintf(ul, sizeof ul, "Unmute (muted until %s)", when[0] ? when : "later");
            OCG_MI_ITEM(31, ul);
        } else {
            OCG_MI_ITEM(31, c->muted ? "Unmute" : "Mute\xE2\x80\xA6");
        }
        /* Your own sidebar sections: into one, or
         * back out of the one it is in. The handler was there and nothing
         * offered it, so a section could be made and never filled. */
        {
            int cur = oca_sidebar_section_of(&g_sb, cid);
            char sl[64];
            for (int i = 0; i < g_sb.n_custom && i < (int)OCA_SB_CUSTOM_MAX; i++) {
                if (i == cur) continue;
                snprintf(sl, sizeof sl, "Move to %s", g_sb.custom[i].name);
                OCG_MI_ITEM(300 + i, sl);
            }
            if (cur >= 0) {
                snprintf(sl, sizeof sl, "Remove from %s", g_sb.custom[cur].name);
                OCG_MI_ITEM(299, sl);
            }
        }
        if (c->kind != OCW_CHANNEL_KIND_DM) OCG_MI_ITEM(90, "Channel properties\xE2\x80\xA6");
        /* A DM with an app's bot: its Home tab (APPS.md §7.2). */
        for (size_t u = 0; c->kind == OCW_CHANNEL_KIND_DM && !c->n_peers && u < m->n_users; u++)
            if (m->users[u].user_id == c->peer_id && m->users[u].bot) { OCG_MI_ITEM(94, "App Home"); break; }
        if (c->kind != OCW_CHANNEL_KIND_DM) OCG_MI_ITEM(50, "Colour\xE2\x80\xA6");
        OCG_MI_ITEM(2, "Mark as read");
        OCG_MI_ITEM(93, "Open in split");   /* beside the conversation open now */
        /* Out of my search, or back in (REQ-081). */
        OCG_MI_ITEM(77, oca_model_search_excluded(m, cid) ? "Include in search" : "Exclude from search");
        OCG_MI_ITEM(40, "Jump to date");
        /* Apps' global shortcuts here (APPS.md §6); asked for once. */
        if (!c->e2e && c->joined) {
            if (!(m->app_cmds_have && m->app_cmds_channel == cid)) oca_client_app_commands(ocg_ui_client(), cid);
            for (size_t i = 0; m->app_cmds_have && m->app_cmds_channel == cid && i < m->n_app_cmds && i < OCW_APP_COMMANDS_MAX; i++) {
                if (m->app_cmds[i].kind != OCW_APP_RUN_GLOBAL) continue;
                char sl[72];
                snprintf(sl, sizeof sl, "%.40s (%.24s)", m->app_cmds[i].name, m->app_cmds[i].app_name);
                OCG_MI_ITEM(600 + (int)i, sl);
            }
        }
        if (oca_model_summarize_available(m)) OCG_MI_ITEM(23, "Summarize");   /* REQ-310 */
        if (oca_model_summarize_available(m) && c->kind != OCW_CHANNEL_KIND_DM && c->joined)
            OCG_MI_ITEM(92, oca_model_recap_has(m, cid) ? "Remove from my daily recap" : "Add to my daily recap");
        /* Notification levels FLATTENED out of a submenu, with the current
         * one ticked — the same reasoning as the member role: the useful part of a
         * three-way choice is seeing which one is set. */
        OCG_MI_SECTION("NOTIFICATIONS");
        char lbl[48];
        snprintf(lbl, sizeof lbl, "%sAll messages",
                 c->notify_level == OCW_NOTIFY_ALL ? "\xE2\x9C\x93 " : "    ");
        OCG_MI_ITEM(20, lbl);
        snprintf(lbl, sizeof lbl, "%sMentions only",
                 c->notify_level == OCW_NOTIFY_MENTIONS ? "\xE2\x9C\x93 " : "    ");
        OCG_MI_ITEM(21, lbl);
        snprintf(lbl, sizeof lbl, "%sNothing",
                 c->notify_level == OCW_NOTIFY_NONE ? "\xE2\x9C\x93 " : "    ");
        OCG_MI_ITEM(22, lbl);
        /* Every thread in it followed (REQ-282), ticked when on. Not in an
         * encrypted DM, whose replies the daemon cannot weigh. */
        if (!c->e2e) {
            snprintf(lbl, sizeof lbl, "%sFollow all threads", c->follow_threads ? "\xE2\x9C\x93 " : "    ");
            OCG_MI_ITEM(24, lbl);
        }
        if (c->kind != OCW_CHANNEL_KIND_DM) {
            OCG_MI_SEP();
            /* both frames had always existed on the wire and reached no
             * client, so a private channel could be created but never populated. */
            OCG_MI_ITEM(6, "Add someone");
            OCG_MI_ITEM(7, "Remove someone");
            /* Groups (REQ-309): a group's people are in the channel through it. */
            OCG_MI_ITEM(8, "Add a group");
            if (c->n_groups) OCG_MI_ITEM(9, "Remove a group");
            OCG_MI_SEP();
            OCG_MI_ITEM(4, "Webhooks");
            OCG_MI_ITEM(5, "Create webhook");
            /* In through a group, a leave would change nothing -- the daemon
             * refuses it -- so say why instead, with Mute above as the way to
             * quiet it. */
            uint64_t via = oca_model_via_group(m, cid, m->user_id);
            const oca_group_view *vg = via ? oca_model_group(m, via) : NULL;
            if (vg) {
                char why[72];
                snprintf(why, sizeof why, "IN THROUGH @%.40s: MUTE INSTEAD", vg->handle);
                OCG_MI_SECTION(why);
            } else {
                OCG_MI_ITEM_D(3, "Leave channel");
            }
        } else if (!c->e2e) {
            /* A DM or group DM: out of the sidebar until a message comes or it
             * is opened; and, with someone else in it, everyone agreeing, a
             * private channel. */
            OCG_MI_SEP();
            if ((c->n_peers || c->peer_id != m->user_id) && !c->dmc_proposer)
                OCG_MI_ITEM(79, "Turn into a channel\xE2\x80\xA6");
            if (oca_model_dm_room(m, c)) OCG_MI_ITEM(6, "Add people\xE2\x80\xA6");
            OCG_MI_ITEM(78, "Close conversation");
            if (c->n_peers > 2) OCG_MI_ITEM_D(3, "Leave conversation");      /* a group message (REQ-056) */
        }
    }
    ocg_ui_menu_set(OCG_MENU_CHANNEL); g_headerblock = 0; g_hover = -1; g_w = 244;
    g_target = cid; g_target2 = 0;
    g_x = cx; g_y = cy;
    {
        float h = 12; for (int i = 0; i < g_n_mi; i++) h += ocg_menu_item_h(g_mi[i].kind);
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
        if (g_y + h > H - 8) g_y = H - 8 - h;
        if (g_y < 8) g_y = 8;
        if (g_x + g_w > W - 8) g_x = W - 8 - g_w;
    }
}

float ocg_menu_total_height(void) {
    float t = 12 + (g_headerblock ? 66 : 0);
    for (int i = 0; i < g_n_mi; i++) t += ocg_menu_item_h(g_mi[i].kind);
    return t;
}

void ocg_menu_mi_add(int kind, int cmd, const char *label, int danger) {
    if (g_n_mi >= (int)(sizeof g_mi / sizeof g_mi[0])) return;
    if (g_n_mi == 0) g_scroll = g_scroll_max = 0;   /* a new menu starts at its top */
    struct ocg_menuitem *it = &g_mi[g_n_mi++];
    it->kind = kind; it->cmd = cmd; it->icon = -1; it->danger = danger;
    it->label[0] = 0;
    if (label) snprintf(it->label, sizeof it->label, "%s", label);
}

void ocg_menu_mi_swatch(int cmd, const char *label, int color) {
    ocg_menu_mi_add(OCG_MK_ITEM, cmd, label, 0);
    if (g_n_mi) g_mi[g_n_mi - 1].icon = MI_SWATCH + color;
}

float ocg_menu_item_h(int kind) {
    return kind == OCG_MK_ITEM ? 36.0f : kind == OCG_MK_SECTION ? 24.0f
         : kind == OCG_MK_EMOJIROW ? 40.0f
         : kind == OCG_MK_USERHEADER ? 64.0f
         : kind == OCG_MK_STATUSROW ? 46.0f
         : kind == OCG_MK_SUB ? 36.0f : 11.0f;
}

void ocg_menu_fit(float maxw) {
    float need = g_w;
    for (int i = 0; i < g_n_mi; i++) {
        float w = 0;
        if (g_mi[i].kind == OCG_MK_ITEM || g_mi[i].kind == OCG_MK_SUB)
            w = MI_TEXT_L + ocg_draw_text_width(g_mi[i].label, ocg_draw_ui()) + MI_TEXT_R +
                (g_mi[i].kind == OCG_MK_SUB ? MI_CHEVRON : 0.0f);
        else if (g_mi[i].kind == OCG_MK_SECTION)
            w = MI_TEXT_L + ocg_draw_text_width(g_mi[i].label, ocg_draw_meta()) + 10.0f;
        w = ceilf(w) + 1.0f;   /* a fraction short still trims the last glyph */
        if (w > need) need = w;
    }
    if (need > maxw) need = maxw;
    if (need > g_w) g_w = need;
}

void ocg_menu_draw_menu(ocg_gfx *rt, float H) {
    g_n_mirows = 0;
    if (!ocg_ui_menu()) return;
    const oca_model *m = ocg_ui_model();
    float pad = 6, x = g_x, y = g_y, w = g_w;
    float hh = g_headerblock ? 66.0f : 0.0f;
    float total = pad * 2 + hh;
    for (int i = 0; i < g_n_mi; i++) total += ocg_menu_item_h(g_mi[i].kind);
    g_scroll_max = total > H - 16 ? total - (H - 16) : 0;
    if (g_scroll > g_scroll_max) g_scroll = g_scroll_max;
    if (g_scroll_max > 0) { total = H - 16; y = g_y = 8; }
    ocg_rectf panel = ocg_draw_rf(x, y, x + w, y + total);
    ocg_draw_fill_round(rt, ocg_draw_rf(panel.left + 2, panel.top + 4, panel.right + 2, panel.bottom + 4), OCG_R_OVERLAY, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, panel, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, panel, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);

    float cy = y + pad;
    if (g_headerblock) {
        ocg_rectf av = ocg_draw_rf(x + 14, cy + 12, x + 50, cy + 48);   /* 36px, as the rail */
        ocg_draw_fill_round(rt, av, OCG_R_AVATAR_LG, OCG_COL_ACCENT);
        char nm[80]; ocg_ui_ws_display_name(m, nm, sizeof nm);
        if (!nm[0]) snprintf(nm, sizeof nm, "OpenChime");        /* never a blank row */
        /* Skip anything that is not a letter or digit, so a workspace typed as
         * ":8443" or "-acme" still yields a sensible initial. */
        char in0 = 'O';
        for (const char *p = nm; *p; p++) {
            if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9')) {
                in0 = (*p >= 'a' && *p <= 'z') ? (char)(*p - 32) : *p;
                break;
            }
        }
        char init[2] = { in0, 0 };
        ocg_draw_text(rt, init, ocg_draw_avatar(), av, OCG_COL_ON_ACCENT);
        /* Three rows, 18px apart and non-overlapping (they used to collide). */
        ocg_draw_text(rt, nm, ocg_draw_title(), ocg_draw_rf(x + 60, cy + 8, panel.right - 12, cy + 26), OCG_COL_TEXT);
        char hostline[288]; oca_hostport(ocg_ui_host(), g_port, hostline, sizeof hostline);
        ocg_draw_text(rt, hostline, ocg_draw_meta(), ocg_draw_rf(x + 60, cy + 26, panel.right - 12, cy + 43), OCG_COL_MUTED);
        char mode[64]; ocg_ui_ws_mode_line(m, mode, sizeof mode);
        ocg_draw_text(rt, mode, ocg_draw_meta(), ocg_draw_rf(x + 60, cy + 42, panel.right - 12, cy + 59), OCG_COL_FAINT);
        cy += hh;
        ocg_draw_fill(rt, ocg_draw_rf(x + 8, cy, panel.right - 8, cy + 1), OCG_COL_BORDER);
    }
    g_view_top = cy; g_view_bot = panel.bottom - pad;
    if (g_scroll_max > 0) {
        float view = g_view_bot - g_view_top, th = view * view / (view + g_scroll_max);
        float ty = g_view_top + (view - th) * (g_scroll / g_scroll_max);
        ocg_draw_fill_round(rt, ocg_draw_rf(panel.right - 5, ty, panel.right - 2, ty + th), OCG_R_PILL, OCG_COL_BORDER);
        ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(panel.left, g_view_top, panel.right, g_view_bot)));
        cy -= g_scroll;
    }
    for (int i = 0; i < g_n_mi; i++) {
        float ih = ocg_menu_item_h(g_mi[i].kind);
        if (g_mi[i].kind == OCG_MK_SEP) {
            ocg_draw_fill(rt, ocg_draw_rf(x + 10, cy + ih / 2, panel.right - 10, cy + ih / 2 + 1), OCG_COL_BORDER);
        } else if (g_mi[i].kind == OCG_MK_SECTION) {
            ocg_draw_text(rt, g_mi[i].label, ocg_draw_meta(), ocg_draw_rf(x + 16, cy + 5, panel.right - 10, cy + ih), OCG_COL_FAINT);
        } else if (g_mi[i].kind == OCG_MK_EMOJIROW) {
            /* The quick reactions, one row, each glyph its own target. Colour font
             * on, like the picker and the chips — the same character must not look
             * different in two places. */
            g_n_menu_emoji = 0;
            float ex = x + 12;
            for (int k = 0; k < g_n_quick && k < 8; k++) {
                ocg_rectf cell = ocg_draw_rf(ex, cy + 4, ex + 32, cy + 36);
                if (ocg_draw_in_rect(cell, ocg_draw_mouse_x(), ocg_draw_mouse_y()))
                    ocg_draw_fill_round(rt, cell, OCG_R_CONTROL, OCG_COL_HOVER);
                ocg_draw_emoji_fmt(rt, g_react_emo[k], cell, ocg_draw_emoji_s());
                {   /* Each quick reaction, as a control: pressed, it reacts at once. */
                    char aid[24], an[64];
                    snprintf(aid, sizeof aid, "menu.react.%d", k);
                    snprintf(an, sizeof an, "React with %s", g_react_emo[k]);
                    ocg_draw_control(aid, an, cell);
                }
                g_emoji[g_n_menu_emoji++] = cell;
                ex = cell.right + 2;
            }
        } else if (g_mi[i].kind == OCG_MK_USERHEADER) {
            /* The signed-in user: avatar with the LIVE presence dot and quiet-
             * hours badge (the rail's recipe, on the menu's surface), name and
             * a presence line. Display-only — "Profile" is a row below, and a
             * clickable header would be the same door twice. */
            ocg_rectf av = ocg_draw_rf(x + 14, cy + 10, x + 54, cy + 50);
            const char *nm = m ? oca_model_user_name(m, m->user_id) : "";
            ocg_draw_user_avatar(rt, m, m ? m->user_id : 0,
                             (nm && nm[0]) ? nm : "U", av, ocg_draw_avatar());
            uint8_t pres = m ? oca_model_presence_of(m, m->user_id) : 0;
            int snoozed = m ? oca_model_snoozed(m) : 0;
            ocg_draw_avatar_presence(rt, av,
                                 pres, OCG_COL_INPUT, snoozed);
            ocg_draw_text(rt, (nm && nm[0]) ? nm : "you", ocg_draw_ui_b(),
                      ocg_draw_rf(x + 62, cy + 12, panel.right - 12, cy + 32), OCG_COL_TEXT);
            char pl[48];
            snprintf(pl, sizeof pl, "%s%s",
                     pres == OCW_PRESENCE_ONLINE ? "Active" : "Away",
                     snoozed ? " \xC2\xB7 notifications paused" : "");
            ocg_draw_text(rt, pl, ocg_draw_meta(),
                      ocg_draw_rf(x + 62, cy + 32, panel.right - 12, cy + 50), OCG_COL_MUTED);
        } else if (g_mi[i].kind == OCG_MK_STATUSROW) {
            /* An input-look row, exactly the affordance the status dialog's own
             * ocg_field presents: emoji slot + the current status, or a smiley and
             * an invitation. Clicking it opens the dialog. */
            ocg_rectf box = ocg_draw_rf(x + 10, cy + 4, panel.right - 10, cy + 42);
            int hov = (g_hover == i);
            ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_BASE);
            ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, hov ? OCG_COL_ACCENT : OCG_COL_BORDER,
                         hov ? 1.5f : 1.0f);
            char se[24] = "", st[80] = "";
            if (m) for (size_t u = 0; u < m->n_users; u++)
                if (m->users[u].user_id == m->user_id) {
                    snprintf(se, sizeof se, "%s", m->users[u].status_emoji);
                    snprintf(st, sizeof st, "%s", m->users[u].status_text);
                    break;
                }
            ocg_rectf slot = ocg_draw_rf(box.left + 6, box.top + 6, box.left + 32, box.bottom - 6);
            if (se[0]) ocg_draw_emoji_glyph(rt, se, slot);
            else ocg_draw_lucide(rt, OCP_ICON_SMILE, ocg_draw_rf(slot.left + 2, slot.top + 2,
                                                   slot.right - 2, slot.bottom - 2),
                             OCG_COL_MUTED);
            ocg_draw_text(rt, st[0] ? st : "Update your status", ocg_draw_ui(),
                      ocg_draw_rf(box.left + 40, box.top, box.right - 8, box.bottom),
                      st[0] ? OCG_COL_TEXT : OCG_COL_FAINT);
            if (g_n_mirows < (int)(sizeof g_mirows / sizeof g_mirows[0])) {
                g_mirows[g_n_mirows].top = cy; g_mirows[g_n_mirows].bot = cy + ih;
                g_mirows[g_n_mirows].cmd = g_mi[i].cmd;
                g_mirows[g_n_mirows].kind = OCG_MK_STATUSROW;
                g_mirows[g_n_mirows].label = g_mi[i].label;
                g_n_mirows++;
            }
        } else {
            /* OCG_MK_ITEM and OCG_MK_SUB share the row body; SUB adds the chevron and
             * keeps its pill lit while its flyout is open. */
            int lit = (g_hover == i) ||
                      (g_mi[i].kind == OCG_MK_SUB && g_sub_open == g_mi[i].cmd);
            if (lit)
                ocg_draw_fill_round(rt, ocg_draw_rf(x + 5, cy + 2, panel.right - 5, cy + ih - 2), OCG_R_CONTROL, OCG_COL_HOVER);
            uint32_t col = g_mi[i].danger ? OCG_COL_DANGER : OCG_COL_TEXT;
            float lx = x + MI_TEXT_L;
            if (g_mi[i].icon >= MI_SWATCH) {          /* a channel colour's swatch */
                int sc = g_mi[i].icon - MI_SWATCH;
                float d = OCG_UIS(12.0f), my = cy + ih / 2;
                if (sc) ocg_draw_fill_round(rt, ocg_draw_rf(lx, my - d / 2, lx + d, my + d / 2), OCG_R_PILL, ocg_theme_chan_color(sc));
                else    ocg_draw_stroke_round(rt, ocg_draw_rf(lx, my - d / 2, lx + d, my + d / 2), OCG_R_PILL, OCG_COL_BORDER, 1.0f);
                lx += d + OCG_UIS(10.0f);
            }
            ocg_draw_text(rt, g_mi[i].label, ocg_draw_ui(), ocg_draw_rf(lx, cy, panel.right - MI_TEXT_R, cy + ih), col);
            if (g_mi[i].kind == OCG_MK_SUB) {
                ocg_draw_meta()->align = ST_ALIGN_RIGHT;
                ocg_draw_text(rt, "\xE2\x80\xBA", ocg_draw_meta(),
                          ocg_draw_rf(panel.right - 30, cy, panel.right - 14, cy + ih), OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            if (g_n_mirows < (int)(sizeof g_mirows / sizeof g_mirows[0])) {
                g_mirows[g_n_mirows].top = cy; g_mirows[g_n_mirows].bot = cy + ih;
                g_mirows[g_n_mirows].cmd = g_mi[i].cmd;
                g_mirows[g_n_mirows].kind = g_mi[i].kind;
                g_mirows[g_n_mirows].label = g_mi[i].label;
                g_n_mirows++;
            }
        }
        cy += ih;
    }
    if (g_scroll_max > 0) ocg_gfx_clip_pop(rt);
}

void ocg_menu_submenu_close(void) {
    g_sub_open = 0; g_n_subrows = 0; g_sub_hover = -1;
    g_sub_panel = ocg_draw_rf(0, 0, 0, 0);
}

void ocg_menu_draw_submenu(ocg_gfx *rt, float W, float H) {
    g_n_subrows = 0;
    if (!ocg_ui_menu() || !g_sub_open) { g_sub_panel = ocg_draw_rf(0, 0, 0, 0); return; }
    const oca_model *m = ocg_ui_model();
    struct subrow { int cmd; const char *label; } rows[8];
    int n = 0, sep_before = -1;
    if (m && oca_model_snoozed(m)) { rows[n].cmd = 57; rows[n].label = "Resume notifications"; n++; }
    rows[n].cmd = 58; rows[n].label = "For 30 minutes"; n++;
    rows[n].cmd = 59; rows[n].label = "For 1 hour"; n++;
    rows[n].cmd = 62; rows[n].label = "For 2 hours"; n++;
    rows[n].cmd = 63; rows[n].label = "Until tomorrow"; n++;
    rows[n].cmd = 64; rows[n].label = "Custom\xE2\x80\xA6"; n++;
    sep_before = n;
    rows[n].cmd = 50; rows[n].label = "Set a notification schedule"; n++;

    float w = 210.0f, rowh = 36.0f, pad = 6.0f;
    float total = pad * 2 + n * rowh + 11.0f;   /* + the one separator */
    float px = g_x + g_w - 4;
    float py = g_sub_anchor_top - pad;
    if (px + w > W - 8) px = g_x - w + 4;   /* flip left when cramped */
    if (py + total > H - 8) py = H - 8 - total;
    if (py < 8) py = 8;
    g_sub_panel = ocg_draw_rf(px, py, px + w, py + total);
    ocg_draw_fill_round(rt, ocg_draw_rf(px + 2, py + 4, px + w + 2, py + total + 4), OCG_R_OVERLAY, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, g_sub_panel, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_sub_panel, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
    float cy = py + pad;
    for (int i = 0; i < n; i++) {
        if (i == sep_before) {
            ocg_draw_fill(rt, ocg_draw_rf(px + 10, cy + 5, px + w - 10, cy + 6), OCG_COL_BORDER);
            cy += 11.0f;
        }
        ocg_rectf r = ocg_draw_rf(px, cy, px + w, cy + rowh);
        if (ocg_draw_in_rect(r, ocg_draw_mouse_x(), ocg_draw_mouse_y()) || g_sub_hover == i)
            ocg_draw_fill_round(rt, ocg_draw_rf(px + 5, cy + 2, px + w - 5, cy + rowh - 2), OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_text(rt, rows[i].label, ocg_draw_ui(), ocg_draw_rf(px + 16, cy, px + w - 12, cy + rowh), OCG_COL_TEXT);
        if (g_n_subrows < (int)(sizeof g_subrows / sizeof g_subrows[0])) {
            g_subrows[g_n_subrows].top = cy; g_subrows[g_n_subrows].bot = cy + rowh;
            g_subrows[g_n_subrows].cmd = rows[i].cmd;
            snprintf(g_subrows[g_n_subrows].label, sizeof g_subrows[0].label, "%s", rows[i].label);
            g_n_subrows++;
        }
        cy += rowh;
    }
}

void ocg_menu_sub_move(int d) {
    if (g_n_subrows <= 0) return;
    int i = g_sub_hover < 0 ? (d > 0 ? -1 : g_n_subrows) : g_sub_hover;
    i += d;
    if (i < 0) i = g_n_subrows - 1;
    if (i >= g_n_subrows) i = 0;
    g_sub_hover = i;
}

void ocg_menu_sub_open_from_keyboard(void) {
    if (g_hover < 0 || g_hover >= g_n_mi) return;
    int cmd = g_mi[g_hover].cmd;
    for (int i = 0; i < g_n_mirows; i++)
        if (g_mirows[i].cmd == cmd) { g_sub_anchor_top = g_mirows[i].top; break; }
    g_sub_open = cmd;
    g_sub_hover = 0;
}

/* The flyout of the row whose command is `cmd`, opened as hovering it opens it:
 * the way to it for anyone not using a mouse (REQ-290). */
void ocg_menu_sub_open_cmd(int cmd) {
    for (int i = 0; i < g_n_mirows; i++)
        if (g_mirows[i].cmd == cmd) { g_sub_anchor_top = g_mirows[i].top; break; }
    g_sub_open = cmd;
    g_sub_hover = 0;
}

/* This component's state, as the other components reach it. */
const char **ocg_menu_react_emo(void) { return g_react_emo; }
int   ocg_menu_n_quick(void) { return g_n_quick; }
void  ocg_menu_n_quick_set(int n) { g_n_quick = n; }
int        ocg_menu_port(void) { return g_port; }
void       ocg_menu_port_set(int port) { g_port = port; }
oca_sidebar_opts *ocg_menu_sb(void) { return &g_sb; }
const struct ocg_menuitem *ocg_menu_mi(void) { return g_mi; }
int   ocg_menu_n_mi(void) { return g_n_mi; }
void  ocg_menu_n_mi_set(int n) { g_n_mi = n; }
float ocg_menu_x(void) { return g_x; }
void  ocg_menu_x_set(float x) { g_x = x; }
float ocg_menu_y(void) { return g_y; }
void  ocg_menu_y_set(float y) { g_y = y; }
float ocg_menu_w(void) { return g_w; }
void  ocg_menu_w_set(float w) { g_w = w; }
int   ocg_menu_hover(void) { return g_hover; }
void  ocg_menu_hover_set(int item) { g_hover = item; }
void  ocg_menu_headerblock_set(int on) { g_headerblock = on; }
uint64_t ocg_menu_target(void) { return g_target; }
void     ocg_menu_target_set(uint64_t id) { g_target = id; }
uint64_t ocg_menu_target2(void) { return g_target2; }
void     ocg_menu_target2_set(uint64_t id) { g_target2 = id; }
const ocg_rectf *ocg_menu_emoji(void) { return g_emoji; }
int   ocg_menu_n_menu_emoji(void) { return g_n_menu_emoji; }
const ocg_mirows *ocg_menu_mirows(void) { return g_mirows; }
int   ocg_menu_n_mirows(void) { return g_n_mirows; }
int   ocg_menu_sub_open(void) { return g_sub_open; }
void  ocg_menu_sub_open_set(int cmd) { g_sub_open = cmd; }
int   ocg_menu_sub_hover(void) { return g_sub_hover; }
void  ocg_menu_sub_anchor_top_set(float y) { g_sub_anchor_top = y; }
ocg_rectf ocg_menu_sub_panel(void) { return g_sub_panel; }
const ocg_subrows *ocg_menu_subrows(void) { return g_subrows; }
int   ocg_menu_n_subrows(void) { return g_n_subrows; }

void ocg_menu_sb_save(void) {
    oca_client_save_sidebar(ocg_ui_client(), &g_sb);
}
