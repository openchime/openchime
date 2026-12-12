/* The header and tab strip, the banner, and the find bar. */

#include "ocg/help.h"
#include "ocg/header.h"
#include "ocg/admin.h"
#include "ocg/bars.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/history.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/msgtext.h"
#include "ocg/prefs.h"
#include "ocg/search.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "ocg/workspaces.h"

#define BANNER_H       OCG_UIS(34.0f)

/* The bar's field: a tint of the frame's own colour, no border, a small icon.
 * The rail is dark in every scheme (theme.c, "A scheme is"), so the tint is
 * white and the text the rail's own near-white. */
#define TOPBAR_BOX_H OCG_UIS(26.0f)

#define UNREAD_CHIP_W OCG_UIS(70)

static ocg_rectf g_name_btn;      /* the channel's name: Channel properties */

static void topbar_field_draw(ocg_gfx *rt, const oca_model *m, float W);
static void topbar_help_draw(ocg_gfx *rt, float W);
static void topbar_hist_buttons(ocg_gfx *rt, float x);

static oca_chan_colors g_colors;

static ocg_rectf g_retry_btn;              /* banner action hit-box */

static int  g_banner_on;                     /* banner drawn this frame (arms the hit-box) */

static int  g_banner_action;           /* what the banner's button does (FBA_*) */
static char g_banner_label[64];        /* ... and what it says */

static ocg_rectf g_top_clear;      /* the field's clear button, while it holds text */

static ocg_rectf g_focus_end_btn;  /* the top bar's End focus, while focusing */

static ocg_rectf g_top_help;

static ocg_rectf g_dms_new_btn;       /* the DMs list's header: New message */

static ocg_rectf g_unread_jump;      /* "N new" affordance in the header */

static ocg_rectf g_members_btn;       /* header toggle hit-box */

static ocg_rectf g_addppl_btn;

static ocg_rectf g_hist_back_btn;

static ocg_rectf g_hist_fwd_btn;

static ocg_rectf g_hist_list_btn;   /* History: the recent places */

static ocg_rectf g_tab_r[OCG_TAB_COUNT];  /* tab hit-boxes */

static ocg_rectf g_memchip;           /* header member-count chip */

static ocg_rectf      g_listen_btn;

static ocg_rectf      g_sum_hdr_btn;    /* the header's Summarize (REQ-310) */

static int g_tab_hover = -1;

static char     g_top_ph[160] = "Search messages";

int ocg_header_topbar_click(ocg_window *hwnd, int x, int y) {
    if (ocg_ui_modal_open() || ocg_ui_pal_open()) return 1;
    if (ocg_ui_menu()) { ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1); ocg_menu_submenu_close(); ocg_ui_invalidate(); return 1; }
    if (ocg_draw_in_rect(g_hist_back_btn, x, y)) { ocg_history_hist_go(-1); ocg_ui_invalidate(); return 1; }
    if (ocg_draw_in_rect(g_hist_fwd_btn, x, y))  { ocg_history_hist_go( 1); ocg_ui_invalidate(); return 1; }
    if (ocg_draw_in_rect(g_hist_list_btn, x, y)) { ocg_history_recent_menu_open(g_hist_list_btn.left, 4); return 1; }
    if (ocg_draw_in_rect(g_top_clear, x, y))     { ocg_header_topbar_clear(hwnd); return 1; }
    if (ocg_draw_in_rect(g_top_help, x, y))      { ocg_header_topbar_help_open(); return 1; }
    if (ocg_draw_in_rect(g_focus_end_btn, x, y)) { ocg_ui_command(hwnd, OCG_CMD_FOCUS_END); return 1; }
    return 1;
}

void ocg_header_draw_topbar(ocg_gfx *rt, const oca_model *m, float W) {
    ocg_rectf bar = ocg_draw_rf(0, -OCG_TOPBAR_H, W, 0);
    ocg_draw_fill(rt, bar, OCG_COL_RAIL);
    topbar_hist_buttons(rt, OCG_RAIL_W + OCG_UIS(8));
    topbar_field_draw(rt, m, W);
    topbar_help_draw(rt, W);
    /* Focusing: said, with how long is left and End focus, left of Help. */
    g_focus_end_btn = ocg_draw_rf(0, 0, 0, 0);
    const oca_focus *fo = ocg_ui_focus();
    if (fo->active) {
        char line[64];
        uint64_t now = ocg_ui_wall_ms();
        if (fo->until_ms > now) snprintf(line, sizeof line, "Focusing \xC2\xB7 %llu min left",
                                         (unsigned long long)((fo->until_ms - now + 59999) / 60000));
        else snprintf(line, sizeof line, "Focusing");
        float bh = OCG_UIS(24), by = -OCG_TOPBAR_H + (OCG_TOPBAR_H - bh) / 2;
        float ew = ocg_draw_text_width("End focus", ocg_draw_meta()) + 20;
        float right = g_top_help.left > 0 ? g_top_help.left - 10 : W - 50;
        g_focus_end_btn = ocg_draw_rf(right - ew, by, right, by + bh);
        ocg_draw_chip_r(rt, g_focus_end_btn, "End focus", 0);
        ocg_draw_control("focus.end", "End focus", g_focus_end_btn);
        float lw = ocg_draw_text_width(line, ocg_draw_meta());
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(g_focus_end_btn.left - 10 - lw, by, g_focus_end_btn.left - 6, by + bh),
                      OCG_COL_RAIL_ICON);
    }
}

/* The view's search: messages in a conversation (limited to it) or anywhere
 * else, files in Files, people in People -- one decision, the core's. While a
 * message search's results are up, it stays what it was. */
static void top_target_update(const oca_model *m) {
    if (!m || m->search_open) return;
    int sv = ocg_ui_view() == OCG_VIEW_FILES ? OCA_SV_FILES
           : ocg_ui_view() == OCG_VIEW_DIRECTORY ? OCA_SV_PEOPLE
           : (ocg_ui_main_is_conversation() && ocg_ui_sel()) ? OCA_SV_CONVERSATION : OCA_SV_OTHER;
    oca_search_target t;
    oca_model_search_target(m, sv, ocg_ui_sel(), &t);
    if (t.kind != ocg_search_top_kind() && ocg_field_srch()) {     /* another kind of search: start empty */
        ocg_field_set(ocg_field_srch(), "");
        ocg_files_file_q()[0] = '\0';
        ocg_members_dir_filter()[0] = '\0';
    }
    ocg_search_top_kind_set(t.kind);
    ocg_search_top_scope_set(t.scope);
    snprintf(g_top_ph, sizeof g_top_ph, "%s", t.placeholder);
    if (ocg_field_srch()) ocg_field_srch()->placeholder = g_top_ph;
}

