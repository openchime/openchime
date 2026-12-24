/* The rail and the sidebar: workspaces, sections, channels and DMs, their
 * menus and colours. */

#include "ocg/appviews.h"
#include "ocg/checklist.h"
#include "ocg/suggest.h"
#include "ocg/split.h"
#include "ocg/sidebar.h"
#include "ocg/chprops.h"
#include "ocg/admin.h"
#include "ocg/calls.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/header.h"
#include "ocg/jumpcal.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/shortcuts.h"
#include "ocg/status.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "ocg/workspaces.h"

typedef struct { int act, icon; const char *label; } more_entry;

/* A section's Filter/Sort menu (Slack's "Section settings"). Flat rather than
 * nested submenus: three sorts and three filters fit one panel, and a checkmark
 * shows the active choice — the very thing a submenu would hide a level down.
 * Commands encode as 200 + section*16 + slot so one dispatcher serves both. */
#define SEC_CMD(sec, slot) (200 + (sec) * 16 + (slot))

static ocg_rectf g_sb_unread_chip;        /* where it was drawn this frame; empty when not */

static float g_sb_scroll;

static float g_sb_content;

static float g_sb_view;

static int   g_sb_hover_sec = -1;     /* header hovered -> reveal its kebab */

static uint64_t g_sb_hover_cid;       /* conversation row under the pointer */

static ocg_rectf g_sb_kebab;

static int   g_sb_menu_sec = -1;

static ocg_dmrows g_dmrows[256];

static int g_n_dmrows;

static ocg_rectf g_dm_compose_btn;

static uint64_t        g_sb_live[16];       /* conversations the sidebar marked with a call going on */

/* The channel colours, in the order of oc_theme_chan_color. */
static const char *const g_chan_color_names[OCA_CHAN_COLOR_COUNT] = {
    "Blue", "Indigo", "Violet", "Pink", "Teal", "Cyan", "Slate", "Brown" };

static ocg_gui_chan_count g_lchan[64];

static int g_n_lchan;

static ocg_rectf g_lchan_rows[65];         /* [0] is "All channels" */

static int g_n_lchan_rows;

static ocg_shelf_rows g_shelf_rows[4];

static int g_n_shelf;

static int g_shelf_hover = -1;

static int g_await_webhook;     /* show the minted webhook token once it arrives */

static ocg_rectf g_ws_dot;            /* workspace connection dot */

static ocg_rectf g_ws_hdr_btn;        /* channel-column workspace header (opens ws menu) */

static ocg_rectf g_hdr_compose;               /* channel-column header compose button */

static int g_nav_hover = -100;          /* rail item under the cursor (act value) */

static ocg_navrows g_navrows[16];

static int g_n_navrows;

static float g_more_y;                   /* the More item's top, to anchor the flyout */

static more_entry g_more[8];

static int g_n_more;

static ocg_moreflyrows g_moreflyrows[8];

static int g_n_moreflyrows;

void ocg_sidebar_draw_dm_list(ocg_gfx *rt, const oca_model *m, float h) {
    float x0 = OCG_RAIL_W, x1 = OCG_RAIL_W + OCG_SIDEBAR_W;
    ocg_draw_sidebar_surface(rt, h);

    ocg_draw_text(rt, "Direct messages", ocg_draw_display(), ocg_draw_rf(x0 + 16, 0, x1 - 40, OCG_EMOJI_HEADER_H), OCG_COL_TEXT);
    g_dm_compose_btn = ocg_draw_rf(x1 - 36, 16, x1 - 12, 40);
    if (ocg_members_chrome_hover() == 6) ocg_draw_fill_round(rt, g_dm_compose_btn, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_lucide(rt, OCP_ICON_SQUARE_PEN, ocg_draw_rf(g_dm_compose_btn.left + 2, g_dm_compose_btn.top + 2,
                                           g_dm_compose_btn.right - 2, g_dm_compose_btn.bottom - 2),
                OCG_COL_MUTED);
    ocg_draw_control("dms.compose", "New message", g_dm_compose_btn);

    g_n_dmrows = 0;
    float y = OCG_EMOJI_HEADER_H + 6;
    int any = 0;
    /* Newest first: a DM list is ordered by when you last spoke, not by name. */
    for (;;) {
        const oca_channel *best = NULL;
        for (size_t i = 0; i < m->n_channels; i++) {
            const oca_channel *c = &m->channels[i];
            if (c->kind != OCW_CHANNEL_KIND_DM) continue;
            int taken = 0;
            for (int k = 0; k < g_n_dmrows; k++) if (g_dmrows[k].cid == c->channel_id) taken = 1;
            if (taken) continue;
            if (!best || c->last_message_at > best->last_message_at) best = c;
        }
        if (!best || y > h - 40) break;
        any = 1;

        ocg_rectf row = ocg_draw_rf(x0 + 6, y, x1 - 6, y + 52);
        if (ocg_dms_dm_hover() == best->channel_id || ocg_ui_sel() == best->channel_id)
            ocg_draw_fill_round(rt, row, OCG_R_CONTROL, ocg_ui_sel() == best->channel_id ? OCG_COL_SELECT : OCG_COL_HOVER);

        /* a GROUP DM has no single peer, so deriving the name from
         * `peer_id` produced the fallback "user" and the avatar colour for id 0 —
         * while the Home sidebar, which asks the core, titled the same
         * conversation "bob, carol". One renderer (`oca_model_dm_title`) answers
         * for both kinds, so the two views cannot disagree about what a
         * conversation is called. */
        int group = best->n_peers > 2;
        char title[96];
        oca_model_dm_title(m, best, title, sizeof title);
        const char *nm = title[0] ? title : "user";
        if (group) {
            /* A stack of people rather than one face: the row is about a set. */
            ocg_draw_group_avatar(rt, m, best, ocg_draw_rf(row.left + 9, y + 11, row.left + 39, y + 41));
        } else {
            ocg_rectf dav = ocg_draw_rf(row.left + 9, y + 11, row.left + 39, y + 41);
            ocg_draw_user_avatar(rt, m, best->peer_id, nm, dav, ocg_draw_ui());
            ocg_draw_avatar_presence(rt, dav,
                                 oca_model_presence_of(m, best->peer_id), OCG_COL_SIDEBAR,
                                 oca_model_dnd_of(m, best->peer_id));
        }

        int unread = best->unread > 0;
        char label[112];
        snprintf(label, sizeof label, "%s%s", nm,
                 (!group && best->peer_id == m->user_id) ? " (you)" : "");
        ocg_draw_text(rt, label, unread ? ocg_draw_ui_b() : ocg_draw_ui(),
                  ocg_draw_rf(row.left + 48, y + 5, row.right - 60, y + 25), OCG_COL_TEXT);

        char when[24];
        ocg_ui_rel_time(best->last_message_at, when, sizeof when);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, when, ocg_draw_meta(),
                  ocg_draw_baseline_align(ocg_draw_rf(row.left + 48, y + 5, row.right - 60, y + 25),
                                 ocg_draw_ui(), ocg_draw_meta(), row.left + 48, row.right - 10),
                  unread ? OCG_COL_ACCENT : OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        /* The preview, prefixed the way the reference does it so you can tell
         * whose turn it is at a glance. */
        char prev[160] = "";
        if (best->preview[0] && best->preview_action)
            /* An action names its actor, you included: "You: is away" and
             * "You is away" are both wrong (REQ-058). */
            oca_model_line(m, best->preview_author, NULL, 1, best->preview, prev, sizeof prev);
        else if (best->preview[0])
            snprintf(prev, sizeof prev, "%s%s",
                     best->preview_author == m->user_id ? "You: " : "", best->preview);
        ocg_draw_text(rt, prev[0] ? prev : "No messages yet", ocg_draw_meta(),
                  ocg_draw_rf(row.left + 48, y + 25, row.right - 10, y + 45),
                  unread ? OCG_COL_TEXT : OCG_COL_FAINT);

        if (g_n_dmrows < (int)(sizeof g_dmrows / sizeof g_dmrows[0])) {
            /* The row, reachable as Home's conversation rows are. */
            char aid[40], nm2[300];
            snprintf(aid, sizeof aid, "conv.%llu", (unsigned long long)best->channel_id);
            snprintf(nm2, sizeof nm2, "%s, %s", label, prev[0] ? prev : "No messages yet");
            ocg_draw_control(aid, nm2, row);
            g_dmrows[g_n_dmrows].r = row;
            g_dmrows[g_n_dmrows].cid = best->channel_id;
            g_n_dmrows++;
        }
        y += 56;
    }
    if (!any)
        ocg_draw_text(rt, "No conversations yet. Use the compose button.", ocg_draw_meta_w(),
                  ocg_draw_rf(x0 + 16, OCG_EMOJI_HEADER_H + 12, x1 - 16, OCG_EMOJI_HEADER_H + 60), OCG_COL_FAINT);
}

/* Which channels hold saved items, newest-saved first — the list arrives in that
 * order, so first-appearance order is already "most recently saved". Counted only
 * while showing everything, for the reason files_index() gives. */
static void later_index(const oca_model *m) {
    if (ocg_thread_later_chan()) return;
    g_n_lchan = 0;
    for (size_t i = 0; i < m->n_saved; i++) {
        uint64_t cid = m->saved[i].channel_id;
        if (!cid) continue;
        int at = -1;
        for (int j = 0; j < g_n_lchan; j++) if (g_lchan[j].id == cid) { at = j; break; }
        if (at < 0) {
            if (g_n_lchan >= (int)(sizeof g_lchan / sizeof g_lchan[0])) continue;
            at = g_n_lchan++;
            g_lchan[at].id = cid; g_lchan[at].n = 0;
        }
        g_lchan[at].n++;
    }
}

void ocg_sidebar_draw_later_sidebar(ocg_gfx *rt, const oca_model *m, float h) {
    later_index(m);
    ocg_files_draw_chan_column(rt, m, h, "Later", "All channels", OCP_ICON_BOOKMARK,
                     g_lchan, g_n_lchan, ocg_thread_later_chan(),
                     g_lchan_rows, &g_n_lchan_rows,
                     "Channels appear here once you save something in them.", NULL, 0);
}

void ocg_sidebar_draw_sidebar(ocg_gfx *rt, const oca_model *m, float h) {
    ocg_draw_sidebar_surface(rt, h);

    float x1 = OCG_RAIL_W + OCG_SIDEBAR_W - 12;
    /* Header: workspace name + chevron (opens the workspace menu), and ONE icon
     * button on the right — compose, which starts a new message, as the reference
     * product's does. There used to be a gear beside it that opened the very menu
     * the name opens, and compose opened the same New menu as the rail's (+):
     * two icons that looked distinct and did nothing distinct. Each destination
     * has one door in the visible chrome now. */
    /* Hit-box stays 24px for a comfortable click target, but the GLYPH is drawn
     * at 20px to match the rail — mixed icon sizes in one chrome read as a bug. */
    g_hdr_compose = ocg_draw_rf(x1 - 24, 16, x1, 40);
    ocg_rectf ci = ocg_draw_rf(g_hdr_compose.left + 2, g_hdr_compose.top + 2,
                        g_hdr_compose.right - 2, g_hdr_compose.bottom - 2);
    if (ocg_members_chrome_hover() == 2) ocg_draw_fill_round(rt, g_hdr_compose, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_lucide(rt, OCP_ICON_SQUARE_PEN, ci,
                ocg_members_chrome_hover() == 2 ? OCG_COL_TEXT : OCG_COL_MUTED);
    ocg_draw_control("sidebar.compose", "New message", g_hdr_compose);
    float hdr_lim = g_hdr_compose.left;     /* the name and its chrome stop here */
    g_ws_hdr_btn = ocg_draw_rf(OCG_RAIL_W, 0, hdr_lim - 4, OCG_EMOJI_HEADER_H);
    if (ocg_members_chrome_hover() == 3)
        ocg_draw_fill_round(rt, ocg_draw_rf(g_ws_hdr_btn.left + 8, 10, g_ws_hdr_btn.right, OCG_EMOJI_HEADER_H - 10), OCG_R_CONTROL, OCG_COL_HOVER);
    char wsname[80]; ocg_ui_ws_display_name(m, wsname, sizeof wsname);
    ocg_draw_control("sidebar.workspace", wsname, g_ws_hdr_btn);   /* opens the workspace menu */
    ocg_draw_text(rt, wsname, ocg_draw_display(), ocg_draw_rf(OCG_RAIL_W + 16, 0, hdr_lim - 22, OCG_EMOJI_HEADER_H), OCG_COL_TEXT);
    /* Chevron and connection dot both hug the NAME, in that order — the chevron
     * belongs to the name (it opens the workspace menu), and the dot is a status
     * on the workspace, so both travel with the text rather than sitting at the
     * far edge where they read as unrelated chrome. */
    {
        float nx  = OCG_RAIL_W + 16 + ocg_draw_text_width(wsname, ocg_draw_display());
        float lim = hdr_lim - 30;                      /* never crowd the compose button */
        if (nx > lim) nx = lim;
        ocg_draw_text(rt, "\xE2\x96\xBE", ocg_draw_meta(),
                  ocg_draw_baseline_align(ocg_draw_rf(OCG_RAIL_W + 16, 0, hdr_lim - 22, OCG_EMOJI_HEADER_H),
                                 ocg_draw_display(), ocg_draw_meta(), nx + 6, nx + 22),
                  OCG_COL_MUTED);

        float dx = nx + 22;
        if (dx > hdr_lim - 20) dx = hdr_lim - 20;
        int live = m->authed ? 1 : 0;
        ocg_draw_conn_dot(rt, dx + 5, OCG_EMOJI_HEADER_H / 2, 4.5f, live);
        /* Only a hit-box when it would DO something: a control that silently
         * does nothing is worse than no control. */
        g_ws_dot = live ? ocg_draw_rf(0, 0, 0, 0)
                        : ocg_draw_rf(dx - 4, OCG_EMOJI_HEADER_H / 2 - 12, dx + 14, OCG_EMOJI_HEADER_H / 2 + 12);
        /* A control while it is one, as the pointer finds it: it was a hit-box alone. */
        if (!live) ocg_draw_control("sidebar.reconnect", "Not connected: reconnect now", g_ws_dot);
    }

    /* "Find a conversation" box — a rounded container with a search glyph; the
     * drawn ocg_field (find) sits inside and live-filters the list. */
    /* The container and the ocg_field inside it are derived from the same
     * numbers (ocg_header_find_box()), because two hand-kept copies is how the white box
     * ended up floating half out of its own border at large text. */
    ocg_field_search_box_draw(rt, ocg_header_find_box(), OCG_COL_INPUT);
    ocg_draw_control("sidebar.find", "Find a conversation", ocg_header_find_box());
    if (ocg_field_find()) ocg_field_draw(rt, ocg_field_find(), ocg_field_search_text_box(ocg_header_find_box()), OCG_COL_TEXT);
    /* Unreads only: one chip, lit while on. Beside the find box because both
     * answer the same question — which conversations should this list show. */
    g_sb_unread_chip = ocg_header_unread_chip_box();
    ocg_draw_chip_r(rt, g_sb_unread_chip, "Unreads", ocg_menu_sb()->unreads_only);

    /* Rows come from the core (oca_model_sidebar): grouping, filtering, sorting
     * and collapse are decided there so both frontends agree. The DMs rail view
     * shows only that section; Home shows both. */
    oca_sidebar_opts o = (*ocg_menu_sb());
    snprintf(o.find, sizeof o.find, "%s", ocg_prefs_find_filter());
    o.keep_id = ocg_ui_sel();   /* unreads-only never hides the conversation you are in */
    if (ocg_ui_view() == OCG_VIEW_DMS) {
        o.collapsed[OCA_SB_CHANNELS] = 1;
        /* Starred holds channels as well as DMs, and the DMs view is only
         * about people — showing a starred #channel there would contradict the whole
         * reason that view exists. */
        o.collapsed[OCA_SB_STARRED] = 1;
        o.collapsed[OCA_SB_PINNED] = 1;    /* the workspace's pins are channels too */
    }
    /* Sized to what the model actually holds — a fixed 512 was a silent cap on
     * how many conversations could appear, which a busy workspace would hit
     * with no indication that rows were missing. Grown once and kept. */
    static oca_sidebar_row *rows;
    static size_t rows_cap;
    size_t need = m->n_channels + OCA_SB_SECTIONS + 2;
    if (need > rows_cap) {
        oca_sidebar_row *g = realloc(rows, need * sizeof *g);
        if (g) { rows = g; rows_cap = need; }
    }
    if (!rows) return;
    size_t nrows = oca_model_sidebar(m, &o, rows, rows_cap);

    float top = OCG_EMOJI_HEADER_H + 46, bot = h - ocg_calls_call_strip_h(m);
    float cl_h = ocg_checklist_h(m);   /* the setup checklist, at the foot (checklist.h) */
    float sg_h = cl_h > 0 ? 0 : ocg_suggest_h(m);   /* or the sections it could have (suggest.h) */
    bot -= cl_h + sg_h;
    /* The "Empty" placeholders occupy rows too, so they count toward the scrollable
     * height — otherwise the list is short by one row per empty section and the last
     * conversation is unreachable, which is the old unreachable-conversation bug all over again. */
    size_t nplace = 0;
    for (size_t ri = 0; ri < nrows; ri++)
        if (rows[ri].is_header && !oca_sb_collapsed_of(ocg_menu_sb(), rows[ri].section) &&
            (ri + 1 >= nrows || rows[ri + 1].is_header)) nplace++;
    g_sb_content = (float)(nrows + nplace) * OCG_ROW_H;

    float sx0 = OCG_RAIL_W + 8, sx1 = OCG_RAIL_W + OCG_SIDEBAR_W - 8;

    /* ---- the destinations shelf (REQ-228) ---------------------------------
     * Slack's Home sidebar opens with a short list of places — Threads,
     * Huddles, Drafts & sent, Directories — above Starred and the channel
     * list. Only one of those exists here today; it is drawn as a LIST rather
     * than as a special-cased row so the others join it when they are built,
     * instead of each arriving as its own exception. */
    {
        static const struct { int view; const char *label; int icon; } SHELF[] = {
            /* Threads first, as Slack orders it: it is the one people open every
             * day, and Drafts is the one they open when they remember. */
            { OCG_VIEW_THREADS, "Threads", OCP_ICON_DMS },
            { OCG_VIEW_DRAFTS, "Drafts, scheduled & sent", OCP_ICON_SQUARE_PEN },
            { OCG_VIEW_DIRECTORY, "People", OCP_ICON_USER },
        };
        float sy = top;
        for (size_t si = 0; si < sizeof SHELF / sizeof SHELF[0]; si++) {
            int on = (ocg_ui_view() == SHELF[si].view);
            /* Inset 2px exactly as a conversation row's selection is: two
             * highlight shapes in one column read as a defect, not a style. */
            ocg_rectf row = ocg_draw_rf(sx0, sy + 2, sx1, sy + OCG_ROW_H - 2);
            if (on) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_SELECT);
            else if (g_shelf_hover == (int)si) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
            /* Everything here scales with OCG_UIS and centres on OCG_ROW_H — raw
             * pixel offsets drifted at Large text and zoom (ARCH-97). */
            float ic = OCG_UIS(18.0f), iy = sy + (OCG_ROW_H - ic) / 2;
            ocg_draw_lucide(rt, SHELF[si].icon, ocg_draw_rf(sx0 + OCG_UIS(10), iy, sx0 + OCG_UIS(10) + ic, iy + ic),
                        on ? OCG_COL_TEXT : OCG_COL_MUTED);
            /* The badge is computed ONCE — its text, then the width the
             * label must leave for it — and drawn below with the same
             * numbers. It used to measure a reserve here and draw into a
             * different, fixed window there, which is how a wide count crowded
             * its own label. */
            char  badge[24] = "";
            float badge_w = 0;
            int   badge_warn = 0;
            if (SHELF[si].view == OCG_VIEW_THREADS) {
                uint32_t un = oca_model_thread_unread(m);
                if (un) { snprintf(badge, sizeof badge, "%u", un);
                          badge_w = ocg_draw_text_width(badge, ocg_draw_micro()) + OCG_UIS(14); }
            } else if (SHELF[si].view == OCG_VIEW_DRAFTS) {
                size_t nd = m->n_drafts, nf = oca_model_scheduled_failed(m);
                if (nd || nf) { badge_warn = nf != 0;
                                snprintf(badge, sizeof badge, "%s%zu", nf ? "\u26A0 " : "\u270E ", nd + nf);
                                badge_w = ocg_draw_text_width(badge, ocg_draw_meta()) + OCG_UIS(4); }
            }
            ocg_draw_text(rt, SHELF[si].label, on ? ocg_draw_ui_b() : ocg_draw_ui(),
                      ocg_draw_rf(sx0 + OCG_UIS(34), sy, sx1 - OCG_UIS(12) - (badge_w > 0 ? badge_w + OCG_UIS(8) : 0), sy + OCG_ROW_H),
                      on ? OCG_COL_TEXT : OCG_COL_MUTED);
            if (badge[0] && SHELF[si].view == OCG_VIEW_THREADS) {
                /* Unread REPLIES, the number the row exists to report — an
                 * accent pill, vertically centred whatever the text scale. */
                float ph = OCG_UIS(18.0f), py = sy + (OCG_ROW_H - ph) / 2;
                ocg_rectf pill = ocg_draw_rf(sx1 - OCG_UIS(12) - badge_w, py, sx1 - OCG_UIS(12), py + ph);
                ocg_draw_fill_round(rt, pill, ph / 2, OCG_COL_ACCENT);
                { int oa = ocg_draw_micro()->align;
                  ocg_draw_micro()->align = ST_ALIGN_CENTER;
                  ocg_draw_text(rt, badge, ocg_draw_micro(), pill, OCG_COL_ON_ACCENT);
                  ocg_draw_micro()->align = oa; }
            } else if (badge[0]) {
                /* Drafts waiting + anything that FAILED to send — drawn in
                 * the exact window the label reserved. */
                ocg_draw_meta()->align = ST_ALIGN_RIGHT;
                ocg_draw_text(rt, badge, ocg_draw_meta(),
                          ocg_draw_rf(sx1 - OCG_UIS(12) - badge_w, sy, sx1 - OCG_UIS(12), sy + OCG_ROW_H),
                          badge_warn ? OCG_COL_AWAY : OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            g_shelf_rows[si].top = sy; g_shelf_rows[si].bot = sy + OCG_ROW_H;
            g_shelf_rows[si].view = SHELF[si].view;
            sy += OCG_ROW_H;
        }
        g_n_shelf = (int)(sizeof SHELF / sizeof SHELF[0]);
        top = sy + 6;                      /* the conversation list starts below it */
        ocg_draw_fill(rt, ocg_draw_rf(sx0 + 6, sy + 2, sx1 - 6, sy + 3), OCG_COL_BORDER);
    }
    /* Calls (REQ-303): below the destinations, above the conversations -- the
     * calls going on now, and the ones you are asked to. */
    if (ocg_calls_section_h(m) > 0) {
        top = ocg_calls_draw_calls_section(rt, m, top, sx0, sx1);
        ocg_draw_fill(rt, ocg_draw_rf(sx0 + 6, top - 4, sx1 - 6, top - 3), OCG_COL_BORDER);
    }
    /* The view is what is left below the shelf and Calls: measured HERE, once
     * they have taken their rows. Measured at the sidebar's top it was too tall
     * by their height, so the scroll stopped that far short of the last
     * conversation. Clamped before drawing, so a resize or a collapse cannot
     * strand the list. */
    g_sb_view = bot - top;
    float maxscroll = g_sb_content > g_sb_view ? g_sb_content - g_sb_view : 0;
    if (g_sb_scroll > maxscroll) g_sb_scroll = maxscroll;
    if (g_sb_scroll < 0) g_sb_scroll = 0;
    float y = top - g_sb_scroll;
    ocg_shortcuts_n_rows_set(0);
    g_sb_kebab = ocg_draw_rf(0, 0, 0, 0);
    /* Rows scroll under the shelf and Calls, never over them: a row half past
     * the top is clipped, not drawn across "No calls". */
    ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(OCG_RAIL_W, top, OCG_RAIL_W + OCG_SIDEBAR_W, bot)));

    for (size_t ri = 0; ri < nrows; ri++) {
        const oca_sidebar_row *r = &rows[ri];
        float ry = y; y += OCG_ROW_H;
        if (ry + OCG_ROW_H < top || ry > bot) continue;          /* virtualized */

        if (r->is_header) {
            const char *chev = oca_sb_collapsed_of(ocg_menu_sb(), r->section) ? "\xE2\x96\xB8" : "\xE2\x96\xBE";
            ocg_draw_text(rt, chev, ocg_draw_meta(), ocg_draw_rf(sx0 + 6, ry, sx0 + 22, ry + OCG_ROW_H), OCG_COL_MUTED);
            ocg_draw_text(rt, r->label, ocg_draw_meta(), ocg_draw_rf(sx0 + 22, ry, sx1 - 30, ry + OCG_ROW_H), OCG_COL_FAINT);
            {   /* published, as a row is: pressed to collapse or expand */
                char aid[48], nm[96];
                snprintf(aid, sizeof aid, "sidebar.section.%d", r->section);
                snprintf(nm, sizeof nm, "%s, %s", r->label, oca_sb_collapsed_of(ocg_menu_sb(), r->section) ? "collapsed" : "expanded");
                ocg_draw_control(aid, nm, ocg_draw_rf(sx0 + 6, ry, sx1 - 30, ry + OCG_ROW_H));
            }
            /* A workspace folder has no menu: it is the operator's, collapsed by a click. */
            if ((g_sb_hover_sec == r->section || g_sb_menu_sec == r->section) && oca_sb_folder_index(r->section) < 0) {
                g_sb_kebab = ocg_draw_rf(sx1 - 26, ry + 4, sx1 - 6, ry + OCG_ROW_H - 4);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "\xE2\x8B\xAF", ocg_draw_meta(), g_sb_kebab, OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            /* An EXPANDED section with nothing under it says so. An open section that
             * looks identical to a collapsed one is a question the user has to answer
             * by clicking — and with a find filter active, "no matches here" and "you
             * have none of these" look the same without it.
             *
             * Asked of the BUILT list rather than of section_total: the total counts
             * what belongs in the section, and the filter is applied after it, so it
             * would call a section non-empty while showing nothing. */
            if (!oca_sb_collapsed_of(ocg_menu_sb(), r->section) &&
                (ri + 1 >= nrows || rows[ri + 1].is_header)) {
                float ey = y; y += OCG_ROW_H;         /* the placeholder occupies a row */
                if (!(ey + OCG_ROW_H < top || ey > bot))
                    ocg_draw_text(rt, o.find[0] ? "No matches"
                                  : (ocg_menu_sb()->unreads_only || oca_sb_filter_of(ocg_menu_sb(), r->section) == OCA_SB_FILTER_UNREAD)
                                    ? "All caught up" : "Empty", ocg_draw_meta_i(),
                              ocg_draw_rf(sx0 + 34, ey, sx1 - 12, ey + OCG_ROW_H), OCG_COL_FAINT);
            }
        } else {
            /* Selected means "this is what the main area is showing". The
             * conversation stays REMEMBERED while a pane (Drafts, New Message)
             * has the main area, but painting it selected then lit two rows at
             * once. */
            int selected = ((r->channel_id == ocg_ui_sel()) && ocg_ui_main_is_conversation()) || ocg_sidebar_sel_has(r->channel_id);
            /* MUTED (REQ-137): the row de-emphasises and its badge goes.
             * This is what makes mute different from notification level "none" —
             * level silences the notification, mute also stops the conversation
             * competing for attention in the list. The unread COUNT still exists
             * server-side; it is simply not shouted here. */
            const oca_channel *rc = oca_model_channel((oca_model *)m, r->channel_id);
            int muted = rc && rc->muted;
            int unread = (r->unread > 0) && !muted;
            /* Which fill this row has, decided ONCE and then both painted and
             * asked about. The faint inks below sit on whichever it is, and
             * FAINT clears 3:1 on the sidebar and on neither of the other two —
             * so a row's ink cannot be chosen without knowing its surface, and
             * a second place deciding it is a second place to get it wrong.
             * Hover is the cue the shelf rows two inches up already give; never
             * on the selected row, because SELECT already owns it. */
            int row_surface = selected ? OCG_TH_SELECT
                            : ((g_sb_hover_cid && r->channel_id == g_sb_hover_cid) ||
                               ocg_menu_about(OCG_MENU_CHANNEL, r->channel_id)) ? OCG_TH_HOVER
                            : OCG_TH_SIDEBAR;
            if (row_surface != OCG_TH_SIDEBAR)
                ocg_draw_fill_round(rt, ocg_draw_rf(sx0, ry + 2, sx1, ry + OCG_ROW_H - 2), OCG_R_CONTROL,
                           ocg_theme()[row_surface]);
            /* Ask what the ROW IS, not where it happens to be filed. Starring a DM
             * moves it into Starred, and this test used to be
             * `section == OCA_SB_DMS` — so a starred person rendered with the channel
             * "#" glyph and no presence dot. A custom section had the same
             * problem. `peer_id` is set for a 1:1 DM and n_peers for a group. */
            int row_is_dm = (rc && rc->kind == OCW_CHANNEL_KIND_DM) || r->peer_id != 0;
            if (row_is_dm) {
                /* A person gets an avatar and a presence dot, not an "@" glyph —
                 * the marker in Slack's DM list is the human, not the sigil. */
                ocg_rectf av = ocg_draw_rf(sx0 + 12, ry + (OCG_ROW_H - 18) / 2, sx0 + 30, ry + (OCG_ROW_H + 18) / 2);
                /* A GROUP DM (REQ-056) is several people, so it gets a group marker
                 * rather than one participant's avatar and one participant's presence
                 * dot — both of which would be a claim about the wrong person. */
                if (rc && rc->n_peers > 2) {
                    ocg_draw_fill_round(rt, av, ocg_draw_avatar_corner(av), OCG_COL_INPUT);
                    ocg_draw_stroke_round(rt, av, ocg_draw_avatar_corner(av), OCG_COL_BORDER, 1.0f);
                    char cnt[8];
                    snprintf(cnt, sizeof cnt, "%u", (unsigned)rc->n_peers);
                    /* Save/restore, never a literal (ARCH-108 hygiene):
                     * micro is BUILT centred, and a hard-coded restore is a
                     * standing bet about state someone else owns. */
                    { int oa = ocg_draw_micro()->align;
                      ocg_draw_micro()->align = ST_ALIGN_CENTER;
                      ocg_draw_text(rt, cnt, ocg_draw_micro(), av, selected ? OCG_COL_TEXT : OCG_COL_MUTED);
                      ocg_draw_micro()->align = oa; }
                } else {
                ocg_draw_user_avatar(rt, m, r->peer_id, r->label, av, ocg_draw_meta());
                ocg_draw_avatar_presence(rt, av,
                                     oca_model_presence_of(m, r->peer_id),
                                     ocg_theme()[row_surface],
                                     oca_model_dnd_of(m, r->peer_id));
                }
            } else {
                if (r->is_search) {
                    /* A search channel: its own icon (SEARCH-CHANNELS.md). */
                    float cy = ry + OCG_ROW_H / 2;
                    ocg_draw_lucide(rt, OCP_ICON_SEARCH, ocg_draw_rf(sx0 + 12, cy - OCG_UIS(7), sx0 + 12 + OCG_UIS(14), cy + OCG_UIS(7)),
                                    selected ? OCG_COL_TEXT : OCG_INK_ON(OCG_TH_FAINT, row_surface));
                } else {
                const char *mark = r->is_private ? "\xF0\x9F\x94\x92" : "#";
                ocg_draw_text(rt, mark, ocg_draw_ui(), ocg_draw_rf(sx0 + 12, ry, sx0 + 34, ry + OCG_ROW_H),
                          selected ? OCG_COL_TEXT : OCG_INK_ON(OCG_TH_FAINT, row_surface));
                }
            }
            /* A muted conversation's label is the faint tier, and on a hovered
             * or selected row that tier was under the floor (2.81:1 and worse).
             * Muting a conversation dims it; it does not delete it. */
            uint32_t fg = muted ? OCG_INK_ON(OCG_TH_FAINT, row_surface)
                        : (selected || unread) ? OCG_COL_TEXT
                        : OCG_INK_ON(OCG_TH_MUTED, row_surface);
            {   /* An encrypted DM's row carries its lock (PRIVATE-DM.md). */
                const oca_channel *rc = oca_model_channel((oca_model *)m, r->channel_id);
                char locked[112];
                const char *lab = r->label;
                if (rc && rc->e2e) { snprintf(locked, sizeof locked, "\xF0\x9F\x94\x92 %s", r->label); lab = locked; }
                float lx = sx0 + 34;
                /* Its colour, the person's own, before the name. Never a DM's. */
                uint8_t dc = (rc && rc->kind != OCW_CHANNEL_KIND_DM) ? oca_chan_color_of(ocg_header_colors(), r->channel_id) : 0;
                if (dc) { ocg_draw_chan_dot(rt, lx, ry + OCG_ROW_H / 2, dc); lx += OCG_CHAN_DOT + OCG_UIS(6.0f); }
                ocg_draw_text(rt, lab, unread ? ocg_draw_ui_b() : ocg_draw_ui(),
                          ocg_draw_rf(lx, ry, sx1 - OCG_UIS(44), ry + OCG_ROW_H), fg);
            }
            if (r->is_self) {
                /* "you" sits right after the name, dimmed — so the self-DM is
                 * still addressed by account name (Slack's treatment). */
                float w = ocg_draw_text_width(r->label, unread ? ocg_draw_ui_b() : ocg_draw_ui());
                ocg_draw_text(rt, "you", ocg_draw_meta(),
                          ocg_draw_baseline_align(ocg_draw_rf(sx0 + 34, ry, sx1 - OCG_UIS(44), ry + OCG_ROW_H),
                                         ocg_draw_ui(), ocg_draw_meta(), sx0 + 34 + w + 8, sx1 - OCG_UIS(44)),
                          OCG_INK_ON(OCG_TH_FAINT, row_surface));
            }
            /* Two tiers (oca_model_badge): a count for what is about you -- a
             * mention, a keyword, a priority person, a DM -- and for anything
             * else the bold name alone, the dot every chat client uses. */
            int bcount = 0;
            oca_model_badge(m, rc, &bcount, NULL);
            if (unread && bcount > 0) {
                char badge[16]; snprintf(badge, sizeof badge, "%d", bcount);
                ocg_rectf br = ocg_draw_rf(sx1 - OCG_UIS(40), ry + 6, sx1 - OCG_UIS(10), ry + OCG_ROW_H - 6);
                ocg_draw_fill_round(rt, br, OCG_R_PILL, OCG_COL_ACCENT);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, badge, ocg_draw_meta(), br, OCG_COL_ON_ACCENT);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            } else if (r->channel_id && oca_model_call_from(m, r->channel_id)) {
                /* A call going on, started here: the phone, as Slack marks a huddle. */
                ocg_draw_lucide(rt, OCP_ICON_PHONE, ocg_draw_rf(sx1 - OCG_UIS(32), ry + (OCG_ROW_H - OCG_UIS(16)) / 2, sx1 - OCG_UIS(16),
                                                  ry + (OCG_ROW_H + OCG_UIS(16)) / 2), OCG_COL_ONLINE);
                if (ocg_calls_n_sb_live() < 16) { g_sb_live[ocg_calls_n_sb_live()] = r->channel_id; ocg_calls_n_sb_live_set(ocg_calls_n_sb_live() + 1); }
            } else if (r->channel_id && oca_model_has_draft(m, r->channel_id)) {
                /* A conversation holding a draft is marked, as Slack marks it —
                 * and NOT counted as unread (ARCH-101): unread means somebody
                 * else said something, and your own half-written line is not
                 * news. Only where no badge is, so a count is never displaced by
                 * a pencil. */
                /* Against the fill this row actually has. A marker whose only
                 * job is to be noticed was 2.03:1 on a selected row under the
                 * default scheme and 1.58:1 under Teal, the worst pair in the app,
                 * and on the row you are most likely to be looking at. */
                ocg_draw_text(rt, "\u270E", ocg_draw_meta(),
                          ocg_draw_rf(sx1 - OCG_UIS(34), ry, sx1 - OCG_UIS(10), ry + OCG_ROW_H),
                          OCG_INK_ON(OCG_TH_FAINT, row_surface));
            }
        }
        if (ocg_shortcuts_n_rows() < OCG_SHORTCUTS_ROWS_MAX) {
            ocg_rows *slot = &ocg_shortcuts_rows()[ocg_shortcuts_n_rows()];
            slot->top = ry; slot->bot = ry + OCG_ROW_H;
            slot->cid = r->channel_id;
            slot->header = r->is_header;
            slot->sec = r->section;
            snprintf(slot->label, sizeof slot->label, "%s%s", r->label,
                     r->channel_id && oca_model_call_from(m, r->channel_id) ? ", a call going on" : "");
            ocg_shortcuts_n_rows_set(ocg_shortcuts_n_rows() + 1);
        }
    }

    ocg_gfx_clip_pop(rt);
    /* Scrollbar, only when there is overflow — the reason channels past the fold
     * used to be unreachable. */
    if (maxscroll > 0) {
        float trackh = bot - top;
        float th = trackh * (g_sb_view / g_sb_content); if (th < 24) th = 24;
        float ty = top + (trackh - th) * (g_sb_scroll / maxscroll);
        ocg_draw_fill_round(rt, ocg_draw_rf(sx1 + 2, ty, sx1 + 5, ty + th), OCG_R_PILL, OCG_COL_BORDER);
    }
    if (cl_h > 0) ocg_checklist_draw(rt, m, ocg_draw_rf(sx0, bot, sx1 + 6, bot + cl_h));
    ocg_suggest_draw(rt, m, ocg_draw_rf(sx0, bot, sx1 + 6, bot + sg_h));
    ocg_calls_draw_call_strip(rt, m, h);
}

void ocg_sidebar_opts_save(void) {
    ocg_menu_sb_save();
}

void ocg_sidebar_opts_load(const oca_model *m) {
    oca_sidebar_opts_load(ocg_menu_sb(), m);
}

void ocg_sidebar_open_section_menu(ocg_window *hwnd, int sec) {
    (void)hwnd;
    int cust = oca_sb_custom_index(sec);
    if (cust >= ocg_menu_sb()->n_custom) cust = -1;
    if (sec < 0 || (cust < 0 && sec >= OCA_SB_SECTIONS)) return;
    g_sb_menu_sec = sec;
    ocg_menu_n_mi_set(0);
    /* The heading names the section you right-clicked, which for a custom one is
     * the only way to tell two of them apart in an identical menu. */
    if (cust >= 0) {
        char up[OCA_SB_NAME_MAX + 4];
        snprintf(up, sizeof up, "%s", ocg_menu_sb()->custom[cust].name);
        for (char *q = up; *q; q++) if (*q >= 'a' && *q <= 'z') *q -= 32;
        OCG_MI_SECTION(up);
    } else {
        OCG_MI_SECTION(sec == OCA_SB_CHANNELS ? "CHANNELS" :
                   sec == OCA_SB_DMS ? "DIRECT MESSAGES" : sec == OCA_SB_PINNED ? "PINNED" :
                   sec == OCA_SB_PRIVATE ? "PRIVATE CHANNELS" : "STARRED");
    }
    OCG_MI_ITEM(SEC_CMD(sec, 0), oca_sb_collapsed_of(ocg_menu_sb(), sec) ? "Expand" : "Collapse");
    if (sec == OCA_SB_PINNED) {   /* the workspace's order, not to be sorted or filtered */
        ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
        ocg_menu_x_set(OCG_RAIL_W + 24); ocg_menu_y_set(OCG_EMOJI_HEADER_H + 60); ocg_menu_w_set(236);
        return;
    }
    OCG_MI_SEP();
    OCG_MI_SECTION("SORT");
    static const char *SORTS[3] = { "A\xE2\x80\x93Z", "Recent activity", "Unread first" };
    for (int i = 0; i < 3; i++) {
        char lbl[72];
        snprintf(lbl, sizeof lbl, "%s%s", oca_sb_sort_of(ocg_menu_sb(), sec) == i ? "\xE2\x9C\x93 " : "    ", SORTS[i]);
        OCG_MI_ITEM(SEC_CMD(sec, 1 + i), lbl);
    }
    OCG_MI_SEP();
    OCG_MI_SECTION("FILTER");
    /* "Active only" means different things per section, so name what it does. */
    const char *FILTERS[3] = { "All", "Unread only",
                               sec == OCA_SB_DMS ? "Online only" : "Joined only" };
    for (int i = 0; i < 3; i++) {
        char lbl[72];
        snprintf(lbl, sizeof lbl, "%s%s", oca_sb_filter_of(ocg_menu_sb(), sec) == i ? "\xE2\x9C\x93 " : "    ", FILTERS[i]);
        OCG_MI_ITEM(SEC_CMD(sec, 4 + i), lbl);
    }
    /* The sidebar's display options, the same in every section's menu. */
    OCG_MI_SEP();
    OCG_MI_SECTION("SHOW");
    {
        static const char *SHOWS[3] = { "Hide muted", "Private channels apart", "Mentions first" };
        const uint8_t on[3] = { ocg_menu_sb()->hide_muted, ocg_menu_sb()->private_apart, ocg_menu_sb()->mentions_first };
        for (int i = 0; i < 3; i++) {
            char lbl[72];
            snprintf(lbl, sizeof lbl, "%s%s", on[i] ? "\xE2\x9C\x93 " : "    ", SHOWS[i]);
            OCG_MI_ITEM(SEC_CMD(sec, 9 + i), lbl);
        }
    }
    /* A user-defined section can be renamed and removed; the built-ins cannot,
     * which is why these two live here rather than in the shared block above. */
    if (cust >= 0) {
        OCG_MI_SEP();
        OCG_MI_ITEM(SEC_CMD(sec, 7), "Rename");
        OCG_MI_ITEM_D(SEC_CMD(sec, 8), "Remove section");
    }
    ocg_ui_menu_set(OCG_MENU_SECTION); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_x_set(OCG_RAIL_W + 24); ocg_menu_y_set(OCG_EMOJI_HEADER_H + 60); ocg_menu_w_set(236);
}

/* "Colour…": a menu of its own, as "Remind me…" is -- the eight colours with
 * their swatches, and None, the one in force ticked. Commands 51..58 a colour,
 * 59 none. */
static void color_menu_open(ocg_window *hwnd, uint64_t cid, float x, float y) {
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("COLOUR");
    uint8_t now = oca_chan_color_of(ocg_header_colors(), cid);
    char lbl[48];
    for (int k = 1; k <= OCA_CHAN_COLOR_COUNT; k++) {
        snprintf(lbl, sizeof lbl, "%s%s", g_chan_color_names[k - 1], now == k ? "  \xE2\x9C\x93" : "");
        ocg_menu_mi_swatch(50 + k, lbl, k);
    }
    snprintf(lbl, sizeof lbl, "None%s", now ? "" : "  \xE2\x9C\x93");
    ocg_menu_mi_swatch(59, lbl, 0);
    ocg_ui_menu_set(OCG_MENU_CHANNEL); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(220);
    ocg_menu_target_set(cid); ocg_menu_target2_set(0);
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
    if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
    ocg_ui_invalidate();
}

/* "Mute…": a menu of its own, as "Remind me…" is, with the "Pause
 * notifications" durations and a mute with no end (REQ-137). Commands 71-75. */
static void mute_menu_open(ocg_window *hwnd, uint64_t cid, float x, float y) {
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("MUTE");
    OCG_MI_ITEM(71, "For 30 minutes");
    OCG_MI_ITEM(72, "For 1 hour");
    OCG_MI_ITEM(73, "For 2 hours");
    OCG_MI_ITEM(74, "Until tomorrow");
    OCG_MI_ITEM(75, "Until I turn it back on");
    ocg_ui_menu_set(OCG_MENU_CHANNEL); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(240);
    ocg_menu_target_set(cid); ocg_menu_target2_set(0);
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
    if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
    ocg_ui_invalidate();
}

static void colors_save(void) {
    if (!ocg_ui_client()) return;
    char enc[OCW_SETTING_VALUE_MAX];
    oca_chan_colors_encode(ocg_header_colors(), enc, sizeof enc);
    oca_client_set_setting(ocg_ui_client(), OCG_COLORS_SETTING_KEY, enc);
}

/* ---- Several conversations at once: Ctrl- and Shift-click --------------------
 * The selection is ids, in the order chosen; the anchor is the row a range
 * starts from. A plain click clears it, as Esc does. The bulk menu's commands
 * are the single-row actions applied to each, so their rules stay in one place. */
#define SEL_MAX 64
static uint64_t g_sel[SEL_MAX];
static int      g_n_sel;
static uint64_t g_sel_anchor;

int  ocg_sidebar_sel_n(void) { return g_n_sel; }
int  ocg_sidebar_sel_has(uint64_t cid) {
    for (int i = 0; i < g_n_sel; i++) if (g_sel[i] == cid) return 1;
    return 0;
}
void ocg_sidebar_sel_clear(void) { g_n_sel = 0; g_sel_anchor = 0; }

static void sel_add(uint64_t cid) { if (cid && !ocg_sidebar_sel_has(cid) && g_n_sel < SEL_MAX) g_sel[g_n_sel++] = cid; }

void ocg_sidebar_sel_click(uint64_t cid, int ctrl, int shift) {
    /* A range starts from the last row Ctrl- or Shift-clicked, or else the
     * conversation open. */
    uint64_t anchor = g_sel_anchor ? g_sel_anchor : ocg_ui_sel();
    if (shift && anchor) {
        /* The rows between the anchor and this one, as shown. */
        int a = -1, b = -1;
        for (int i = 0; i < ocg_shortcuts_n_rows(); i++) {
            if (ocg_shortcuts_rows()[i].header) continue;
            if (ocg_shortcuts_rows()[i].cid == anchor) a = i;
            if (ocg_shortcuts_rows()[i].cid == cid) b = i;
        }
        if (a >= 0 && b >= 0) {
            if (a > b) { int t = a; a = b; b = t; }
            for (int i = a; i <= b; i++) if (!ocg_shortcuts_rows()[i].header) sel_add(ocg_shortcuts_rows()[i].cid);
        }
        return;
    }
    (void)ctrl;
    /* Ctrl: in or out; the first takes the open conversation along. */
    if (ocg_sidebar_sel_has(cid)) {
        for (int i = 0; i < g_n_sel; i++) if (g_sel[i] == cid) { g_sel[i] = g_sel[--g_n_sel]; break; }
    } else {
        if (!g_n_sel && ocg_ui_sel() && ocg_ui_sel() != cid) sel_add(ocg_ui_sel());
        sel_add(cid);
    }
    g_sel_anchor = cid;
}

void ocg_sidebar_bulk_menu_open(ocg_window *hwnd, float x, float y) {
    ocg_menu_n_mi_set(0);
    char head[48];
    snprintf(head, sizeof head, "%d SELECTED", g_n_sel);
    OCG_MI_SECTION(head);
    static char move_lbl[OCA_SB_CUSTOM_MAX][64];
    for (int i = 0; i < ocg_menu_sb()->n_custom; i++) {
        snprintf(move_lbl[i], sizeof move_lbl[i], "Move to %s", ocg_menu_sb()->custom[i].name);
        OCG_MI_ITEM(490 + i, move_lbl[i]);
    }
    if (ocg_menu_sb()->n_custom) OCG_MI_ITEM(486, "Remove from section");
    OCG_MI_SEP();
    OCG_MI_ITEM(480, "Star");
    OCG_MI_ITEM(481, "Unstar");
    OCG_MI_ITEM(482, "Mute");
    OCG_MI_ITEM(483, "Unmute");
    OCG_MI_ITEM(484, "Mark as read");
    OCG_MI_SEP();
    OCG_MI_ITEM_D(485, "Leave\xE2\x80\xA6");
    ocg_ui_menu_set(OCG_MENU_CHANNEL); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(240);
    ocg_menu_target_set(g_sel[0]); ocg_menu_target2_set(0);
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    if (ocg_menu_y() + h > OCG_DIPF(rc.bottom) - 8) ocg_menu_y_set(OCG_DIPF(rc.bottom) - 8 - h);
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
    ocg_ui_invalidate();
}

/* Leave the selected channels, after the one question; DMs are not left. */
void ocg_sidebar_bulk_leave(void) {
    const oca_model *m = ocg_ui_model();
    int left = 0, dms = 0;
    for (int i = 0; m && i < g_n_sel; i++) {
        const oca_channel *c = oca_model_channel((oca_model *)m, g_sel[i]);
        if (!c) continue;
        if (c->kind == OCW_CHANNEL_KIND_DM) { dms++; continue; }
        oca_client_leave_channel(ocg_ui_client(), g_sel[i]);
        left++;
    }
    char msg[96];
    if (dms) snprintf(msg, sizeof msg, "Left %d channel%s. Direct messages are not left: %d skipped.", left, left == 1 ? "" : "s", dms);
    else     snprintf(msg, sizeof msg, "Left %d channel%s.", left, left == 1 ? "" : "s");
    ocg_feedback_confirm(msg);
    ocg_sidebar_sel_clear();
}

static int bulk_run(ocg_window *hwnd, int cmd) {
    if (cmd < 480 || cmd >= 490 + (int)OCA_SB_CUSTOM_MAX || !g_n_sel) return 0;
    if (cmd == 485) {
        char q[64];
        snprintf(q, sizeof q, "Leave %d channels?", g_n_sel);
        ocg_modal_confirm_open(hwnd, OCG_CONF_LEAVE_MANY, 0, "Leave channels", q, "Leave");
        return 1;
    }
    int changed = 0, full = 0;
    for (int i = 0; i < g_n_sel; i++) {
        uint64_t c = g_sel[i];
        switch (cmd) {
        case 480: if (!oca_sidebar_is_starred(ocg_menu_sb(), c)) { if (oca_sidebar_toggle_star(ocg_menu_sb(), c)) changed = 1; else full = 1; } break;
        case 481: if (oca_sidebar_is_starred(ocg_menu_sb(), c) && oca_sidebar_toggle_star(ocg_menu_sb(), c)) changed = 1; break;
        case 482: oca_client_set_mute(ocg_ui_client(), c, 1, 0); break;
        case 483: oca_client_set_mute(ocg_ui_client(), c, 0, 0); break;
        case 484: oca_client_mark_read(ocg_ui_client(), c); break;
        case 486: if (oca_sidebar_assign(ocg_menu_sb(), c, -1)) changed = 1; break;
        default:
            if (cmd >= 490) { if (oca_sidebar_assign(ocg_menu_sb(), c, cmd - 490)) changed = 1; else full = 1; }
            break;
        }
    }
    if (changed) ocg_sidebar_opts_save();
    if (full) ocg_feedback_failed(cmd == 480 ? "Starred is full (32)." : "That section is full (32).");
    ocg_ui_invalidate();
    return 1;
}

/* Conversation `cid` is going from the sidebar: off the screen too, if it is on it. */
static void off_screen(const oca_model *m, uint64_t cid) {
    if (ocg_ui_sel() != cid) return;
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].kind == OCW_CHANNEL_KIND && m->channels[i].joined && !m->channels[i].archived && !m->channels[i].call_id) {
            ocg_ui_select_channel(m->channels[i].channel_id);
            return;
        }
}