static void topbar_box_draw(ocg_gfx *rt, ocg_rectf box) {
    ocg_draw_fill_round_a(rt, box, OCG_R_CONTROL, 0xFFFFFF, 0.16f);
    float ic = OCG_UIS(14.0f), top = box.top + (box.bottom - box.top - ic) / 2.0f;
    ocg_draw_lucide(rt, OCP_ICON_SEARCH, ocg_draw_rf(box.left + OCG_UIS(9), top, box.left + OCG_UIS(9) + ic, top + ic),
                OCG_COL_RAIL_ICON);
}

static void topbar_field_draw(ocg_gfx *rt, const oca_model *m, float W) {
    top_target_update(m);
    g_top_clear = ocg_draw_rf(0, 0, 0, 0);
    float bw = W * 0.46f;
    if (bw > OCG_UIS(880.0f)) bw = OCG_UIS(880.0f);
    float room = W - 2 * (OCG_RAIL_W + OCG_UIS(80.0f));
    if (bw > room) bw = room;
    if (bw < OCG_UIS(160.0f)) { ocg_search_top_box_set(ocg_draw_rf(0, 0, 0, 0)); return; }
    float by = -OCG_TOPBAR_H + (OCG_TOPBAR_H - TOPBAR_BOX_H) / 2;
    ocg_search_top_box_set(ocg_draw_rf((W - bw) / 2, by, (W + bw) / 2, by + TOPBAR_BOX_H));
    topbar_box_draw(rt, ocg_search_top_box());
    ocg_rectf tb = ocg_field_search_text_box(ocg_search_top_box());
    if (ocg_field_srch() && ocg_field_srch()->len > 0) {
        float cs = TOPBAR_BOX_H - OCG_UIS(6);
        g_top_clear = ocg_draw_rf(ocg_search_top_box().right - OCG_UIS(3) - cs, ocg_search_top_box().top + OCG_UIS(3),
                         ocg_search_top_box().right - OCG_UIS(3), ocg_search_top_box().bottom - OCG_UIS(3));
        if (ocg_draw_in_rect(g_top_clear, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round_a(rt, g_top_clear, OCG_R_CONTROL, 0xFFFFFF, 0.14f);
        float ic = OCG_UIS(12.0f), cx = (g_top_clear.left + g_top_clear.right) / 2, cy = (g_top_clear.top + g_top_clear.bottom) / 2;
        ocg_draw_lucide(rt, OCP_ICON_CLOSE, ocg_draw_rf(cx - ic / 2, cy - ic / 2, cx + ic / 2, cy + ic / 2), OCG_COL_RAIL_ICON);
        tb.right = g_top_clear.left - OCG_UIS(4);
    }
    if (ocg_field_srch()) {
        ocg_field_srch()->ph_ink = OCG_COL_RAIL_ICON; ocg_field_srch()->ph_ink_on = 1;
        ocg_field_draw(rt, ocg_field_srch(), tb, 0xFFFFFF);
    }
}

static void topbar_help_draw(ocg_gfx *rt, float W) {
    float bs = OCG_UIS(28), by = -OCG_TOPBAR_H + (OCG_TOPBAR_H - bs) / 2;
    g_top_help = ocg_draw_rf(W - OCG_UIS(8) - bs, by, W - OCG_UIS(8), by + bs);
    if (ocg_draw_in_rect(g_top_help, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round_a(rt, g_top_help, OCG_R_CONTROL, 0xFFFFFF, 0.12f);
    /* A circled question mark: the ring, and the glyph centred in it. */
    float ic = OCG_UIS(18.0f), cx = (g_top_help.left + g_top_help.right) / 2, cy = (g_top_help.top + g_top_help.bottom) / 2;
    ocg_gfx_ellipse_stroke(rt, cx, cy, ic / 2, ic / 2, OCG_UIS(1.5f), OCG_COL_RAIL_ICON, 1.0f);
    float qw = ocg_draw_text_width("?", ocg_draw_ui());
    ocg_draw_text(rt, "?", ocg_draw_ui(), ocg_draw_rf(cx - qw / 2, g_top_help.top, g_top_help.right, g_top_help.bottom), OCG_COL_RAIL_ICON);
}

void ocg_header_topbar_help_open(void) {
    ocg_menu_n_mi_set(0);
    OCG_MI_ITEM(OCG_HELP_CMD_LIST, "Help articles");
    OCG_MI_ITEM(OCG_HELP_CMD_TOUR, "Show the tour");
    OCG_MI_ITEM(72, "Keyboard shortcuts");
    OCG_MI_ITEM(OCG_ABOUT_CMD_WHATSNEW, "What's new");
    OCG_MI_ITEM(89, "About OpenChime");
    ocg_ui_menu_set(OCG_MENU_WS); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(220);
    ocg_menu_x_set((int)(g_top_help.right - 220)); ocg_menu_y_set(4);
    ocg_ui_invalidate();
}

void ocg_header_topbar_clear(ocg_window *hwnd) {
    if (!ocg_field_srch()) return;
    ocg_field_set(ocg_field_srch(), "");
    if (ocg_field_srch()->changed) ocg_field_srch()->changed(ocg_field_srch());
    ocg_search_open(hwnd);              /* the keyboard stays in the field */
    ocg_ui_invalidate();
}

ocg_rectf ocg_header_find_box(void) {
    return ocg_draw_rf(OCG_RAIL_W + OCG_UIS(10), OCG_EMOJI_HEADER_H + OCG_UIS(6),
              OCG_RAIL_W + OCG_SIDEBAR_W - OCG_UIS(10) - UNREAD_CHIP_W - OCG_UIS(6), OCG_EMOJI_HEADER_H + OCG_UIS(6) + OCG_SEARCH_BOX_H);
}

ocg_rectf ocg_header_unread_chip_box(void) {
    return ocg_draw_rf(OCG_RAIL_W + OCG_SIDEBAR_W - OCG_UIS(10) - UNREAD_CHIP_W, OCG_EMOJI_HEADER_H + OCG_UIS(6),
              OCG_RAIL_W + OCG_SIDEBAR_W - OCG_UIS(10), OCG_EMOJI_HEADER_H + OCG_UIS(36));
}

int ocg_header_find_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (key == OCG_KEY_ESCAPE) { ocg_composer_ed_focus(ocg_bars_main()); return 1; }
    return 0;
}

void ocg_header_find_changed(ocg_field *f) {
    char b[128]; snprintf(b, sizeof b, "%s", f->buf);
    for (char *p = b; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    snprintf(ocg_prefs_find_filter(), OCG_PREFS_FIND_FILTER_CAP, "%s", b);
}

/* Back and forward, at the left of the top bar (above the scene's zero): drawn
 * in every view, dimmed while there is nowhere to go. */
static void topbar_hist_buttons(ocg_gfx *rt, float x) {
    float bs = OCG_UIS(28), by = -OCG_TOPBAR_H + (OCG_TOPBAR_H - bs) / 2;
    g_hist_back_btn = ocg_draw_rf(x, by, x + bs, by + bs);
    g_hist_fwd_btn  = ocg_draw_rf(x + bs + OCG_UIS(2), by, x + 2 * bs + OCG_UIS(2), by + bs);
    for (int k = 0; k < 2; k++) {
        ocg_rectf b = k ? g_hist_fwd_btn : g_hist_back_btn;
        int can = ocg_history_hist_can(k ? 1 : -1);
        if (can && ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round_a(rt, b, OCG_R_CONTROL, 0xFFFFFF, 0.12f);
        const char *ar = k ? "\u2192" : "\u2190";
        float aw = ocg_draw_text_width(ar, ocg_draw_ui()), ax = (b.left + b.right - aw) / 2;
        ocg_draw_text(rt, ar, ocg_draw_ui(), ocg_draw_rf(ax, b.top, b.right, b.bottom),
                  can ? OCG_COL_RAIL_ICON : OCG_COL_FAINT);
    }
    /* History: where you have been, to go straight back to one. */
    g_hist_list_btn = ocg_draw_rf(g_hist_fwd_btn.right + OCG_UIS(2), by, g_hist_fwd_btn.right + OCG_UIS(2) + bs, by + bs);
    ocg_history_list_btn_x_set(g_hist_list_btn.left);   /* where Ctrl+Shift+Y opens the list */
    if (ocg_draw_in_rect(g_hist_list_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y()))
        ocg_draw_fill_round_a(rt, g_hist_list_btn, OCG_R_CONTROL, 0xFFFFFF, 0.12f);
    ocg_draw_lucide(rt, OCP_ICON_CHEVRON_DOWN, ocg_draw_rf(g_hist_list_btn.left + 6, g_hist_list_btn.top + 6,
                                                   g_hist_list_btn.right - 6, g_hist_list_btn.bottom - 6), OCG_COL_RAIL_ICON);
}

/* Back and forward, ahead of a header's title, as a browser's: dimmed while
 * there is nowhere to go. Returns where the title starts.
 *
 * Where a header's title starts: the history buttons moved to the top bar,
 * and the title takes the room they left. */
static float hdr_hist_buttons(ocg_gfx *rt, float x0) {
    (void)rt;
    return x0 + 20;
}

/* The DMs view's person list has a header of its own -- with none, a banner
 * sat under an empty strip: its title, back and forward, and New message. None of a conversation's controls, so their hit-boxes go. */
static void draw_dms_header(ocg_gfx *rt, float x0, float w) {
    g_addppl_btn = g_listen_btn = g_members_btn = g_memchip =
        g_sum_hdr_btn = g_unread_jump = ocg_draw_rf(0, 0, 0, 0);
    ocg_calls_call_hdr_btn_set(ocg_draw_rf(0, 0, 0, 0));
    float tx = hdr_hist_buttons(rt, x0);
    float bh = OCG_UIS(30), by = (OCG_EMOJI_HEADER_H - bh) / 2, right = x0 + w - OCG_UIS(16);
    g_dms_new_btn = ocg_draw_rf(right - ocg_msgtext_call_button_w("New message", OCP_ICON_SQUARE_PEN), by, right, by + bh);
    ocg_msgtext_call_button(rt, g_dms_new_btn, OCP_ICON_SQUARE_PEN, "New message", 0, 0);
    ocg_draw_control("dms.new", "New message", g_dms_new_btn);
    ocg_draw_text(rt, "Direct messages", ocg_draw_title(), ocg_draw_rf(tx, 0, g_dms_new_btn.left - OCG_UIS(12), OCG_EMOJI_HEADER_H), OCG_COL_TEXT);
}

void ocg_header_draw_header(ocg_gfx *rt, const oca_model *m, float x0, float w) {
    ocg_draw_fill(rt, ocg_draw_rf(x0, 0, x0 + w, OCG_EMOJI_HEADER_H), OCG_COL_HEADER);
    ocg_draw_fill(rt, ocg_draw_rf(x0, OCG_EMOJI_HEADER_H - 1, x0 + w, OCG_EMOJI_HEADER_H), OCG_COL_BORDER);
    g_dms_new_btn = ocg_draw_rf(0, 0, 0, 0);
    if (ocg_ui_dm_index_view()) { draw_dms_header(rt, x0, w); return; }
    const oca_channel *c = ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    char title[160] = "OpenChime";
    if (c) ocg_ui_channel_label(m, c, title, sizeof title);
    /* An encrypted DM (PRIVATE-DM.md): a lock before its name, its safety words
     * and End on the right, and nothing that reads its text on the server. */
    const oca_pdm_view *pv = c && c->e2e ? oca_model_pdm((oca_model *)m, c->channel_id) : NULL;
    int e2e = c && c->e2e;
    if (e2e) {
        char t2[200];
        snprintf(t2, sizeof t2, "\xF0\x9F\x94\x92 %s", title);
        snprintf(title, sizeof title, "%s", t2);
    }

    /* Someone typing in this channel's main scroll? -> a subtitle under the
     * title. Typing in one of its threads shows in that thread's pane. */
    char typing[192] = "";
    if (c) {
        uint64_t who[4];
        size_t nt = oca_model_typing(m, ocg_ui_sel(), 0, m->user_id, who, 4);
        if (nt == 1) {
            const char *n1 = oca_model_user_name(m, who[0]);
            snprintf(typing, sizeof typing, "%s is typing…", (n1 && n1[0]) ? n1 : "someone");
        } else if (nt == 2) {
            const char *n1 = oca_model_user_name(m, who[0]), *n2 = oca_model_user_name(m, who[1]);
            snprintf(typing, sizeof typing, "%s and %s are typing…",
                     (n1 && n1[0]) ? n1 : "someone", (n2 && n2[0]) ? n2 : "someone");
        } else if (nt > 2) {
            snprintf(typing, sizeof typing, "several people are typing…");
        }
    }
    /* The topic sits on the header's second line, where Slack puts it — and it
     * yields to a typing indicator, which is transient and more urgent. */
    const char *topic = (c && c->topic && c->topic[0]) ? c->topic : NULL;
    /* A DM with someone out of office (REQ-122) says so where the topic goes. */
    char oo_sub[400];
    if (c && c->kind == OCW_CHANNEL_KIND_DM && c->peer_id && c->peer_id != m->user_id) {
        const oca_member *om = oca_model_ooo_active(m, c->peer_id, ocg_ui_wall_ms());
        if (om) {
            char ol[96];
            oca_model_ooo_label(om, ol, sizeof ol);
            snprintf(oo_sub, sizeof oo_sub, "%s%s%s", ol, om->ooo_message[0] ? " \xE2\x80\x94 " : "",
                     om->ooo_message);
            topic = oo_sub;
        }
    }
    if (c && c->archived) {
        char t2[200];
        snprintf(t2, sizeof t2, "%s  \u00B7  archived", title);
        snprintf(title, sizeof title, "%s", t2);
    }
    /* MEASURE the right-hand cluster before drawing the title, and reserve what it
     * actually needs. A flat 240 was fine at 100% and at Largest text left the
     * title a rect narrower than one word — the header rendered as a bare "#",
     * with the channel's name nowhere on screen. */
    char mc[16] = "";
    if (c && m->chanmem_channel == ocg_ui_sel() && !m->chanmem_loading)
        snprintf(mc, sizeof mc, "%u", (unsigned)m->n_chanmem);
    float cw = OCG_UIS(30) + (mc[0] ? ocg_draw_text_width(mc, ocg_draw_meta()) + OCG_UIS(4) : 0);
    float right_used = OCG_UIS(16) + cw;
    char ulbl[40] = "";
    if (ocg_msgtext_unread_from() && ocg_msgtext_unread_chan() == ocg_ui_sel() && ocg_composer_unread_count() > 0) {
        snprintf(ulbl, sizeof ulbl, "%d new \u2191", ocg_composer_unread_count());
        right_used += ocg_draw_text_width(ulbl, ocg_draw_meta()) + OCG_UIS(22) + OCG_UIS(12);
    }
    if (c && oca_model_calls_available(m)) right_used += OCG_UIS(58);     /* the call button */
    if (c && c->kind != OCW_CHANNEL_KIND_DM) right_used += OCG_UIS(42);  /* Add people */
    if (c && !e2e && oca_model_summarize_available(m))               /* Summarize */
        right_used += OCG_UIS(38) + ocg_draw_text_width("Summarize", ocg_draw_meta()) + OCG_UIS(12);
    if (pv && pv->safety[0]) right_used += ocg_msgtext_call_button_w("Safety words", OCP_ICON_SHIELD) + OCG_UIS(8);
    if (pv && pv->state != OCA_PDM_EV_ENDED) right_used += ocg_msgtext_call_button_w("End", -1) + OCG_UIS(8);
    /* Back and forward, ahead of the title, as a browser's: dimmed while there
     * is nowhere to go. The title starts after them. */
    float tx = x0 + 20;
    if (c) tx = hdr_hist_buttons(rt, x0);
    /* The channel's colour, the person's own, before its name. */
    {
        uint8_t dc = (c && c->kind != OCW_CHANNEL_KIND_DM) ? oca_chan_color_of(&g_colors, c->channel_id) : 0;
        if (dc) {
            ocg_draw_chan_dot(rt, tx, (typing[0] || topic) ? 20.0f : OCG_EMOJI_HEADER_H / 2, dc);
            tx += OCG_CHAN_DOT + OCG_UIS(8.0f);
        }
    }
    float title_r = x0 + w - right_used - OCG_UIS(12);
    if (title_r < tx + OCG_UIS(60)) title_r = tx + OCG_UIS(60);   /* never nothing at all */
    /* A channel's name opens Channel properties (chprops.h); a DM's opens nothing. */
    g_name_btn = ocg_draw_rf(0, 0, 0, 0);
    if (c && c->kind != OCW_CHANNEL_KIND_DM) {
        float nw = ocg_draw_text_width(title, ocg_draw_display()) + OCG_UIS(8);
        float nr = tx + nw < title_r ? tx + nw : title_r;
        g_name_btn = (typing[0] || topic) ? ocg_draw_rf(tx - 4, 6, nr, 34) : ocg_draw_rf(tx - 4, OCG_UIS(10), nr, OCG_EMOJI_HEADER_H - OCG_UIS(10));
        if (ocg_draw_in_rect(g_name_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y()) && !ocg_ui_pointer_blocked())
            ocg_draw_fill_round(rt, g_name_btn, OCG_R_CONTROL, OCG_COL_HOVER);
        char nm[200];
        snprintf(nm, sizeof nm, "%s, channel properties", title);
        ocg_draw_control("header.name", nm, g_name_btn);
    }

    if (typing[0]) {
        ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(tx, 6, title_r, 34), OCG_COL_TEXT);
        ocg_draw_text(rt, typing, ocg_draw_meta(), ocg_draw_rf(tx, 32, title_r, OCG_EMOJI_HEADER_H - 6), OCG_COL_ACCENT);
    } else if (topic) {
        ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(tx, 6, title_r, 34), OCG_COL_TEXT);
        ocg_draw_text(rt, topic, ocg_draw_meta(), ocg_draw_rf(tx, 32, title_r, OCG_EMOJI_HEADER_H - 6), OCG_COL_MUTED);
    } else {
        ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(tx, 0, title_r, OCG_EMOJI_HEADER_H), OCG_COL_TEXT);
    }

    /* Member count chip (right), Slack's shape: an icon and a number rather than
     * the word "Members". The count is the CHANNEL's roster (REQ-031), not the
     * tenant's — which is what the pane beside it used to show. */
    g_memchip = ocg_draw_rf(x0 + w - 16 - cw, 13, x0 + w - 16, OCG_EMOJI_HEADER_H - 13);
    if (ocg_ui_show_members()) ocg_draw_fill_round(rt, g_memchip, OCG_R_CONTROL, OCG_COL_SELECT);
    else                ocg_draw_stroke_round(rt, g_memchip, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    uint32_t mcol = ocg_ui_show_members() ? OCG_COL_TEXT : OCG_COL_MUTED;
    ocg_draw_lucide(rt, OCP_ICON_USER, ocg_draw_rf(g_memchip.left + 5, g_memchip.top + 4,
                                     g_memchip.left + 23, g_memchip.bottom - 4), mcol);
    if (mc[0])
        ocg_draw_text(rt, mc, ocg_draw_meta(), ocg_draw_rf(g_memchip.left + 25, g_memchip.top,
                                      g_memchip.right, g_memchip.bottom), mcol);
    g_members_btn = ocg_draw_rf(0, 0, 0, 0);   /* superseded by the chip */
    {   /* the chip, as a screen reader finds it: what it counts, and whether the pane is open */
        char nm[64];
        snprintf(nm, sizeof nm, "Members%s%s%s", mc[0] ? ", " : "", mc, ocg_ui_show_members() ? ", shown" : "");
        ocg_draw_control("header.members", nm, g_memchip);
    }

    float statr = g_memchip.left - 12;
    /* Add people, beside the count it changes: the members pane opens with the
     * people picker. A DM takes them until it is full; one's own notes and an
     * encrypted one take no one. */
    if (c && (c->kind != OCW_CHANNEL_KIND_DM || oca_model_dm_room(m, c))) {
        g_addppl_btn = ocg_draw_rf(statr - OCG_UIS(30), 13, statr, OCG_EMOJI_HEADER_H - 13);
        int hot = ocg_draw_in_rect(g_addppl_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hot) ocg_draw_fill_round(rt, g_addppl_btn, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_stroke_round(rt, g_addppl_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        float ic = OCG_UIS(18), cx = (g_addppl_btn.left + g_addppl_btn.right) / 2,
              cy = (g_addppl_btn.top + g_addppl_btn.bottom) / 2;
        /* The same icon as the members pane's Add person: both open the picker. */
        ocg_draw_lucide(rt, OCP_ICON_PERSON_ADD, ocg_draw_rf(cx - ic / 2, cy - ic / 2, cx + ic / 2, cy + ic / 2),
                    hot ? OCG_COL_TEXT : OCG_COL_MUTED);
        statr = g_addppl_btn.left - 12;
    } else {
        g_addppl_btn = ocg_draw_rf(0, 0, 0, 0);
    }
    /* Talking mode (REQ-291): one button, and it means "read this conversation to
     * me from now on". Shown only where the daemon speaks (REQ-295), so a client
     * against a daemon without read-aloud has no dead control. Lit while it is
     * on, with what is still waiting to be read. */
    /* Calls (REQ-301): start one here, or -- lit, with how many are in it --
     * go to the one going on. Only where the daemon carries calls, and, with
     * none going on, only for someone the channel lets start one. */
    if (m && oca_model_calls_available(m) && c && c->kind != OCW_CHANNEL_KIND_SEARCH &&
        (oca_model_call_from(m, ocg_ui_sel()) || oca_model_may_call(m, ocg_ui_sel()))) {
        const oca_call_view *cv = oca_model_call_from(m, ocg_ui_sel());
        int mine = ocg_ui_call_here(m) && m->call.from_channel == ocg_ui_sel();
        char cn[8] = "";
        if (cv) snprintf(cn, sizeof cn, "%u", (unsigned)cv->n_parts);
        float bw = OCG_UIS(30) + (cn[0] ? ocg_draw_text_width(cn, ocg_draw_meta()) + OCG_UIS(4) : 0);
        ocg_calls_call_hdr_btn_set(ocg_draw_rf(statr - bw, 13, statr, OCG_EMOJI_HEADER_H - 13));
        if (cv) ocg_draw_fill_round(rt, ocg_calls_call_hdr_btn(), OCG_R_CONTROL, mine ? OCG_COL_ONLINE : OCG_COL_ACCENT);
        else    ocg_draw_stroke_round(rt, ocg_calls_call_hdr_btn(), OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        uint32_t ccol = cv ? OCG_COL_ON_ACCENT : OCG_COL_MUTED;
        ocg_draw_lucide(rt, OCP_ICON_PHONE, ocg_draw_rf(ocg_calls_call_hdr_btn().left + 5, ocg_calls_call_hdr_btn().top + 4,
                                          ocg_calls_call_hdr_btn().left + 23, ocg_calls_call_hdr_btn().bottom - 4), ccol);
        if (cn[0])
            ocg_draw_text(rt, cn, ocg_draw_meta(), ocg_draw_rf(ocg_calls_call_hdr_btn().left + 25, ocg_calls_call_hdr_btn().top,
                                          ocg_calls_call_hdr_btn().right, ocg_calls_call_hdr_btn().bottom), ccol);
        statr = ocg_calls_call_hdr_btn().left - 12;
    } else {
        ocg_calls_call_hdr_btn_set(ocg_draw_rf(0, 0, 0, 0));
    }
    if (m && oca_model_tts_available(m) && c && !e2e) {
        int on = oca_model_listening_channel(m) == ocg_ui_sel();
        char lq[8] = "";
        if (on && oca_model_listen_queued(m)) snprintf(lq, sizeof lq, "%u", (unsigned)oca_model_listen_queued(m));
        float lw = OCG_UIS(30) + (lq[0] ? ocg_draw_text_width(lq, ocg_draw_meta()) + OCG_UIS(4) : 0);
        g_listen_btn = ocg_draw_rf(statr - lw, 13, statr, OCG_EMOJI_HEADER_H - 13);
        if (on) ocg_draw_fill_round(rt, g_listen_btn, OCG_R_CONTROL, OCG_COL_ACCENT);
        else    ocg_draw_stroke_round(rt, g_listen_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        uint32_t lcol = on ? OCG_COL_ON_ACCENT : OCG_COL_MUTED;
        ocg_draw_lucide(rt, on ? OCP_ICON_VOLUME : OCP_ICON_MUTE,
                    ocg_draw_rf(g_listen_btn.left + 5, g_listen_btn.top + 4,
                       g_listen_btn.left + 23, g_listen_btn.bottom - 4), lcol);
        if (lq[0])
            ocg_draw_text(rt, lq, ocg_draw_meta(), ocg_draw_rf(g_listen_btn.left + 25, g_listen_btn.top,
                                          g_listen_btn.right, g_listen_btn.bottom), lcol);
        statr = g_listen_btn.left - 12;
    } else {
        g_listen_btn = ocg_draw_rf(0, 0, 0, 0);
    }
    /* Summarize (REQ-310): the spans, in a menu under it -- only where the
     * daemon summarizes, so a client against one that does not has no dead
     * control. Lit while its menu is open. */
    if (m && c && !e2e && oca_model_summarize_available(m)) {
        float sw = OCG_UIS(38) + ocg_draw_text_width("Summarize", ocg_draw_meta());
        g_sum_hdr_btn = ocg_draw_rf(statr - sw, 13, statr, OCG_EMOJI_HEADER_H - 13);
        int hot = ocg_draw_in_rect(g_sum_hdr_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y()) || ocg_ui_menu() == OCG_MENU_SUMMARIZE;
        if (hot) ocg_draw_fill_round(rt, g_sum_hdr_btn, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_stroke_round(rt, g_sum_hdr_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        uint32_t scol = hot ? OCG_COL_TEXT : OCG_COL_MUTED;
        ocg_draw_lucide(rt, OCP_ICON_SPARKLES, ocg_draw_rf(g_sum_hdr_btn.left + 6, g_sum_hdr_btn.top + 5,
                                             g_sum_hdr_btn.left + 22, g_sum_hdr_btn.bottom - 5), scol);
        ocg_draw_text(rt, "Summarize", ocg_draw_meta(), ocg_draw_rf(g_sum_hdr_btn.left + 28, g_sum_hdr_btn.top,
                                              g_sum_hdr_btn.right, g_sum_hdr_btn.bottom), scol);
        statr = g_sum_hdr_btn.left - 12;
    } else {
        g_sum_hdr_btn = ocg_draw_rf(0, 0, 0, 0);
    }

    /* An encrypted DM's own two: End while it is going, and its safety words. */
    if (pv && pv->state != OCA_PDM_EV_ENDED) {
        float bh = OCG_UIS(30), by = (OCG_EMOJI_HEADER_H - bh) / 2;
        ocg_rectf b = ocg_draw_rf(statr - ocg_msgtext_call_button_w("End", -1), by, statr, by + bh);
        ocg_msgtext_call_button(rt, b, -1, "End", 0, 2);
        ocg_msgtext_call_btn_add(b, OCG_PD_CLOSE, "pdm.end", "End the encrypted conversation");
        statr = b.left - OCG_UIS(8);
    }
    if (pv && pv->safety[0]) {
        float bh = OCG_UIS(30), by = (OCG_EMOJI_HEADER_H - bh) / 2;
        ocg_rectf b = ocg_draw_rf(statr - ocg_msgtext_call_button_w("Safety words", OCP_ICON_SHIELD), by, statr, by + bh);
        ocg_msgtext_call_button(rt, b, OCP_ICON_SHIELD, "Safety words", 0, 0);
        ocg_msgtext_call_btn_add(b, OCG_PD_SAFETY, "pdm.safety", "Safety words");
        statr = b.left - OCG_UIS(8);
    }

    if (ulbl[0]) {
        const char *lbl = ulbl;
        float bw = ocg_draw_text_width(lbl, ocg_draw_meta()) + OCG_UIS(22);
        g_unread_jump = ocg_draw_rf(statr - bw, 14, statr, OCG_EMOJI_HEADER_H - 14);
        ocg_draw_fill_round(rt, g_unread_jump, OCG_R_PILL, OCG_COL_DANGER);
        {   /* As a control (REQ-290): it was drawn and clickable and absent from the tree. */
            char an[64];
            snprintf(an, sizeof an, "%d new: go to the first unread", ocg_composer_unread_count());
            ocg_draw_control("header.unread", an, g_unread_jump);
        }
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, lbl, ocg_draw_meta(), g_unread_jump, OCG_COL_ON_ACCENT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        statr = g_unread_jump.left - 12;
    } else {
        g_unread_jump = ocg_draw_rf(0, 0, 0, 0);
    }

    /* No connection text here any more: it is workspace state, shown on
     * the workspace name, and the banner below carries the detail when it
     * matters. `statr` survives because the unread-jump pill positions off it. */
    (void)statr;
}

/* ---- A channel's bookmarks, beside the tabs ---- */

static ocg_bm_chip g_bm[OCW_MAX_BOOKMARKS];
static int         g_n_bm;
static ocg_rectf   g_bm_more_r, g_bm_add_r;

/* The bookmarks shown as tabs, where each was drawn. */
static ocg_bm_chip g_ltab[OCW_MAX_TAB_BOOKMARKS];
static int         g_n_ltab;
const ocg_bm_chip *ocg_header_link_tabs(int *n) { if (n) *n = g_n_ltab; return g_ltab; }

static float ltab_label_w(const oca_bookmark *b) {
    float w = ocg_draw_text_width(b->title, ocg_draw_ui());
    return w > OCG_UIS(140) ? OCG_UIS(140) : w;
}

const ocg_bm_chip *ocg_header_bm_chips(int *n) { if (n) *n = g_n_bm; return g_bm; }
ocg_rectf ocg_header_bm_more(void) { return g_bm_more_r; }
ocg_rectf ocg_header_bm_add(void) { return g_bm_add_r; }

int ocg_header_bm_may_edit(const oca_model *m, const oca_channel *c) {
    if (!m || !c || c->kind != OCW_CHANNEL_KIND || c->e2e) return 0;
    if (ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) return 1;
    for (uint16_t i = 0; i < c->n_managers; i++) if (c->managers[i] == m->user_id) return 1;
    return 0;
}

/* From `left` to `right` on the tab row: as many chips as fit, then "+N", then +. */
static void bm_draw(ocg_gfx *rt, const oca_model *m, const oca_channel *c, float left, float right) {
    g_n_bm = 0;
    g_bm_more_r = g_bm_add_r = ocg_draw_rf(0, 0, 0, 0);
    if (!c || c->kind != OCW_CHANNEL_KIND || c->e2e) return;
    int edit = ocg_header_bm_may_edit(m, c), n = 0, at[OCW_MAX_BOOKMARKS];
    for (int i = 0; i < c->n_bookmarks && n < (int)OCW_MAX_BOOKMARKS; i++) if (!c->bookmarks[i].as_tab) at[n++] = i;   /* the tabs are tabs */
    if (!n && !edit) return;
    float top = OCG_EMOJI_HEADER_H + OCG_UIS(8), bot = OCG_EMOJI_HEADER_H + OCG_TABBAR_H - OCG_UIS(8);
    float addw = edit ? OCG_UIS(28) : 0, morew = OCG_UIS(40), gap = OCG_UIS(4);
    if (n) ocg_draw_fill(rt, ocg_draw_rf(left - 6, top + 2, left - 5, bot - 2), OCG_COL_BORDER);   /* apart from the tabs */
    float x = left;
    int shown = 0;
    for (int i = 0; i < n; i++) {
        char lbl[OCW_MAX_BOOKMARK_TITLE + 8];
        const oca_bookmark *bm = &c->bookmarks[at[i]];
        snprintf(lbl, sizeof lbl, "%s", bm->title);
        float tw = ocg_draw_text_width(lbl, ocg_draw_meta());
        if (tw > OCG_UIS(140)) tw = OCG_UIS(140);
        float cw = OCG_UIS(26) + tw + OCG_UIS(10);
        float room = right - addw - (i + 1 < n ? morew + gap : 0);
        if (x + cw > room) break;
        ocg_rectf r = ocg_draw_rf(x, top, x + cw, bot);
        int hov = !ocg_ui_pointer_blocked() && ocg_draw_in_rect(r, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, r, OCG_R_CONTROL, hov ? OCG_COL_HOVER : OCG_COL_BASE);
        ocg_draw_lucide(rt, OCP_ICON_BOOKMARK, ocg_draw_rf(r.left + 6, r.top + 4, r.left + 20, r.bottom - 4), OCG_COL_MUTED);
        ocg_draw_text(rt, lbl, ocg_draw_meta(), ocg_draw_rf(r.left + OCG_UIS(26), r.top + 2, r.right - 4, r.bottom), OCG_COL_TEXT);
        g_bm[g_n_bm].r = r; g_bm[g_n_bm].ix = at[i]; g_n_bm++;
        char aid[32], nm[OCW_MAX_BOOKMARK_TITLE + 160];
        snprintf(aid, sizeof aid, "bookmark.%d", i);
        snprintf(nm, sizeof nm, "Bookmark: %s", bm->title);
        ocg_draw_control(aid, nm, r);
        x = r.right + gap;
        shown++;
    }
    if (shown < n) {
        /* "+N" after the chips that fit; with none fitting (a narrow pane),
         * the bookmarks named as such, so the pill says what it holds. */
        char more[32];
        if (shown) snprintf(more, sizeof more, "+%d", n - shown);
        else       snprintf(more, sizeof more, "%d bookmark%s", n, n == 1 ? "" : "s");
        float mw = shown ? morew : OCG_UIS(26) + ocg_draw_text_width(more, ocg_draw_meta()) + OCG_UIS(10);
        if (!shown && x + mw > right - addw) {   /* no room for the words: the mark and the count */
            snprintf(more, sizeof more, "%d", n);
            mw = OCG_UIS(26) + ocg_draw_text_width(more, ocg_draw_meta()) + OCG_UIS(10);
        }
        g_bm_more_r = ocg_draw_rf(x, top, x + mw, bot);
        ocg_draw_fill_round(rt, g_bm_more_r, OCG_R_CONTROL, OCG_COL_HOVER);
        if (shown) {
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, more, ocg_draw_meta(), ocg_draw_rf(g_bm_more_r.left, g_bm_more_r.top + 2, g_bm_more_r.right, g_bm_more_r.bottom), OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        } else {
            ocg_draw_lucide(rt, OCP_ICON_BOOKMARK, ocg_draw_rf(g_bm_more_r.left + 6, g_bm_more_r.top + 4, g_bm_more_r.left + 20, g_bm_more_r.bottom - 4), OCG_COL_MUTED);
            ocg_draw_text(rt, more, ocg_draw_meta(), ocg_draw_rf(g_bm_more_r.left + OCG_UIS(26), g_bm_more_r.top + 2, g_bm_more_r.right - 4, g_bm_more_r.bottom), OCG_COL_TEXT);
        }
        char nm[48];
        if (shown) snprintf(nm, sizeof nm, "%d more bookmarks", n - shown);
        else       snprintf(nm, sizeof nm, "Bookmarks: %d", n);
        ocg_draw_control("bookmark.more", nm, g_bm_more_r);
        x = g_bm_more_r.right + gap;
    }
    if (edit) {
        g_bm_add_r = ocg_draw_rf(x, top, x + OCG_UIS(24), bot);
        int hov = !ocg_ui_pointer_blocked() && ocg_draw_in_rect(g_bm_add_r, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
        if (hov) ocg_draw_fill_round(rt, g_bm_add_r, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_lucide(rt, OCP_ICON_PLUS, ocg_draw_rf(g_bm_add_r.left + 4, g_bm_add_r.top + 4, g_bm_add_r.right - 4, g_bm_add_r.bottom - 4), OCG_COL_MUTED);
        ocg_draw_control("bookmark.add", "Add a bookmark", g_bm_add_r);
    }
}

float ocg_header_draw_tabbar(ocg_gfx *rt, const oca_model *m, float x0, float w) {
    for (int i = 0; i < OCG_TAB_COUNT; i++) g_tab_r[i] = ocg_draw_rf(0, 0, 0, 0);
    g_n_ltab = 0;
    if (!ocg_ui_sel() || !oca_model_channel((oca_model *)m, ocg_ui_sel())) return 0;
    /* The tab open here is gone -- hidden, or its bookmark taken away: Messages. */
    if (!ocg_ui_tab_applies(oca_model_channel((oca_model *)m, ocg_ui_sel()), ocg_ui_tab())) ocg_ui_select_tab(OCG_TAB_MESSAGES);

    ocg_draw_fill(rt, ocg_draw_rf(x0, OCG_EMOJI_HEADER_H, x0 + w, OCG_EMOJI_HEADER_H + OCG_TABBAR_H), OCG_COL_HEADER);
    ocg_draw_fill(rt, ocg_draw_rf(x0, OCG_EMOJI_HEADER_H + OCG_TABBAR_H - 1, x0 + w, OCG_EMOJI_HEADER_H + OCG_TABBAR_H), OCG_COL_BORDER);

    static const struct { const char *label; int icon; } TABS[OCG_TAB_COUNT] = {
        { "Messages",      OCP_ICON_DMS  },
        { "Files & links", OCP_ICON_FILE },
        { "Pins",          OCP_ICON_PIN  },
        { "About",         OCP_ICON_SETTINGS },
    };
    const oca_channel *tc = oca_model_channel((oca_model *)m, ocg_ui_sel());

    /* THE STRIP FITS THE WIDTH IT IS GIVEN, or it stops showing labels.
     *
     * `tx` used to advance by each tab's measured width with nothing checking
     * it against the pane's right edge, so once the labels grew past 100% the
     * last tabs were laid out beyond it: "About" cut mid-word with no ellipsis
     * to say it had been cut, and at larger scales drawn entirely off the
     * window -- present, clickable in principle, and unreachable.
     *
     * Nothing here scrolls sideways, so running past the right edge is not
     * "below the fold", it is a control placed where it cannot be used. The
     * strip therefore measures the whole run first and drops to icons when the
     * labelled form does not fit, keeping the label on the SELECTED tab so the
     * strip still says where you are. An icon row is a smaller thing to read
     * than a truncated word, and every tab stays reachable, which is the part
     * that was actually broken. */
    float avail = w - 32;
    float need_full = 0, need_icons = 0;
    for (int i = 0; i < OCG_TAB_COUNT; i++) {
        if (!ocg_ui_tab_applies(tc, i)) continue;
        need_full  += 26 + ocg_draw_text_width(TABS[i].label, ocg_draw_ui()) + 16 + 4;
        need_icons += 34 + 4;
        if (ocg_ui_tab() == i) need_icons += ocg_draw_text_width(TABS[i].label, ocg_draw_ui()) + 8;
    }
    for (int i = 0; tc && i < tc->n_bookmarks; i++) {
        if (!tc->bookmarks[i].as_tab) continue;
        float lw = ltab_label_w(&tc->bookmarks[i]);
        need_full  += 26 + lw + 16 + 4;
        need_icons += 34 + 4;
        if (ocg_ui_tab() == OCG_TAB_LINK && ocg_ui_tab_link() == tc->bookmarks[i].id) need_icons += lw + 8;
    }
    /* Two thresholds, not one. Keeping the label on the SELECTED tab is worth a
     * tier of its own -- an icon row says nothing about where you are -- but it
     * is not worth pushing the last tab off the window, which is what happened
     * when only the first threshold was checked: the icons fitted, the selected
     * label did not, and the strip ran past the edge anyway. */
    int labels = (need_full <= avail);
    int sel_label = labels || (need_icons <= avail);

    float tx = x0 + 16;
    for (int i = 0; i < OCG_TAB_COUNT; i++) {
        if (!ocg_ui_tab_applies(tc, i)) continue;      /* leaves g_tab_r[i] zeroed above */
        int on = (ocg_ui_tab() == i);
        int show_label = labels || (on && sel_label);
        float tw = show_label ? 26 + ocg_draw_text_width(TABS[i].label, ocg_draw_ui()) + 16 : 34;
        ocg_rectf r = ocg_draw_rf(tx, OCG_EMOJI_HEADER_H + 2, tx + tw, OCG_EMOJI_HEADER_H + OCG_TABBAR_H - 1);
        uint32_t col = on ? OCG_COL_TEXT : OCG_COL_MUTED;
        if (g_tab_hover == i && !on) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
        float ix = show_label ? r.left + 6 : r.left + 9;
        ocg_draw_lucide(rt, TABS[i].icon, ocg_draw_rf(ix, r.top + 8, ix + 16, r.bottom - 8), col);
        if (show_label)
            ocg_draw_text(rt, TABS[i].label, ocg_draw_ui(), ocg_draw_rf(r.left + 26, r.top, r.right, r.bottom), col);
        /* The selected tab is marked by an underline on the strip's own border,
         * which is how a tab reads as a tab rather than as a button. */
        if (on) ocg_draw_fill(rt, ocg_draw_rf(r.left + 4, r.bottom - 2, r.right - 4, r.bottom), OCG_COL_ACCENT);
        g_tab_r[i] = r;
        {   /* A tab a screen reader reaches and presses, named in full even as an icon. */
            static const char *const AID[OCG_TAB_COUNT] = { "tab.messages", "tab.files", "tab.pins", "tab.about" };
            char nm[64];
            snprintf(nm, sizeof nm, "%s%s", TABS[i].label, on ? ", selected" : "");
            ocg_draw_control(AID[i], nm, r);
        }
        tx = r.right + 4;
    }
    for (int i = 0; tc && i < tc->n_bookmarks && g_n_ltab < (int)OCW_MAX_TAB_BOOKMARKS; i++) {
        const oca_bookmark *b = &tc->bookmarks[i];
        if (!b->as_tab) continue;
        int on = ocg_ui_tab() == OCG_TAB_LINK && ocg_ui_tab_link() == b->id, show_label = labels || (on && sel_label);
        float lw = ltab_label_w(b);
        ocg_rectf r = ocg_draw_rf(tx, OCG_EMOJI_HEADER_H + 2, tx + (show_label ? 26 + lw + 16 : 34), OCG_EMOJI_HEADER_H + OCG_TABBAR_H - 1);
        uint32_t col = on ? OCG_COL_TEXT : OCG_COL_MUTED;
        int hov = !ocg_ui_pointer_blocked() && ocg_draw_in_rect(r, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
        if (hov && !on) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
        float ix = show_label ? r.left + 6 : r.left + 9;
        ocg_draw_lucide(rt, OCP_ICON_BOOKMARK, ocg_draw_rf(ix, r.top + 8, ix + 16, r.bottom - 8), col);
        if (show_label) ocg_draw_text(rt, b->title, ocg_draw_ui(), ocg_draw_rf(r.left + 26, r.top, r.left + 26 + lw + 2, r.bottom), col);
        if (on) ocg_draw_fill(rt, ocg_draw_rf(r.left + 4, r.bottom - 2, r.right - 4, r.bottom), OCG_COL_ACCENT);
        char aid[32], nm[OCW_MAX_BOOKMARK_TITLE + 16];
        snprintf(aid, sizeof aid, "tab.link.%d", g_n_ltab);
        snprintf(nm, sizeof nm, "%s%s", b->title, on ? ", selected" : "");
        ocg_draw_control(aid, nm, r);
        g_ltab[g_n_ltab].r = r; g_ltab[g_n_ltab].ix = i; g_n_ltab++;
        tx = r.right + 4;
    }
    bm_draw(rt, m, tc, tx + 8, x0 + w - 16);
    return OCG_TABBAR_H;
}

float ocg_header_draw_banner(ocg_gfx *rt, const oca_model *m, float x0, float w, float top_off) {
    (void)m;
    g_banner_on = 0;
    const ocp_fb_banner *b = ocp_fb_banner_top(ocg_feedback_fb());
    if (!b) return 0;
    uint32_t accent = b->severity == OCP_FB_ERROR ? OCG_COL_DANGER
                    : b->severity == OCP_FB_WARN  ? OCG_COL_AWAY : OCG_COL_NOTICE;
    ocg_rectf r = ocg_draw_rf(x0, OCG_EMOJI_HEADER_H + top_off, x0 + w, OCG_EMOJI_HEADER_H + top_off + BANNER_H);
    ocg_draw_fill(rt, r, OCG_COL_SIDEBAR);
    ocg_draw_fill(rt, ocg_draw_rf(x0, r.top, x0 + 3, r.bottom), accent);          /* status edge */
    ocg_draw_fill(rt, ocg_draw_rf(x0, r.bottom - 1, x0 + w, r.bottom), OCG_COL_BORDER);
    ocg_draw_lucide(rt, b->severity == OCP_FB_INFO ? OCP_ICON_INFO : OCP_ICON_ALERT,
                ocg_draw_rf(x0 + 14, r.top + (BANNER_H - 16) / 2, x0 + 30, r.top + (BANNER_H + 16) / 2), accent);
    float text_right = x0 + w - 14;
    g_retry_btn = ocg_draw_rf(0, 0, 0, 0);
    if (b->action[0]) {
        float bw = ocg_draw_text_width(b->action, ocg_draw_meta()) + 28;
        g_retry_btn = ocg_draw_rf(x0 + w - 14 - bw, r.top + 5, x0 + w - 14, r.bottom - 5);
        ocg_draw_fill_round(rt, g_retry_btn, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_retry_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, b->action, ocg_draw_meta(), g_retry_btn, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        text_right = g_retry_btn.left - 12;
    }
    ocg_draw_text(rt, b->text, ocg_draw_meta(), ocg_draw_rf(x0 + 38, r.top, text_right, r.bottom), accent);
    g_banner_action = b->action_id;
    snprintf(g_banner_label, sizeof g_banner_label, "%s", b->action);
    g_banner_on = 1;
    return BANNER_H;
}

/* This component's state, as the other components reach it. */
oca_chan_colors *ocg_header_colors(void) { return &g_colors; }
ocg_rectf ocg_header_retry_btn(void) { return g_retry_btn; }
ocg_rectf ocg_header_name_btn(void) { return g_name_btn; }
int  ocg_header_banner_on(void) { return g_banner_on; }
void ocg_header_banner_on_set(int on) { g_banner_on = on; }
int  ocg_header_banner_action(void) { return g_banner_action; }
const char *ocg_header_banner_label(void) { return g_banner_label; }
ocg_rectf ocg_header_top_clear(void) { return g_top_clear; }
ocg_rectf ocg_header_top_help(void) { return g_top_help; }
ocg_rectf ocg_header_dms_new_btn(void) { return g_dms_new_btn; }
ocg_rectf ocg_header_unread_jump(void) { return g_unread_jump; }
ocg_rectf ocg_header_members_btn(void) { return g_members_btn; }
ocg_rectf ocg_header_addppl_btn(void) { return g_addppl_btn; }
ocg_rectf ocg_header_hist_back_btn(void) { return g_hist_back_btn; }
ocg_rectf ocg_header_hist_fwd_btn(void) { return g_hist_fwd_btn; }
ocg_rectf ocg_header_hist_list_btn(void) { return g_hist_list_btn; }
const ocg_rectf *ocg_header_tab_r(void) { return g_tab_r; }
ocg_rectf ocg_header_memchip(void) { return g_memchip; }
void      ocg_header_memchip_set(ocg_rectf r) { g_memchip = r; }
ocg_rectf ocg_header_listen_btn(void) { return g_listen_btn; }
void      ocg_header_listen_btn_set(ocg_rectf r) { g_listen_btn = r; }
ocg_rectf ocg_header_sum_hdr_btn(void) { return g_sum_hdr_btn; }
int  ocg_header_tab_hover(void) { return g_tab_hover; }
void ocg_header_tab_hover_set(int tab) { g_tab_hover = tab; }
const char *ocg_header_top_ph(void) { return g_top_ph; }