void ocg_sidebar_channel_menu_run(ocg_window *hwnd, int cmd) {
    const oca_model *m = ocg_ui_model();
    if (bulk_run(hwnd, cmd)) return;       /* the selection's menu */
    uint64_t cid = ocg_menu_target();
    if (!m || !cid) return;
    switch (cmd) {
    case 50: color_menu_open(hwnd, cid, ocg_menu_x(), ocg_menu_y()); break;
    case 51: case 52: case 53: case 54: case 55: case 56: case 57: case 58: case 59: {
        /* Not before the account's settings have arrived: the snapshot would
         * write over a colour set now. */
        if (!m->settings_synced) { ocg_feedback_failed("Your settings are still loading. Try again in a moment."); break; }
        int r = oca_chan_color_set(ocg_header_colors(), cid, (uint8_t)(cmd == 59 ? 0 : cmd - 50));
        if (r == OCA_CHAN_COLOR_OK) { colors_save(); ocg_ui_invalidate(); }
        else ocg_feedback_failed("You have coloured as many channels as you can. Take the colour off one first.");
        break; }
    case 31: {   /* Unmute, or the mute menu: for how long (REQ-137) */
        const oca_channel *mc = oca_model_channel((oca_model *)m, cid);
        if (mc && mc->muted) oca_client_set_mute(ocg_ui_client(), cid, 0, 0);
        else mute_menu_open(hwnd, cid, ocg_menu_x(), ocg_menu_y());
        break; }
    case 71: oca_client_set_mute(ocg_ui_client(), cid, 1, 30);  break;   /* the pause's durations */
    case 72: oca_client_set_mute(ocg_ui_client(), cid, 1, 60);  break;
    case 73: oca_client_set_mute(ocg_ui_client(), cid, 1, 120); break;
    case 74: oca_client_set_mute(ocg_ui_client(), cid, 1, ocg_status_minutes_until_local(9, 0, 1)); break;   /* 09:00 tomorrow */
    case 75: oca_client_set_mute(ocg_ui_client(), cid, 1, 0);   break;   /* until unmuted */
    case 24: {   /* every thread in it followed, or not (REQ-282) */
        const oca_channel *mc = oca_model_channel((oca_model *)m, cid);
        int on = !(mc && mc->follow_threads);
        oca_client_channel_thread_follow(ocg_ui_client(), cid, (uint8_t)on);
        ocg_feedback_confirm(on ? "Following every thread here." : "No longer following every thread here.");
        break; }
    case 30:                                   /* */
        if (oca_sidebar_toggle_star(ocg_menu_sb(), cid)) ocg_sidebar_opts_save();
        else ocg_feedback_failed("Starred is full (32).");
        break;
    case 1:  oca_client_join_channel(ocg_ui_client(), cid); break;
    case 2:  oca_client_mark_read(ocg_ui_client(), cid); break;
    case 93: ocg_split_open(hwnd, cid); ocg_composer_layout_composer(hwnd); break;   /* split view */
    case 94: {   /* a bot's DM: its app's Home tab */
        const oca_channel *hc = oca_model_channel((oca_model *)m, cid);
        if (hc && hc->peer_id) ocg_appviews_home_open(hc->peer_id);
        break; }
    case 77: {   /* out of my search, or back in (REQ-081) */
        int out = !oca_model_search_excluded(m, cid);
        oca_client_set_search_exclude(ocg_ui_client(), cid, out);
        ocg_feedback_confirm(out ? "Left out of your search. Search with in: to look here." : "Back in your search.");
        break; }
    case 3: {
        const oca_channel *lc = oca_model_channel((oca_model *)m, cid);
        int dm = lc && lc->kind == OCW_CHANNEL_KIND_DM;
        oca_client_leave_channel(ocg_ui_client(), cid);
        if (dm) { off_screen(m, cid); ocg_feedback_confirm("You left the conversation."); }
        break; }
    case 78: {   /* close a DM: out of the sidebar, and off the screen if it was on it */
        oca_client_set_closed(ocg_ui_client(), cid, 1);
        off_screen(m, cid);
        ocg_feedback_confirm("Conversation closed. A new message brings it back.");
        break; }
    case 79: {   /* a DM made a private channel, once everyone in it agrees */
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Channel name", "Lower-case, no spaces. Everyone in the conversation is asked to agree.", "" } };
        if (ocg_modal_form_dialog(hwnd, "Turn into a channel", f, 1) && f[0].value[0])
            oca_client_dmconv_propose(ocg_ui_client(), cid, f[0].value);
        break; }
    case 4:  ocg_chprops_open(hwnd, cid, OCG_CHP_INTEGRATIONS); break;   /* its webhooks, in Channel properties */
    case 90: ocg_chprops_open(hwnd, cid, OCG_CHP_ABOUT); break;
    case 92: {   /* in or out of the daily recap (REQ-310) */
        int rc = oca_client_recap_toggle(ocg_ui_client(), cid);
        if (rc < 0) ocg_feedback_failed("The daily recap holds 20 channels at most.");
        else ocg_feedback_confirm(rc ? "Added to your daily recap." : "Taken out of your daily recap.");
        break; }
    case 5: {
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Webhook label",
                            "Shown as the sender for messages posted through it.", "" } };
        if (ocg_modal_form_dialog(hwnd, "Create webhook", f, 1) && f[0].value[0]) {
            oca_client_create_webhook(ocg_ui_client(), cid, f[0].value);
            g_await_webhook = 1;
        }
        break;
    }
    case 6:
    case 7:
        /* In the channel's members pane, where its people are: Add someone
         * opens the people picker there (REQ-229), which offers only who is not
         * in it yet; Remove someone opens the roster, where each person's
         * Remove is on their row, dimmed with the reason for anyone a group
         * keeps in (REQ-309). */
        ocg_members_open(hwnd, cid, cmd == 6);
        break;
    case 8:
    case 9: ocg_admin_channel_group_pick(hwnd, m, cid, cmd == 8); break;
    case 20: oca_client_set_notify_pref(ocg_ui_client(), cid, OCW_NOTIFY_ALL); break;
    case 21: oca_client_set_notify_pref(ocg_ui_client(), cid, OCW_NOTIFY_MENTIONS); break;
    case 22: oca_client_set_notify_pref(ocg_ui_client(), cid, OCW_NOTIFY_NONE); break;
    case 23: ocg_summary_sum_menu_open(ocg_draw_rf(ocg_menu_x(), ocg_menu_y() - 4, ocg_menu_x() + 220, ocg_menu_y() - 4), cid); break;
    case 40: ocg_jumpcal_jump_menu_open(hwnd, cid, 0, ocg_menu_x(), ocg_menu_y()); break;
    /* ocg_menu_target2(): the thread the jump menu was opened for, 0 for the
     * conversation's main scroll. */
    case 41: ocg_jumpcal_date_jump(cid, ocg_menu_target2(), ocg_ui_local_day_start(0)); break;
    case 42: ocg_jumpcal_date_jump(cid, ocg_menu_target2(), ocg_ui_local_day_start(1)); break;
    case 43: ocg_jumpcal_date_jump(cid, ocg_menu_target2(), ocg_ui_local_day_start(7)); break;
    case 44: ocg_jumpcal_date_jump(cid, ocg_menu_target2(), ocg_ui_local_day_start(30)); break;
    case 45: ocg_jumpcal_open(hwnd, cid, ocg_menu_target2()); break;
    default:
        if (cmd >= 600 && cmd < 600 + OCW_APP_COMMANDS_MAX) {        /* an app's global shortcut (APPS.md §6) */
            size_t i = (size_t)(cmd - 600);
            if (m->app_cmds_have && m->app_cmds_channel == cid && i < m->n_app_cmds && m->app_cmds[i].kind == OCW_APP_RUN_GLOBAL)
                oca_client_app_shortcut(ocg_ui_client(), cid, 0, m->app_cmds[i].install_id, m->app_cmds[i].callback_id);
        }
        else if (cmd >= 300 && cmd < 300 + (int)OCA_SB_CUSTOM_MAX) {
            if (oca_sidebar_assign(ocg_menu_sb(), cid, cmd - 300)) ocg_sidebar_opts_save();
            else ocg_feedback_failed("That section is full (32).");
        }
        else if (cmd == 299) {                                   /* back out of its section */
            if (oca_sidebar_assign(ocg_menu_sb(), cid, -1)) ocg_sidebar_opts_save();
        }
        break;
    }
}

int ocg_sidebar_rail_rect_of(int act, float *top, float *bot) {
    for (int i = 0; i < g_n_navrows; i++)
        if (g_navrows[i].act == act) {
            if (top) *top = g_navrows[i].top;
            if (bot) *bot = g_navrows[i].bot;
            return 1;
        }
    return 0;
}

static void rail_hit(float top, float bot, int act) {
    if (g_n_navrows < (int)(sizeof g_navrows / sizeof g_navrows[0])) {
        g_navrows[g_n_navrows].top = top; g_navrows[g_n_navrows].bot = bot;
        g_navrows[g_n_navrows].act = act; g_n_navrows++;
    }
}

/* One rail item: a Lucide icon + tiny label. Matches Slack: selected is a
 * subtle translucent-white rounded square with a WHITE icon; unselected icons +
 * labels are bright (not muted); hover is a fainter overlay. */
static void rail_item(ocg_gfx *rt, float y, int icon, const char *label, int act) {
    int selected = (act >= 0 && act == ocg_ui_view());
    int hovered  = (act == g_nav_hover);
    /* Slack spec: 36x36 rounded square (radius ~10), 20px icon centered, label
     * below; item pitch OCG_RAIL_IH. */
    float cx = OCG_RAIL_W / 2;
    ocg_rectf sq = ocg_draw_rf(cx - 18, y + 6, cx + 18, y + 42);          /* 36x36 */
    uint32_t icon_col = OCG_COL_RAIL_ICON;
    if (selected)     { ocg_draw_fill_round_a(rt, sq, OCG_R_AVATAR_LG, 0xFFFFFF, 0.16f); icon_col = 0xFFFFFF; }
    else if (hovered) { ocg_draw_fill_round_a(rt, sq, OCG_R_AVATAR_LG, 0xFFFFFF, 0.08f); icon_col = 0xFFFFFF; }
    ocg_draw_lucide(rt, icon, ocg_draw_rf(cx - 10, y + 14, cx + 10, y + 34), icon_col);   /* 20px */
    if (label) ocg_draw_text(rt, label, ocg_draw_micro(), ocg_draw_rf(0, y + 45, OCG_RAIL_W, y + 61),
                         selected ? 0xFFFFFF : OCG_COL_RAIL_ICON);
    rail_hit(y, y + OCG_RAIL_IH, act);
}

/* The warning sign on the Admin rail item (REQ-263): red while any of the
 * daemon's failures is unacknowledged, amber while one acknowledged still holds;
 * a glyph, not a number, so it is not read as unread messages. */
static void draw_alert_badge(ocg_gfx *rt, const oca_model *m, float y) {
    if (!m || !m->srvalerts_have || !(m->srvalerts_unacked || m->srvalerts_current)) return;
    float cx = OCG_RAIL_W / 2;
    ocg_rectf b = ocg_draw_rf(cx + 6, y + 2, cx + 24, y + 20);
    ocg_draw_fill_round(rt, b, OCG_R_PILL, m->srvalerts_unacked ? OCG_COL_DANGER : OCG_COL_AWAY);
    ocg_draw_lucide(rt, OCP_ICON_ALERT, ocg_draw_rf(b.left + 3, b.top + 3, b.right - 3, b.bottom - 3), OCG_COL_ON_ACCENT);
    /* What the colour says, for a screen reader. */
    ocg_draw_control("rail.admin.alert", m->srvalerts_unacked ? "A failure is not acknowledged" : "A failure still holds", b);
}

float ocg_sidebar_you_slot_extra(const oca_model *m) {
    if (m) for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id)
            return m->users[i].status_emoji[0] ? 20.0f : 0.0f;
    return 0.0f;
}

void ocg_sidebar_draw_rail(ocg_gfx *rt, const oca_model *m, float h) {
    ocg_draw_fill(rt, ocg_draw_rf(0, 0, OCG_RAIL_W, h), OCG_COL_RAIL);
    g_n_navrows = 0;

    /* Top: workspace-switcher — a 36x36 rounded square (Slack spec) with the
     * workspace's initial (its display name, not the host). */
    float cx = OCG_RAIL_W / 2;
    ocg_rectf av = ocg_draw_rf(cx - 18, 14, cx + 18, 50);
    ocg_draw_fill_round(rt, av, OCG_R_AVATAR_LG, OCG_COL_ACCENT);
    /* The same hover cue every other rail item gives — the switcher was the one
     * clickable thing on the rail with no feedback at all. */
    if (g_nav_hover == OCG_NAV_SWITCHER) ocg_draw_fill_round_a(rt, av, OCG_R_AVATAR_LG, 0xFFFFFF, 0.12f);
    char wsn[80]; ocg_ui_ws_display_name(m, wsn, sizeof wsn);
    char init[2] = { (char)(wsn[0] ? (wsn[0] >= 'a' && wsn[0] <= 'z' ? wsn[0] - 32 : wsn[0]) : 'O'), 0 };
    ocg_draw_text(rt, init, ocg_draw_avatar(), av, OCG_COL_ON_ACCENT);
    /* "N elsewhere": unread sitting in the workspaces you are not
     * looking at. Without it, holding several clients would be invisible. */
    int elsewhere = ocg_workspaces_ws_unread_elsewhere();
    if (elsewhere < 0) {                          /* unread elsewhere, none about you: a dot */
        ocg_rectf b = ocg_draw_rf(av.right - 4, av.top - 4, av.right + 6, av.top + 6);
        ocg_draw_fill_round(rt, b, OCG_R_PILL, OCG_COL_TEXT);
    } else if (elsewhere > 0) {
        char badge[8];
        snprintf(badge, sizeof badge, "%d", elsewhere > 99 ? 99 : elsewhere);
        float bw = ocg_draw_text_width(badge, ocg_draw_meta()) + 12;
        if (bw < 18) bw = 18;
        ocg_rectf b = ocg_draw_rf(av.right - bw + 6, av.top - 6, av.right + 6, av.top + 12);
        ocg_draw_fill_round(rt, b, OCG_R_PILL, OCG_COL_DANGER);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, badge, ocg_draw_meta(), b, OCG_COL_ON_ACCENT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    }
    rail_hit(av.top - 6, av.bottom + 6, OCG_NAV_SWITCHER);
    ocg_draw_fill(rt, ocg_draw_rf(14, 58, OCG_RAIL_W - 14, 59), OCG_COL_BORDER);   /* divider */

    /* Gate admin-only items, then overflow the tail into "More" when there isn't
     * enough vertical space (fold Admin first, up toward Home; Home never folds). */
    /* In the person's order, the views they keep shown (rail); the table's
     * order until their setting is read. A hidden Admin takes its alert sign
     * with it: it is drawn on neither the rail nor More. */
    int vis[OCG_RAIL_N_ITEMS], nv = 0;
    for (int j = 0; j < (ocg_ui_rail()->n ? (int)ocg_ui_rail()->n : OCG_RAIL_N_ITEMS); j++) {
        int i = j;
        if (ocg_ui_rail()->n) {
            if (!ocg_ui_rail()->v[j].shown) continue;
            for (i = 0; i < OCG_RAIL_N_ITEMS && strcmp(ocg_ui_rail_items[i].name, ocg_ui_rail()->v[j].name); i++) {}
            if (i == OCG_RAIL_N_ITEMS) continue;
        }
        if (ocg_ui_rail_items[i].admin && !(m && ocg_ui_self_role(m) >= OCW_ROLE_ADMIN)) continue;
        vis[nv++] = i;
    }

    float y = OCG_UISW(64);                             /* below the workspace + divider */
    /* The You slot GROWS when a status emoji is set — the emoji gets real,
     * reserved space above the avatar, and the destinations above fold a row
     * earlier if the window is short, instead of anything clipping. */
    float youext = ocg_sidebar_you_slot_extra(m);
    float by = h - 2 * OCG_RAIL_IH - 6 - youext;        /* bottom cluster top */
    /* How many rows — destinations plus the "More" that replaces the tail — fit
     * above the bottom cluster. Nothing may be placed past `by`, because New and
     * You are anchored there and do not move.
     *
     * `maxfit` used to be clamped UP to 1 when nothing fit, and then More was
     * drawn below the single destination regardless — two rows in the space for
     * none, landing on top of New. The clamp is now DOWN to zero: a rail with no
     * room for a destination shows none, which is legible, rather than showing
     * one on top of another, which is not. ocg_ui_shell_scale_update's cap should keep
     * this above 2 in practice; this is what makes a wrong cap a missing row
     * instead of a collision. */
    int rows = (int)((by - y) / OCG_RAIL_IH);
    if (rows < 0) rows = 0;
    int shown = nv, overflow = 0;
    if (nv > rows) { shown = rows - 1; if (shown < 0) shown = 0; overflow = (rows >= 1); }

    g_n_more = 0;
    for (int k = 0; k < shown; k++) {
        rail_item(rt, y, ocg_ui_rail_items[vis[k]].icon, ocg_ui_rail_items[vis[k]].label, ocg_ui_rail_items[vis[k]].act);
        if (ocg_ui_rail_items[vis[k]].act == OCG_VIEW_ADMIN) draw_alert_badge(rt, m, y);
        y += OCG_RAIL_IH;
    }
    if (overflow) {
        for (int k = shown; k < nv && g_n_more < (int)(sizeof g_more / sizeof g_more[0]); k++) {
            g_more[g_n_more].act = ocg_ui_rail_items[vis[k]].act;
            g_more[g_n_more].icon = ocg_ui_rail_items[vis[k]].icon;
            g_more[g_n_more].label = ocg_ui_rail_items[vis[k]].label;
            g_n_more++;
        }
        g_more_y = y;
        rail_item(rt, y, OCP_ICON_ELLIPSIS, "More", OCG_NAV_MORE);
        /* Admin folded away takes its alert sign with it: onto More, not nowhere. */
        for (int k = shown; k < nv; k++)
            if (ocg_ui_rail_items[vis[k]].act == OCG_VIEW_ADMIN) draw_alert_badge(rt, m, y);
        y += OCG_RAIL_IH;
    } else {
        ocg_ui_more_open_set(0);   /* nothing folded — no flyout */
    }

    /* Bottom cluster (elastic spacer above): New, Profile.
     *
     * "Alerts" used to sit here with a bell, beside an "Activity" item carrying
     * a heartbeat line — two entries for one idea, both dead ends. Notification
     * *settings* already have a real home (the Notifications pane), so
     * Alerts was redundant as well as empty. It is gone, and Activity inherits
     * the bell: a pulse-line glyph reads as a system monitor, not as "things
     * that happened to you". */
    rail_item(rt, by,               OCP_ICON_PLUS, "New",    OCG_NAV_NEW);
    /* Profile: a colored initial avatar for the signed-in user. */
    {
        float py = by + OCG_RAIL_IH;
        /* Everything keeps its familiar offsets from `base`; when a status
         * emoji is set, base sits `youext` lower and the freed space above
         * holds the emoji — a FULL glyph, nearly the avatar's size, stacked
         * with a clear gap. Nothing overlaps and nothing is clipped: the slot
         * was grown for it (see `by` above). */
        float base = py + youext;
        /* The hover wrap keeps UNIFORM 3px padding around the stack's true
         * bounds: 3px above the emoji pill when one is set, 3px above the
         * avatar when not — the resting state is exactly the original. */
        if (OCG_NAV_PROFILE == g_nav_hover)
            ocg_draw_fill_round_a(rt, ocg_draw_rf(cx - 18, youext > 0 ? base - 11 : base + 9,
                                cx + 18, base + 45), OCG_R_CONTROL, 0xFFFFFF, 0.08f);
        const char *nm = m ? oca_model_user_name(m, m->user_id) : "";
        const char *se = NULL;
        if (m) for (size_t si2 = 0; si2 < m->n_users; si2++)
            if (m->users[si2].user_id == m->user_id) {
                if (m->users[si2].status_emoji[0]) se = m->users[si2].status_emoji;
                break;
            }
        /* THE PILL IS DRAWN BEFORE THE AVATAR, and that ordering is the whole
         * of what makes it look like one column instead of two overlapping
         * shapes. The rect deliberately extends 8px past the avatar's top edge
         * so the seam between them is squared rather than showing two rounded
         * corners meeting; the avatar's fill is opaque, so those 8px are hidden
         * the moment it is painted over them. Painted the other way round — the
         * pill last — the same geometry instead lays a 24%-white wash and two
         * rounded corners ACROSS the top of the avatar, which is what "the
         * sections overlap" looks like on screen. Geometry alone cannot fix
         * that, which is why several attempts at the numbers did not.
         *
         * The glyph is the SMALL emoji format (ocg_draw_emoji_glyph paints the 22px
         * face at natural size and clips — the source of every truncated
         * attempt), centred in the band that stays visible above the avatar.
         * It sits entirely above the avatar's top edge, so it is safe here. */
        if (se) {
            ocg_rectf pill = ocg_draw_rf(cx - 15, base - 8, cx + 15, base + 20);
            ocg_draw_fill_round_a(rt, pill, OCG_R_PILL, 0xFFFFFF, 0.24f);
            ocg_draw_emoji_fmt(rt, se, ocg_draw_rf(cx - 8, base - 6, cx + 8, base + 10),
                           ocg_draw_emoji_s());
        }
        /* A ROUNDED SQUARE, as the reference's rail avatars are (the switcher
         * above is one already) — the circle read as a different product. */
        ocg_rectf av2 = ocg_draw_rf(cx - 15, base + 12, cx + 15, base + 42);
        ocg_draw_user_avatar(rt, m, m ? m->user_id : 0, (nm && nm[0]) ? nm : "U",
                         av2, ocg_draw_avatar());
        /* Your own presence, notched into the bottom-right corner — the same
         * dot, from the same helper, that every person in the DM list and the
         * member pane carries. */
        ocg_draw_avatar_presence(rt, av2,
                             m ? oca_model_presence_of(m, m->user_id) : OCW_PRESENCE_OFFLINE,
                             OCG_COL_RAIL, m ? oca_model_snoozed(m) : 0);
        {
            /* The quiet-hours badge stays AFTER the avatar, unlike the pill: it
             * badges the avatar's own top-right corner, so it has to sit on top
             * of it rather than under. */
            if (!se && ocg_ui_dnd_now(m)) {
                /* Quiet hours' "z" BADGES the avatar's top-right corner, as it
                 * always did — a lone dot floating in the stack's empty band
                 * read as a defect. Only when no status emoji claims the top;
                 * the snoozed state stays encoded in the presence dot. */
                ocg_gfx_ellipse(rt, cx + 11, base + 16, 6.6f, 6.6f, OCG_COL_RAIL, 1.0f);
                ocg_gfx_ellipse(rt, cx + 11, base + 16, 5.2f, 5.2f, OCG_COL_NOTICE, 1.0f);
                ocg_draw_text(rt, "z", ocg_draw_micro(), ocg_draw_rf(cx + 5, base + 10, cx + 17, base + 22), OCG_COL_RAIL);
            }
        }
        ocg_draw_text(rt, "You", ocg_draw_micro(), ocg_draw_rf(0, base + 45, OCG_RAIL_W, base + 61), OCG_COL_RAIL_ICON);
        rail_hit(py, py + OCG_RAIL_IH + youext, OCG_NAV_PROFILE);
    }
}

void ocg_sidebar_draw_more_flyout(ocg_gfx *rt) {
    g_n_moreflyrows = 0;
    if (!ocg_ui_more_open() || g_n_more == 0) return;
    float rowh = OCG_UIS(40), w = OCG_UIS(196), pad = OCG_UIS(6);
    float x0 = OCG_RAIL_W + 6, y0 = g_more_y;
    ocg_rectf panel = ocg_draw_rf(x0, y0, x0 + w, y0 + g_n_more * rowh + 2 * pad);
    ocg_draw_fill_round(rt, ocg_draw_rf(panel.left + 2, panel.top + 3, panel.right + 2, panel.bottom + 3), OCG_R_OVERLAY,
               OCG_COL_RAIL);                                  /* soft shadow */
    ocg_draw_fill_round(rt, panel, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, panel, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
    float y = y0 + pad;
    for (int i = 0; i < g_n_more; i++) {
        int hovered = (g_more[i].act == g_nav_hover);
        if (hovered) ocg_draw_fill_round(rt, ocg_draw_rf(x0 + 4, y + 2, panel.right - 4, y + rowh - 2), OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_lucide(rt, g_more[i].icon, ocg_draw_rf(x0 + 12, y + 9, x0 + 34, y + 31), OCG_COL_TEXT);
        ocg_draw_text(rt, g_more[i].label, ocg_draw_ui(), ocg_draw_rf(x0 + 44, y, panel.right - 8, y + rowh), OCG_COL_TEXT);
        g_moreflyrows[g_n_moreflyrows].top = y;
        g_moreflyrows[g_n_moreflyrows].bot = y + rowh;
        g_moreflyrows[g_n_moreflyrows].act = g_more[i].act;
        g_n_moreflyrows++;
        y += rowh;
    }
}

/* This component's state, as the other components reach it. */
ocg_rectf ocg_sidebar_sb_unread_chip(void) { return g_sb_unread_chip; }
void      ocg_sidebar_sb_unread_chip_set(ocg_rectf r) { g_sb_unread_chip = r; }
float ocg_sidebar_sb_scroll(void) { return g_sb_scroll; }
void  ocg_sidebar_sb_scroll_set(float y) { g_sb_scroll = y; }
float ocg_sidebar_sb_content(void) { return g_sb_content; }
float ocg_sidebar_sb_view(void) { return g_sb_view; }
int   ocg_sidebar_sb_hover_sec(void) { return g_sb_hover_sec; }
void  ocg_sidebar_sb_hover_sec_set(int sec) { g_sb_hover_sec = sec; }
uint64_t ocg_sidebar_sb_hover_cid(void) { return g_sb_hover_cid; }
void     ocg_sidebar_sb_hover_cid_set(uint64_t cid) { g_sb_hover_cid = cid; }
ocg_rectf ocg_sidebar_sb_kebab(void) { return g_sb_kebab; }
void  ocg_sidebar_sb_menu_sec_set(int sec) { g_sb_menu_sec = sec; }
const ocg_dmrows *ocg_sidebar_dmrows(void) { return g_dmrows; }
int ocg_sidebar_n_dmrows(void) { return g_n_dmrows; }
ocg_rectf ocg_sidebar_dm_compose_btn(void) { return g_dm_compose_btn; }
const ocg_gui_chan_count *ocg_sidebar_lchan(void) { return g_lchan; }
const ocg_rectf *ocg_sidebar_lchan_rows(void) { return g_lchan_rows; }
int ocg_sidebar_n_lchan_rows(void) { return g_n_lchan_rows; }
const ocg_shelf_rows *ocg_sidebar_shelf_rows(void) { return g_shelf_rows; }
int  ocg_sidebar_n_shelf(void) { return g_n_shelf; }
void ocg_sidebar_n_shelf_set(int n) { g_n_shelf = n; }
int  ocg_sidebar_shelf_hover(void) { return g_shelf_hover; }
void ocg_sidebar_shelf_hover_set(int row) { g_shelf_hover = row; }
int  ocg_sidebar_await_webhook(void) { return g_await_webhook; }
void ocg_sidebar_await_webhook_set(int on) { g_await_webhook = on; }
ocg_rectf ocg_sidebar_ws_dot(void) { return g_ws_dot; }
ocg_rectf ocg_sidebar_ws_hdr_btn(void) { return g_ws_hdr_btn; }
ocg_rectf ocg_sidebar_hdr_compose(void) { return g_hdr_compose; }
int  ocg_sidebar_nav_hover(void) { return g_nav_hover; }
void ocg_sidebar_nav_hover_set(int act) { g_nav_hover = act; }
const ocg_navrows *ocg_sidebar_navrows(void) { return g_navrows; }
int  ocg_sidebar_n_navrows(void) { return g_n_navrows; }
void ocg_sidebar_n_navrows_set(int n) { g_n_navrows = n; }
const ocg_moreflyrows *ocg_sidebar_moreflyrows(void) { return g_moreflyrows; }
int ocg_sidebar_n_moreflyrows(void) { return g_n_moreflyrows; }
