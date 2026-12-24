/* The composer: New message and its target picker (REQ-229). */

#include "ocg/composer.h"
#include "ocg/composer.priv.h"
#include "ocg/bars.h"
#include "ocg/crash.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

static ocg_rectf g_nm_ed;

static uint64_t g_group_pending[OCW_MAX_GROUP_DM];

static int      g_n_group_pending;

static ocg_tgt_chip g_tgt_chip[OCG_TGT_CHIPS_MAX];

static int   g_n_tgt_chip;

static int   g_tgt_chip_armed;

static float g_tgt_qx;            /* where the query's text starts */

static float g_tgt_qy;

static int   g_tgt_top;                     /* first visible match, for the wheel */

static ocg_rectf g_tgt_list;                    /* the floating list, for hit-testing */

static ocg_rectf g_tgt_chip_r[OCG_TGT_CHIPS_MAX];   /* each chip's whole rect, wrapped */

static oca_target g_tgt[OCG_TGT_MAX];

static int   g_n_tgt;

static int   g_tgt_sel;

static ocg_rectf g_tgt_rows[OCG_TGT_MAX];

static ocg_rectf g_tgt_chip_x[OCG_TGT_CHIPS_MAX];

static ocg_rectf g_tgt_box;

static int         g_nm_e2e;

static ocg_rectf       g_nm_e2e_r;

static uint64_t    g_nm_wait_uid;          /* a DM we asked for, to send into */

/* A suggestion that is an address outside, not somebody here. */
#define TGT_BY_EMAIL UINT64_MAX
static char       *g_nm_pending;

static uint64_t   g_nm_pending_at;   /* when it was handed over, for the deadline */

static uint64_t    g_nm_pending_when; /* 0 to send on arrival, else the scheduled time */

static ocg_rectf g_mem_pick_add;

static ocg_rectf g_mem_pick_cancel;
/* The picker's list held back until something is typed: opened for a channel
 * just made, where it would cover Add and Skip before anyone was asked for. */
static int g_tgt_quiet;
void ocg_composer_tgt_quiet_set(int v) { g_tgt_quiet = v; }

static uint64_t g_grp_sel;

static ocg_rectf    g_grp_add_btn;

static int      g_tgt_host;

static int      g_mem_mode;

static uint64_t g_mem_mode_cid;

void ocg_composer_draft_restore(uint64_t cid) {
    const oca_model *m = ocg_ui_model();
    const char *d = m ? oca_model_draft(m, cid, 0) : NULL;
    if (d && d[0]) {
        ocg_composer_ed_set_md(d);                                /* caret lands at the end; tables as cards */
        ocg_composer_draft_sent_cid_set(cid);
        ocg_composer_ed_get(ocg_composer_draft_sent(), OCG_DRAFT_TEXT_MAX);
    } else {
        ocg_composer_ed_clear();
        ocg_composer_draft_sent_cid_set(cid);
        ocg_composer_draft_sent()[0] = 0;
    }
    ocg_composer_draft_dirty_set(0);
    if (ocg_bars_main() && ocg_composer_refit(ocg_bars_main())) ocg_ui_invalidate();
}

int ocg_composer_grp_pick_has_keys(void) {
    return ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_GROUPS && g_grp_sel &&
           g_tgt_host == OCG_TGT_HOST_GROUP && ocg_composer_grp_pick_focus();
}

/* A chip's words: #channel, or @person -- and, for a person out of office
 * (REQ-122), until when, so who will not answer is seen as they are picked. */
static void tgt_chip_label(int i, char *out, size_t cap) {
    const oca_model *m = ocg_ui_model();
    const oca_member *u = (!g_tgt_chip[i].is_channel && m)
                       ? oca_model_ooo_active(m, g_tgt_chip[i].id, (uint64_t)ocg_ui_app_time() * 1000u) : NULL;
    char ol[96] = "";
    if (u) oca_model_ooo_label(u, ol, sizeof ol);
    /* The same words as everywhere else: "Out of office until 3 Dec". */
    snprintf(out, cap, "%s%s%s%s", g_tgt_chip[i].is_channel ? "#" : "@", g_tgt_chip[i].name,
             ol[0] ? " \xC2\xB7 " : "", ol);
}

const oca_member *ocg_composer_tgt_ooo_member(const oca_model *m, uint64_t now) {
    for (int i = 0; m && i < g_n_tgt_chip; i++) {
        if (g_tgt_chip[i].is_channel || g_tgt_chip[i].id == m->user_id) continue;
        const oca_member *u = oca_model_ooo_active(m, g_tgt_chip[i].id, now);
        if (u) return u;
    }
    return NULL;
}

void ocg_composer_tgt_clear(void) {
    g_n_tgt_chip = 0; ocg_field_tf_clear(ocg_composer_tgt_q()); g_n_tgt = 0; g_tgt_sel = 0;
}

void ocg_composer_tgt_touch(void) {
    if (g_tgt_host != OCG_TGT_HOST_NEWMSG) return;     /* a group's picker has no draft */
    ocg_composer_draft_dirty_set(1); ocg_composer_draft_touch_ms_set(ocg_ui_now_ms());
}

int ocg_composer_tgt_ci_has(const char *s, const char *needle) {
    if (!needle[0]) return 1;
    if (!s) return 0;
    size_t nl = strlen(needle);
    for (; *s; s++) {
        size_t i = 0;
        while (i < nl && s[i] && tolower((unsigned char)s[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return 1;
    }
    return 0;
}

void ocg_composer_tgt_rebuild(void) {
    const oca_model *m = ocg_ui_model();
    if (g_tgt_host == OCG_TGT_HOST_CHANNEL) {
        /* People only, and none already in the channel -- which is what its
         * roster says, so nobody is offered who is there already, directly or
         * through a group. You are always a member, and the shared list leaves
         * you out anyway. */
        char q[sizeof ocg_composer_tgt_q()->buf + 2];
        snprintf(q, sizeof q, "@%s", ocg_composer_tgt_q()->buf[0] == '@' ? ocg_composer_tgt_q()->buf + 1 : ocg_composer_tgt_q()->buf);
        oca_target all[OCG_TGT_MAX * 4];
        int n = m ? (int)oca_complete_targets(m, q, all, OCG_TGT_MAX * 4) : 0;
        g_n_tgt = 0;
        for (int i = 0; i < n && g_n_tgt < OCG_TGT_MAX; i++) {
            int in = 0;
            for (size_t k = 0; m && m->chanmem_channel == g_mem_mode_cid && k < m->n_chanmem; k++)
                if (m->chanmem[k].user_id == all[i].id) { in = 1; break; }
            /* An agent is put in a channel by an owner or an admin alone
             * (docs/details/MCP.md §6), so only they are offered one. */
            int agent = !all[i].is_channel && oca_model_user_is_agent(m, all[i].id);
            if (agent && ocg_ui_self_role(m) < OCW_ROLE_ADMIN) continue;
            if (agent) snprintf(all[i].sub, sizeof all[i].sub, "Agent");
            if (!all[i].is_channel && !in) g_tgt[g_n_tgt++] = all[i];
        }
    } else if (g_tgt_host == OCG_TGT_HOST_GROUP) {
        /* People only, and none already in the group: '@' is the query's own
         * way of saying people, so the ranking is the one New message uses. */
        char q[sizeof ocg_composer_tgt_q()->buf + 2];
        snprintf(q, sizeof q, "@%s", ocg_composer_tgt_q()->buf[0] == '@' ? ocg_composer_tgt_q()->buf + 1 : ocg_composer_tgt_q()->buf);
        oca_target all[OCG_TGT_MAX * 4];
        int n = m ? (int)oca_complete_targets(m, q, all, OCG_TGT_MAX * 4) : 0;
        const oca_group_view *gv = m ? oca_model_group(m, g_grp_sel) : NULL;
        g_n_tgt = 0;
        /* The shared list never offers yourself -- nobody messages themselves --
         * but an admin may well belong to the group they run, so here you are
         * offered like anyone else. */
        const oca_member *me = NULL;
        for (size_t k = 0; m && k < m->n_users; k++)
            if (m->users[k].user_id == m->user_id) { me = &m->users[k]; break; }
        if (me && me->name[0] && !(gv && oca_model_in_group(gv, me->user_id)) &&
            (ocg_composer_tgt_ci_has(me->name, q + 1) || ocg_composer_tgt_ci_has(me->full_name, q + 1))) {
            g_tgt[g_n_tgt].id = me->user_id; g_tgt[g_n_tgt].is_channel = 0;
            snprintf(g_tgt[g_n_tgt].name, sizeof g_tgt[0].name, "%s", me->name);
            snprintf(g_tgt[g_n_tgt].sub, sizeof g_tgt[0].sub, "you");
            g_n_tgt++;
        }
        for (int i = 0; i < n && g_n_tgt < OCG_TGT_MAX; i++)
            if (!all[i].is_channel && !(gv && oca_model_in_group(gv, all[i].id)) &&
                !oca_model_user_is_agent(m, all[i].id))           /* never in a group */
                g_tgt[g_n_tgt++] = all[i];
    } else {
        /* New message: a person or a channel, never an agent, which is in no
         * DM or group DM. */
        oca_target all[OCG_TGT_MAX * 2];
        int n = m ? (int)oca_complete_targets(m, ocg_composer_tgt_q()->buf, all, OCG_TGT_MAX * 2) : 0;
        g_n_tgt = 0;
        for (int i = 0; i < n && g_n_tgt < OCG_TGT_MAX; i++)
            if (all[i].is_channel || !oca_model_user_is_agent(m, all[i].id)) g_tgt[g_n_tgt++] = all[i];
        /* An address is somebody outside: written to by email (REQ-414). */
        if (g_n_tgt < OCG_TGT_MAX && !g_n_tgt_chip && oca_model_may_email(m, ocg_composer_tgt_q()->buf)) {
            memset(&g_tgt[g_n_tgt], 0, sizeof g_tgt[0]);
            g_tgt[g_n_tgt].id = TGT_BY_EMAIL;
            snprintf(g_tgt[g_n_tgt].name, sizeof g_tgt[0].name, "%s", ocg_composer_tgt_q()->buf);
            snprintf(g_tgt[g_n_tgt++].sub, sizeof g_tgt[0].sub, "by email");
        }
    }
    /* Anything already chosen drops out of the list: offering it again is an
     * invitation to a duplicate the control would then have to refuse. */
    for (int i = 0; i < g_n_tgt; ) {
        int dup = 0;
        for (int c = 0; c < g_n_tgt_chip; c++)
            if (g_tgt_chip[c].id == g_tgt[i].id &&
                g_tgt_chip[c].is_channel == g_tgt[i].is_channel) dup = 1;
        if (dup) { for (int k = i; k + 1 < g_n_tgt; k++) g_tgt[k] = g_tgt[k + 1]; g_n_tgt--; }
        else i++;
    }
    if (g_tgt_sel >= g_n_tgt) g_tgt_sel = 0;
}

/* The conversation asked for by email, opened when it comes. */
static char g_email_wait[256];

void ocg_composer_newmsg_email_tick(const oca_model *m) {
    const oca_channel *c = g_email_wait[0] ? oca_model_email_with(m, g_email_wait) : NULL;
    if (!c) return;
    g_email_wait[0] = '\0';
    ocg_ui_view_set(OCG_VIEW_HOME);
    ocg_ui_select_channel(c->channel_id);
    ocg_ui_invalidate();
}

void ocg_composer_tgt_accept(int i) {
    if (i < 0 || i >= g_n_tgt) return;
    if (g_tgt[i].id == TGT_BY_EMAIL && !g_tgt[i].is_channel) {
        snprintf(g_email_wait, sizeof g_email_wait, "%s", g_tgt[i].name);
        oca_client_open_email(ocg_ui_client(), g_email_wait);
        ocg_field_tf_clear(ocg_composer_tgt_q());
        ocg_composer_tgt_rebuild();
        return;
    }
    int group = (g_tgt_host != OCG_TGT_HOST_NEWMSG);   /* a group's or a channel's: people, added */
    if (g_tgt_host == OCG_TGT_HOST_CHANNEL) {
        const oca_model *dm = ocg_ui_model();
        const oca_channel *dc = dm ? oca_model_channel((oca_model *)dm, g_mem_mode_cid) : NULL;
        if (dc && dc->kind == OCW_CHANNEL_KIND_DM && g_n_tgt_chip >= oca_model_dm_room(dm, dc)) {
            ocg_feedback_failed("A conversation has at most 9 people.");
            return;
        }
    }
    if (g_n_tgt_chip >= (group ? OCG_TGT_GROUP_CHIPS : OCG_TGT_MSG_CHIPS)) {
        /* A control that refuses in silence reads as a broken one: the ninth
         * Enter did nothing and said nothing about why. */
        ocg_composer_hint(group ? "Add at most 32 people at a time." : "A message goes to at most 8 people.", 0);
        return;
    }
    /* A CHANNEL is a whole destination on its own: mixing "#general and @bob"
     * is two conversations wearing one address, so choosing a channel replaces
     * whatever was there rather than joining it. */
    if (g_tgt[i].is_channel) g_n_tgt_chip = 0;
    else for (int c = 0; c < g_n_tgt_chip; c++)
        if (g_tgt_chip[c].is_channel) { g_n_tgt_chip = 0; break; }
    g_tgt_chip[g_n_tgt_chip].id = g_tgt[i].id;
    g_tgt_chip[g_n_tgt_chip].is_channel = g_tgt[i].is_channel;
    snprintf(g_tgt_chip[g_n_tgt_chip].name, sizeof g_tgt_chip[0].name, "%s", g_tgt[i].name);
    g_n_tgt_chip++;
    ocg_field_tf_clear(ocg_composer_tgt_q());
    ocg_composer_tgt_touch();
    ocg_composer_tgt_rebuild();
}

int ocg_composer_tgt_key(ocg_window *hwnd, int vk, int ctrl, int shift) {
    if (vk == OCG_KEY_DOWN)  { if (g_n_tgt) { g_tgt_sel = g_tgt_sel + 1 >= g_n_tgt ? g_n_tgt - 1 : g_tgt_sel + 1; } return 1; }
    if (vk == OCG_KEY_UP)    { if (g_n_tgt) { g_tgt_sel = g_tgt_sel > 0 ? g_tgt_sel - 1 : 0; } return 1; }
    /* Enter takes the highlighted candidate — but only if there IS one. With
     * nothing to accept it is not the picker's key, and falls through to the
     * caller, which moves to the message. Tab is never the picker's: it is the
     * universal "next field" and taking it here would trap the keyboard in an
     * address box. */
    /* ...and only while there is a QUERY. With an empty box the list is just the
     * roster, so an Enter that kept accepting from it would add whoever
     * happened to be first every time you pressed it — which is what it did. */
    if (vk == OCG_KEY_RETURN) {
        if (ocg_composer_tgt_q()->len && g_n_tgt) { ocg_composer_tgt_accept(g_tgt_sel); return 1; }
        return 0;
    }
    /* Escape clears the query when there is one; with an empty box it is not the
     * picker's key, and the pane closes on it. */
    if (vk == OCG_KEY_ESCAPE) {
        if (!ocg_composer_tgt_q()->len) return 0;
        ocg_field_tf_clear(ocg_composer_tgt_q()); ocg_composer_tgt_rebuild(); return 1;
    }
    if (vk == OCG_KEY_TAB) return 0;                 /* the pane's key, not the field's */
    {
        int had = ocg_composer_tgt_q()->len;
        if (ocg_field_tf_key(ocg_composer_tgt_q(), hwnd, vk, ctrl, shift)) {
            ocg_field_tgt_blink_set(ocg_ui_now_ms());
            /* A changed query is a new list, so the highlight goes back to the
             * top: leaving it where it was let Enter accept a row that had
             * scrolled out from under it and was never on screen. */
            if (ocg_composer_tgt_q()->len != had) { g_tgt_sel = 0; ocg_composer_tgt_rebuild(); }
            return 1;
        }
    }
    /* Backspace on an empty query takes the last CHIP, which is what every
     * address ocg_field does and what makes a mis-click cheap to undo. It repeats
     * only after the key is released: holding Backspace to clear a name used to
     * carry on and eat the recipients behind it. */
    if (vk == OCG_KEY_BACK) {
        if (g_n_tgt_chip && !g_tgt_chip_armed) { g_n_tgt_chip--; g_tgt_chip_armed = 1; ocg_composer_tgt_touch(); ocg_composer_tgt_rebuild(); }
        return 1;
    }
    return 1;
}

int ocg_composer_tgt_char(ocg_wch ch) {
    if (!ocg_field_tf_char(ocg_composer_tgt_q(), ch)) return 0;
    ocg_field_tgt_blink_set(ocg_ui_now_ms());
    g_tgt_sel = 0;
    ocg_composer_tgt_rebuild();
    return 1;
}

float ocg_composer_tgt_draw(ocg_gfx *rt, ocg_rectf box, int focused) {
    const float ipad = OCG_UIS(8), gap = OCG_UIS(6), rowh = OCG_UIS(26);
    const char *lab = g_tgt_host != OCG_TGT_HOST_NEWMSG ? "Add:" : "To:";
    float labelw = ocg_draw_text_width(lab, ocg_draw_ui_b()) + OCG_UIS(8);
    float x0 = box.left + OCG_UIS(12) + labelw;
    float right = box.right - OCG_UIS(12);
    float qmin = OCG_UIS(90);                 /* the query keeps a usable width */

    /* Lay the chips out first, so the field's height is known before it is
     * filled: a box drawn to one size and packed to another is how the chips got
     * out of it. */
    float x = x0, y = box.top + ipad;
    int rows = 1;
    for (int i = 0; i < g_n_tgt_chip; i++) {
        char label[128];
        tgt_chip_label(i, label, sizeof label);
        float w = ocg_draw_text_width(label, ocg_draw_meta()) + OCG_UIS(9) * 2 + OCG_UIS(16);
        if (w > right - x0) w = right - x0;                 /* a very long name */
        if (x > x0 && x + w > right) { x = x0; y += rowh + OCG_UIS(4); rows++; }
        g_tgt_chip_r[i] = ocg_draw_rf(x, y, x + w, y + rowh);
        x += w + gap;
    }
    if (g_n_tgt_chip && right - x < qmin) { x = x0; y += rowh + OCG_UIS(4); rows++; }
    g_tgt_qx = x + OCG_UIS(2);
    g_tgt_qy = y;
    float h = (float)rows * rowh + (float)(rows - 1) * OCG_UIS(4) + ipad * 2;
    if (h < OCG_UIS(38)) h = OCG_UIS(38);
    box.bottom = box.top + h;
    g_tgt_box = box;

    ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, focused ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
    /* Label, chips and query share ONE centre line per row: every format here is
     * centred in its rect, and the rects are the rows themselves. */
    ocg_draw_text(rt, lab, ocg_draw_ui_b(), ocg_draw_rf(box.left + OCG_UIS(12), box.top + ipad, x0, box.top + ipad + rowh),
              OCG_INK_ON(OCG_TH_MUTED, OCG_TH_INPUT));

    for (int i = 0; i < g_n_tgt_chip; i++) {
        char label[128];
        tgt_chip_label(i, label, sizeof label);
        ocg_rectf ocg_draw_chip = g_tgt_chip_r[i];
        ocg_rectf close = ocg_draw_rf(ocg_draw_chip.right - OCG_UIS(9) - OCG_UIS(16), ocg_draw_chip.top, ocg_draw_chip.right - OCG_UIS(9), ocg_draw_chip.bottom);
        int hot = ocg_draw_in_rect(close, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, ocg_draw_chip, OCG_R_CONTROL, OCG_COL_SELECT);
        ocg_draw_text(rt, label, ocg_draw_meta(), ocg_draw_rf(ocg_draw_chip.left + OCG_UIS(9), ocg_draw_chip.top, close.left, ocg_draw_chip.bottom),
                  OCG_INK_ON(OCG_TH_TEXT, OCG_TH_SELECT));
        /* The × is the only way to drop a recipient with the mouse, so it says so
         * on hover rather than being a faint glyph you have to guess at. */
        if (hot) ocg_draw_fill_round(rt, close, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "×", ocg_draw_meta(), close,
                  hot ? OCG_INK_ON(OCG_TH_TEXT, OCG_TH_HOVER) : OCG_INK_ON(OCG_TH_MUTED, OCG_TH_SELECT));
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        g_tgt_chip_x[i] = close;
    }

    ocg_rectf qrow = ocg_draw_rf(g_tgt_qx, g_tgt_qy, right, g_tgt_qy + rowh);
    if (ocg_composer_tgt_q()->len || focused)
        ocg_field_tf_draw(rt, ocg_composer_tgt_q(), ocg_draw_ui(), qrow, g_tgt_qx, OCG_INK_ON(OCG_TH_TEXT, OCG_TH_INPUT), focused);
    if (!ocg_composer_tgt_q()->len && !g_n_tgt_chip)
        ocg_draw_text(rt, g_tgt_host != OCG_TGT_HOST_NEWMSG ? "Name, full name or title"
                                                   : "#a-channel, or somebody", ocg_draw_ui(),
                  ocg_draw_rf(g_tgt_qx + OCG_UIS(4), qrow.top, right, qrow.bottom),
                  OCG_INK_ON(OCG_TH_FAINT, OCG_TH_INPUT));
    return h;
}

void ocg_composer_tgt_list_draw(ocg_gfx *rt, const oca_model *m, float top, float bottom, int focused) {
    for (int i = 0; i < OCG_TGT_MAX; i++) g_tgt_rows[i] = ocg_draw_rf(0, 0, 0, 0);
    g_tgt_list = ocg_draw_rf(0, 0, 0, 0);
    if (!focused) return;
    if (ocg_composer_tgt_q()->len) g_tgt_quiet = 0;
    else if (g_tgt_quiet) return;                                    /* until something is typed */
    if (!ocg_composer_tgt_q()->len && g_n_tgt_chip) return;        /* nothing to choose yet */
    if (!g_n_tgt) return;
    float rowh = OCG_UIS(34), ly = top + OCG_UIS(4);
    int shown = g_n_tgt;
    /* The list takes only the room there is, and never less than one row: the
     * clamp is unconditional, because the case it exists for is exactly the one
     * where the arithmetic goes negative. */
    int fits = (int)((bottom - ly - OCG_UIS(8)) / rowh);
    if (fits < 1) fits = 1;
    if (shown > fits) shown = fits;
    int first = g_tgt_top;
    if (g_tgt_sel < first) first = g_tgt_sel;
    if (g_tgt_sel >= first + shown) first = g_tgt_sel - shown + 1;
    if (first > g_n_tgt - shown) first = g_n_tgt - shown;
    if (first < 0) first = 0;
    g_tgt_top = first;

    float lh = (float)shown * rowh + OCG_UIS(8);
    ocg_rectf list = ocg_draw_rf(g_tgt_box.left, ly, g_tgt_box.right, ly + lh);
    g_tgt_list = list;
    /* The same surface and drop shadow as the composer's autocomplete and the
     * menus, so a floating list reads as one kind of thing. */
    ocg_draw_fill_round(rt, ocg_draw_rf(list.left + 2, list.top + 4, list.right + 2, list.bottom + 4),
               OCG_R_CONTROL, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, list, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, list, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);
    float y = ly + OCG_UIS(4);
    for (int i = first; i < first + shown; i++) {
        ocg_rectf row = ocg_draw_rf(list.left + OCG_UIS(4), y, list.right - OCG_UIS(4), y + rowh);
        int hot = ocg_draw_in_rect(row, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        uint32_t surface = OCG_TH_INPUT;
        if (i == g_tgt_sel) { ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_SELECT); surface = OCG_TH_SELECT; }
        else if (hot)       { ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);  surface = OCG_TH_HOVER; }
        float ava = OCG_UIS(24), ax = row.left + OCG_UIS(8);
        ocg_rectf avr = ocg_draw_rf(ax, row.top + (rowh - ava) / 2, ax + ava, row.top + (rowh + ava) / 2);
        if (g_tgt[i].is_channel) {
            ocg_draw_ui_b()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "#", ocg_draw_ui_b(), avr, OCG_INK_ON(OCG_TH_MUTED, surface));
            ocg_draw_ui_b()->align = ST_ALIGN_LEFT;
        } else {
            ocg_draw_user_avatar(rt, m, g_tgt[i].id, g_tgt[i].name, avr, ocg_draw_meta());
        }
        float subw = g_tgt[i].sub[0] ? OCG_UIS(124) : 0;
        ocg_draw_text(rt, g_tgt[i].name, ocg_draw_ui(),
                  ocg_draw_rf(avr.right + OCG_UIS(8), row.top, row.right - OCG_UIS(12) - subw, row.bottom),
                  OCG_INK_ON(OCG_TH_TEXT, surface));
        if (g_tgt[i].sub[0])
            ocg_draw_text(rt, g_tgt[i].sub, ocg_draw_meta(),
                      ocg_draw_rf(row.right - OCG_UIS(12) - subw, row.top, row.right - OCG_UIS(12), row.bottom),
                      OCG_INK_ON(OCG_TH_FAINT, surface));
        g_tgt_rows[i] = row;
        y += rowh;
    }
}

void ocg_composer_grp_pick_arm(void) {
    ocg_composer_nm_editor_release();
    ocg_composer_tgt_clear();
    g_tgt_host = OCG_TGT_HOST_GROUP;
    ocg_composer_grp_pick_focus_set(0);
}

void ocg_composer_grp_pick_close(void) {
    if (g_tgt_host == OCG_TGT_HOST_GROUP) ocg_composer_tgt_clear();
    ocg_composer_grp_pick_focus_set(0);
}

int ocg_composer_grp_pick_chosen(void) { return g_tgt_host == OCG_TGT_HOST_GROUP ? g_n_tgt_chip : 0; }

int ocg_composer_tgt_n_chosen(void) { return g_n_tgt_chip; }

int ocg_composer_grp_pick_commit(void) {
    if (g_tgt_host != OCG_TGT_HOST_GROUP || !g_grp_sel || !g_n_tgt_chip) return 0;
    uint64_t ids[OCG_TGT_CHIPS_MAX];
    int n = 0;
    for (int i = 0; i < g_n_tgt_chip; i++) if (!g_tgt_chip[i].is_channel) ids[n++] = g_tgt_chip[i].id;
    if (n) oca_client_group_members(ocg_ui_client(), g_grp_sel, 1, ids, n);
    ocg_composer_tgt_clear();
    ocg_composer_tgt_rebuild();
    return 1;
}

int ocg_composer_grp_pick_click(int x, int y) {
    if (!g_grp_sel || g_tgt_host != OCG_TGT_HOST_GROUP) return 0;
    if (ocg_composer_grp_pick_focus())
        for (int i = 0; i < g_n_tgt; i++)
            if (ocg_draw_in_rect(g_tgt_rows[i], x, y)) { ocg_composer_tgt_accept(i); return 1; }
    for (int i = 0; i < g_n_tgt_chip; i++)
        if (ocg_draw_in_rect(g_tgt_chip_x[i], x, y)) {
            for (int k = i; k + 1 < g_n_tgt_chip; k++) g_tgt_chip[k] = g_tgt_chip[k + 1];
            g_n_tgt_chip--; ocg_composer_tgt_rebuild(); return 1;
        }
    if (ocg_draw_in_rect(g_tgt_box, x, y)) {
        ocg_composer_grp_pick_focus_set(1);
        ocg_composer_tgt_q()->caret = ocg_composer_tgt_q()->anchor = ocg_field_tf_hit(ocg_composer_tgt_q(), ocg_draw_ui(), g_tgt_qx, (float)x);
        ocg_field_tgt_blink_set(ocg_ui_now_ms());
        ocg_composer_tgt_rebuild();
        return 1;
    }
    if (ocg_draw_in_rect(g_grp_add_btn, x, y)) {
        if (!ocg_composer_grp_pick_commit()) ocg_feedback_confirm("Choose who to add first.");
        return 1;
    }
    /* A click anywhere else lets go of the keys; one on the open list's
     * background is only that, as clicking off any popover is. */
    if (ocg_composer_grp_pick_focus()) {
        int listed = ocg_draw_in_rect(g_tgt_list, x, y);
        ocg_composer_grp_pick_focus_set(0);
        if (listed) return 1;
    }
    return 0;
}

void ocg_composer_mem_mode_set(int mode, uint64_t cid) {
    if (g_mem_mode == OCG_MEM_ADDING && g_tgt_host == OCG_TGT_HOST_CHANNEL) ocg_composer_tgt_clear();
    ocg_composer_chan_pick_focus_set(0);
    g_mem_mode = cid ? mode : OCG_MEM_NORMAL;
    g_mem_mode_cid = cid;
    if (g_mem_mode == OCG_MEM_ADDING) {
        ocg_composer_nm_editor_release();
        ocg_composer_tgt_clear();
        g_tgt_host = OCG_TGT_HOST_CHANNEL;
        ocg_composer_chan_pick_focus_set(1);
        ocg_composer_tgt_rebuild();
    }
}

int ocg_composer_chan_pick_live(void) {
    return g_mem_mode == OCG_MEM_ADDING && g_tgt_host == OCG_TGT_HOST_CHANNEL &&
           g_mem_mode_cid && g_mem_mode_cid == ocg_ui_sel() && ocg_ui_show_members() && ocg_ui_rp_mode() == OCG_RP_MEMBERS;
}

/* People chosen for DM `cid`: what they may see of it is asked, then they are
 * added. */
static void dm_add(ocg_window *hwnd, uint64_t cid, const uint64_t *uids, int n) {
    ocg_text_field f[1] = { { .kind = OCG_FF_CHOICE, .label = "Let them see earlier messages?", .hint = "Yes|Only from now", .value = "0" } };
    if (!ocg_modal_form_dialog(hwnd, "Add people", f, 1)) return;
    oca_client_add_to_dm(ocg_ui_client(), cid, atoi(f[0].value) ? OCW_DM_HISTORY_FROM_NOW : OCW_DM_HISTORY_FULL, uids, n);
}

int ocg_composer_chan_pick_commit(void) {
    if (!ocg_composer_chan_pick_live() || !g_n_tgt_chip) return 0;
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = m ? oca_model_channel((oca_model *)m, g_mem_mode_cid) : NULL;
    if (c && c->kind == OCW_CHANNEL_KIND_DM) {            /* all at once, and one more question */
        uint64_t ids[OCG_TGT_CHIPS_MAX], cid = g_mem_mode_cid;
        int n = 0;
        for (int i = 0; i < g_n_tgt_chip; i++) if (!g_tgt_chip[i].is_channel) ids[n++] = g_tgt_chip[i].id;
        ocg_composer_mem_mode_set(OCG_MEM_NORMAL, 0);
        if (n) dm_add(ocg_bars_main(), cid, ids, n);
        return 1;
    }
    for (int i = 0; i < g_n_tgt_chip; i++)
        if (!g_tgt_chip[i].is_channel) oca_client_channel_invite(ocg_ui_client(), g_mem_mode_cid, g_tgt_chip[i].id);
    ocg_composer_mem_mode_set(OCG_MEM_NORMAL, 0);
    return 1;
}

int ocg_composer_chan_pick_click(int x, int y) {
    if (!ocg_composer_chan_pick_live()) return 0;
    if (ocg_composer_chan_pick_focus())
        for (int i = 0; i < g_n_tgt; i++)
            if (ocg_draw_in_rect(g_tgt_rows[i], x, y)) { ocg_composer_tgt_accept(i); return 1; }
    for (int i = 0; i < g_n_tgt_chip; i++)
        if (ocg_draw_in_rect(g_tgt_chip_x[i], x, y)) {
            for (int k = i; k + 1 < g_n_tgt_chip; k++) g_tgt_chip[k] = g_tgt_chip[k + 1];
            g_n_tgt_chip--; ocg_composer_tgt_rebuild(); return 1;
        }
    if (ocg_draw_in_rect(g_tgt_box, x, y)) {
        ocg_composer_chan_pick_focus_set(1);
        ocg_composer_tgt_q()->caret = ocg_composer_tgt_q()->anchor = ocg_field_tf_hit(ocg_composer_tgt_q(), ocg_draw_ui(), g_tgt_qx, (float)x);
        ocg_field_tgt_blink_set(ocg_ui_now_ms());
        ocg_composer_tgt_rebuild();
        return 1;
    }
    if (ocg_draw_in_rect(g_mem_pick_add, x, y)) {
        if (!ocg_composer_chan_pick_commit()) ocg_feedback_confirm("Choose who to add first.");
        return 1;
    }
    if (ocg_draw_in_rect(g_mem_pick_cancel, x, y)) { ocg_composer_mem_mode_set(OCG_MEM_NORMAL, 0); return 1; }
    if (ocg_composer_chan_pick_focus()) {
        int listed = ocg_draw_in_rect(g_tgt_list, x, y);
        ocg_composer_chan_pick_focus_set(0);
        if (listed) return 1;
    }
    return 0;
}

static int nm_e2e_offered(void) {
    const oca_model *m = ocg_ui_model();
    return g_n_tgt_chip == 1 && !g_tgt_chip[0].is_channel && m && g_tgt_chip[0].id != m->user_id;
}

int ocg_composer_nm_e2e_on(void) { return g_nm_e2e && nm_e2e_offered(); }

int ocg_composer_nm_ready(void) { return g_n_tgt_chip > 0 && (ocg_composer_ed_len() > 0 || ocg_composer_ftray_waiting()); }

void ocg_composer_draw_newmsg(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    char sub[96] = "";
    /* Slack's "Saved a moment ago". Ours says the same thing when there is a
     * draft behind the pane, and nothing when there is not — a promise of
     * safety that is not true yet is worse than no promise. */
    /* "Saved" is about what is IN THE BOX, not about a draft existing: it used to
     * appear while you typed past what had been written, and to report another
     * device's unaddressed draft as though it were this one. */
    {
        ocg_wch now[OCG_DRAFT_TEXT_MAX];
        int n = ocg_composer_ed_get(now, OCG_DRAFT_TEXT_MAX);
        if (n < 0) now[0] = 0;
        const char *stored = oca_model_draft(m, 0, 0);
        if (ocg_composer_nm_e2e_on())   /* an encrypted DM's words are not left as a draft */
            snprintf(sub, sizeof sub, "Not saved as a draft: encrypted");
        else if (stored && stored[0] && ocg_ui_wcmp(now, ocg_composer_nm_saved) == 0)
            snprintf(sub, sizeof sub, "Saved");
        else if (now[0])
            snprintf(sub, sizeof sub, "Saving\u2026");
    }
    ocg_rectf body = ocg_msgtext_view_header(rt, reg, "New message", sub[0] ? sub : NULL);

    /* Everything here scales, and the pane's left edge is the header's, not four
     * pixels off it. */
    const float pad = OCG_UIS(20), gap = OCG_UIS(16);
    ocg_rectf tobox = ocg_draw_rf(body.left + pad, body.top + gap, body.right - pad, body.top + gap + OCG_UIS(38));
    float toh = ocg_composer_tgt_draw(rt, tobox, ocg_composer_nm_to_focus());

    /* End-to-end encrypted, for one person: the same drawn checkbox the forms
     * use, and what it means beside it. */
    g_nm_e2e_r = ocg_draw_rf(0, 0, 0, 0);
    if (nm_e2e_offered()) {
        float cy0 = tobox.top + toh + OCG_UIS(10);
        ocg_rectf chk = ocg_draw_rf(tobox.left, cy0 + OCG_UIS(3), tobox.left + OCG_UIS(20), cy0 + OCG_UIS(23));
        ocg_draw_fill_round(rt, chk, OCG_R_CONTROL, g_nm_e2e ? OCG_COL_ACCENT : OCG_COL_INPUT);
        if (!g_nm_e2e) ocg_draw_stroke_round(rt, chk, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        if (g_nm_e2e) {
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "\u2713", ocg_draw_meta(), chk, OCG_COL_ON_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        }
        const char *lab = "End-to-end encrypted";
        float lw = ocg_draw_text_width(lab, ocg_draw_ui());
        ocg_draw_text(rt, lab, ocg_draw_ui(), ocg_draw_rf(chk.right + OCG_UIS(8), cy0, chk.right + OCG_UIS(8) + lw + 2, cy0 + OCG_UIS(26)), OCG_COL_TEXT);
        g_nm_e2e_r = ocg_draw_rf(chk.left, cy0, chk.right + OCG_UIS(8) + lw, cy0 + OCG_UIS(26));
        ocg_draw_control("newmsg.e2e", g_nm_e2e ? "End-to-end encrypted, on" : "End-to-end encrypted, off", g_nm_e2e_r);
        ocg_draw_text(rt, "Only your device and the one of theirs that accepts can read it.", ocg_draw_meta(),
                  ocg_draw_rf(g_nm_e2e_r.right + OCG_UIS(14), cy0, tobox.right, cy0 + OCG_UIS(26)), OCG_COL_MUTED);
        toh += OCG_UIS(36);
    }

    /* The composer GROWS with what is in it, up to a limit, exactly as the
     * conversation's does: a box whose text area shrank as the text size rose
     * showed less of your message the bigger you asked for it to be. */
    float ey = tobox.top + toh + gap;
    float lh = ocg_composer_ed_line_h();
    int lines = 1;
    if (g_nm_ed.right > g_nm_ed.left) lines = ocg_composer_ed_lines(g_nm_ed.right - g_nm_ed.left);
    if (lines < 3) lines = 3;
    if (lines > 8) lines = 8;
    float tray = ocg_composer_nm_tray();
    float eh = tray + ocg_composer_tb() + OCG_COMPOSER_PAD + (float)lines * lh + OCG_COMPOSER_GAP +
               OCG_COMPOSER_ACTIONS + OCG_COMPOSER_PAD;
    if (ey + eh > body.bottom - gap) eh = body.bottom - gap - ey;
    ocg_rectf edbox = ocg_draw_rf(body.left + pad, ey, body.right - pad, ey + eh);
    ocg_draw_fill_round(rt, edbox, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, edbox, OCG_R_CONTROL, !ocg_composer_nm_to_focus() ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
    if (tray > 0) ocg_composer_ftray_draw(rt, edbox.left, edbox.top, edbox.right);
    if (ocg_composer_toolbar_on()) ocg_composer_draw_fmt_toolbar(rt, edbox.left, edbox.top + tray, edbox.right);

    /* The same three bands as the conversation composer — toolbar, text, actions
     * — because it is the same control. Send sat OUTSIDE the box here, which made
     * the two look like different things doing the same job. */
    float aty = edbox.bottom - OCG_COMPOSER_PAD - OCG_COMPOSER_ACTIONS;
    g_nm_ed = ocg_draw_rf(edbox.left + OCG_COMPOSER_PAD, edbox.top + tray + ocg_composer_tb() + OCG_COMPOSER_PAD,
                 edbox.right - OCG_COMPOSER_PAD, aty - OCG_COMPOSER_GAP);
    if (g_nm_ed.bottom < g_nm_ed.top + lh) g_nm_ed.bottom = g_nm_ed.top + lh;
    ocg_composer_ed_draw(rt, g_nm_ed);
    ocg_composer_cmp_hint_anchor = edbox;
    ocg_composer_cmp_hint_below = 1;                  /* clear of the To: ocg_field and its suggestions */
    ocg_composer_hint_draw(rt);
    /* The cue is ocg_composer_ed_draw's — ocg_composer_cue() answers "Start a new message" for
     * this view — so it is not painted a second time here, in a colour the
     * contrast ladder would not have allowed. */

    int ready = ocg_composer_nm_ready();
    {
        float sq = OCG_COMPOSER_BTN;
        float cy = aty + (OCG_COMPOSER_ACTIONS - sq) / 2;
        /* Attach, emoji and mention: the same three the conversation composer
         * offers, and they WORK here — the emoji picker and the mention insert
         * act on this editor, and an attachment waits in the tray until the send
         * has its conversation, then goes with the message. Drawn disabled only when the pane cannot honour them. */
        static const int IC[3] = { OCP_ICON_PLUS, OCP_ICON_SMILE, OCP_ICON_AT };
        ocg_rectf *HIT[3] = { ocg_composer_nm_attach_ref(), ocg_composer_nm_emoji_ref(), ocg_composer_nm_at_ref() };
        ocg_composer_nm_attach_set(ocg_draw_rf(0, 0, 0, 0));
        int e2e = ocg_composer_nm_e2e_on();   /* no file goes into an encrypted DM */
        for (int i = e2e ? 1 : 0; i < 3; i++) {
            float rx = ocg_composer_row_x(edbox.left) + OCG_COMPOSER_PITCH * (float)(e2e ? i - 1 : i);
            ocg_rectf b = ocg_draw_rf(rx, cy, rx + sq, cy + sq);
            *HIT[i] = b;
            /* Emoji and Mention are published with the pane (access.c); Attach is not, so here. */
            if (i == 0) ocg_draw_control("newmsg.attach", "Attach a file", b);
            int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            if (hot) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_lucide(rt, IC[i], ocg_composer_glyph(b),
                        hot ? OCG_INK_ON(OCG_TH_TEXT, OCG_TH_HOVER) : OCG_INK_ON(OCG_TH_MUTED, OCG_TH_INPUT));
        }
        /* Send and Send later, the same split button the conversation has — drawn
         * whether or not it can act, because a control that appears only when it
         * is usable is a feature nobody finds (REQ-224). */
        /* Send later is not for an encrypted DM: the server would hold its text. */
        float chev = e2e ? 0 : sq * 0.62f;
        ocg_composer_nm_sched_set(ocg_draw_rf(edbox.right - OCG_COMPOSER_GUTTER - chev, cy, edbox.right - OCG_COMPOSER_GUTTER, cy + sq));
        ocg_composer_nm_send_set(ocg_draw_rf(ocg_composer_nm_sched().left - sq, cy, ocg_composer_nm_sched().left, cy + sq));
        int hot  = ready && ocg_draw_in_rect(ocg_composer_nm_send(), ocg_draw_mouse_x(), ocg_draw_mouse_y());
        int shot = ready && ocg_draw_in_rect(ocg_composer_nm_sched(), ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_rectf whole = ocg_draw_rf(ocg_composer_nm_send().left, cy, ocg_composer_nm_sched().right, cy + sq);
        ocg_draw_fill_round(rt, whole, OCG_R_CONTROL, ready ? OCG_COL_ACCENT : OCG_COL_INPUT);
        if (ready && (hot || shot))
            ocg_draw_fill_round(rt, hot ? ocg_composer_nm_send() : ocg_composer_nm_sched(), OCG_R_CONTROL, OCG_COL_ACCENT_DIM);
        if (!ready) ocg_draw_stroke_round(rt, whole, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        /* One hairline seam, so the two halves read as two buttons. */
        if (!e2e)
            ocg_draw_fill(rt, ocg_draw_rf(ocg_composer_nm_sched().left, cy + OCG_UIS(6), ocg_composer_nm_sched().left + 1.0f, cy + sq - OCG_UIS(6)),
                 ready ? OCG_COL_ON_ACCENT : OCG_COL_BORDER);
        ocg_draw_lucide(rt, OCP_ICON_SEND, ocg_composer_glyph(ocg_composer_nm_send()),
                    ready ? OCG_COL_ON_ACCENT : OCG_INK_ON(OCG_TH_FAINT, OCG_TH_INPUT));
        if (e2e) ocg_composer_nm_sched_set(ocg_draw_rf(0, 0, 0, 0));
        else {   /* The same two strokes the conversation's chevron is drawn with, for
             * the reason given there: the glyph reads as a different family. */
            uint32_t cc = ready ? OCG_COL_ON_ACCENT : OCG_INK_ON(OCG_TH_FAINT, OCG_TH_INPUT);
            float ccx = (ocg_composer_nm_sched().left + ocg_composer_nm_sched().right) / 2 + 0.5f;
            float ccy = cy + sq / 2, d = 3.2f;
            ocg_gfx_line(rt, ccx - d, ccy - d / 2, ccx, ccy + d / 2, 1.6f, cc, 1.0f);
            ocg_gfx_line(rt, ccx, ccy + d / 2, ccx + d, ccy - d / 2, 1.6f, cc, 1.0f);
        }
    }

    ocg_composer_draw_act_tip(rt, OCG_ACT_NM_ATTACH, OCG_ACT_NM_SCHEDULE, edbox.left, edbox.right);
    /* LAST, so it floats over the composer instead of pushing it down the pane
     * on every keystroke. */
    ocg_composer_tgt_list_draw(rt, m, tobox.top + toh, body.bottom - gap, ocg_composer_nm_to_focus());
}

void ocg_composer_newmsg_flush(void) {
    if (!ocg_ui_client() || !ocg_composer_ed_is_newmsg()) return;
    ocg_wch w[OCG_DRAFT_TEXT_MAX];
    int n = ocg_composer_ed_get(w, OCG_DRAFT_TEXT_MAX);
    if (n < 0) n = 0;
    char rcpt[160] = "";
    size_t used = 0;
    for (int i = 0; i < g_n_tgt_chip && used + 24 < sizeof rcpt; i++)
        if (!g_tgt_chip[i].is_channel)
            used += (size_t)snprintf(rcpt + used, sizeof rcpt - used, "%s%llu",
                                     used ? "," : "", (unsigned long long)g_tgt_chip[i].id);
    /* Meant for an encrypted DM: the text is not left with the server as a
     * draft, and one it was left with before the box was ticked is emptied. */
    if (ocg_composer_nm_e2e_on()) n = 0, w[0] = 0;
    char *b = n ? ocg_composer_ed_md_all() : strdup("");          /* each table its Markdown (MARKDOWN.md §6) */
    if (!b) return;
    oca_client_set_draft_to(ocg_ui_client(), rcpt, b);
    {
        const oca_model *m = ocg_ui_model();
        if (m) oca_model_draft_local_to((oca_model *)m, rcpt, b);
    }
    ocg_ui_wcpyn(ocg_composer_nm_saved, w, OCG_DRAFT_TEXT_MAX);      /* what "Saved" is about */
    free(b);
}

void ocg_composer_nm_editor_take(void) {
    if (ocg_composer_ed_is_newmsg()) return;
    if (ocg_ui_sel()) ocg_composer_draft_flush(ocg_ui_sel());
    ocg_composer_ed_is_newmsg_set(1);
}

void ocg_composer_nm_editor_release(void) {
    if (!ocg_composer_ed_is_newmsg()) return;
    ocg_composer_newmsg_flush();
    ocg_composer_ed_is_newmsg_set(0);
    if (ocg_ui_sel()) ocg_composer_draft_restore(ocg_ui_sel());
    else ocg_composer_ed_clear();
}

void ocg_composer_newmsg_restore(void) {
    const oca_model *m = ocg_ui_model();
    g_tgt_host = OCG_TGT_HOST_NEWMSG;     /* every way into the pane comes through here */
    const char *d = m ? oca_model_draft(m, 0, 0) : NULL;
    if (d && d[0]) {
        ocg_composer_ed_set_md(d);
        ocg_composer_ed_get(ocg_composer_nm_saved, OCG_DRAFT_TEXT_MAX);
    } else { ocg_composer_ed_clear(); ocg_composer_nm_saved[0] = 0; }

    const char *rc = m ? oca_model_draft_recipients(m) : NULL;
    for (const char *p = rc; p && *p; ) {
        uint64_t id = strtoull(p, NULL, 10);
        const char *comma = strchr(p, ',');
        p = comma ? comma + 1 : NULL;
        if (!id || g_n_tgt_chip >= OCG_TGT_MSG_CHIPS) continue;
        /* A chip is a name, and the name comes from the roster now rather than
         * from the draft: somebody renamed since you wrote it should appear as
         * they are, and somebody who has since been removed should not appear at
         * all rather than as an id that cannot be sent to. */
        const oca_member *u = NULL;
        for (size_t k = 0; m && k < m->n_users; k++)
            if (m->users[k].user_id == id) { u = &m->users[k]; break; }
        if (!u || u->disabled || !u->name[0]) continue;
        g_tgt_chip[g_n_tgt_chip].id = id;
        g_tgt_chip[g_n_tgt_chip].is_channel = 0;
        snprintf(g_tgt_chip[g_n_tgt_chip].name, sizeof g_tgt_chip[0].name, "%s", u->name);
        g_n_tgt_chip++;
    }
    ocg_composer_tgt_rebuild();
}

void ocg_composer_open_new_message(ocg_window *hwnd) {
    ocg_composer_nm_editor_take();
    ocg_ui_view_set(OCG_VIEW_NEWMSG); ocg_composer_nm_to_focus_set(1); ocg_composer_tgt_clear();
    g_nm_e2e = 0;
    ocg_composer_newmsg_restore(); ocg_composer_layout_composer(hwnd);
}

void ocg_composer_newmsg_close(ocg_window *hwnd) {
    if (ocg_ui_view() != OCG_VIEW_NEWMSG) return;
    ocg_composer_nm_editor_release();
    ocg_ui_view_set(OCG_VIEW_HOME);
    ocg_composer_nm_to_focus_set(1);
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

void ocg_composer_newmsg_deliver(uint64_t cid, const char *body, uint64_t at) {
    if (at) {
        char when[96], msg[176];
        oca_client_schedule(ocg_ui_client(), cid, 0, at, body);
        ocg_composer_sch_describe(at, when, sizeof when);
        snprintf(msg, sizeof msg, "Scheduled for %s. See Drafts, scheduled & sent.", when);
        ocg_feedback_confirm(msg);
    } else if (!ocg_composer_ftray_nm_post(cid, body)) {
        oca_client_send(ocg_ui_client(), cid, body);
    }
}

uint64_t ocg_composer_newmsg_target(uint64_t at) {
    if (!g_n_tgt_chip) return 0;
    if (g_tgt_chip[0].is_channel) return g_tgt_chip[0].id;
    if (g_n_tgt_chip != 1 || (ocg_composer_nm_e2e_on() && !at)) return 0;
    const oca_model *m = ocg_ui_model();
    const oca_channel *ex = m ? ocg_dms_dm_with(m, g_tgt_chip[0].id) : NULL;
    return ex ? ex->channel_id : 0;
}

void ocg_composer_newmsg_send_at(ocg_window *hwnd, uint64_t at) {
    if (!ocg_ui_client()) return;
    /* A refusal SAYS WHY. A send button that does nothing when pressed is
     * indistinguishable from one that is broken, and this one had three ways to
     * return in silence. */
    if (!g_n_tgt_chip) { ocg_composer_hint("Who is this for? Add a channel or a person above.", 0); return; }
    /* Files go with a send, and may go without words. A schedule carries words
     * alone, as a conversation's does, and the files stay in the tray. */
    int files = !at && ocg_composer_ftray_waiting(), bare = 0;
    if (!ocg_composer_ed_len() && !files) { ocg_composer_hint("There is nothing to send yet.", 0); return; }
    if (files && ocg_composer_nm_e2e_on()) { ocg_composer_hint("Files cannot be sent in an encrypted conversation.", 1); return; }
    ocg_wch w[OCG_DRAFT_TEXT_MAX];          /* OCG_ED_MAX + 1; asserted where OCG_ED_MAX lives */
    int n = ocg_composer_ed_get(w, OCG_DRAFT_TEXT_MAX);
    if (n < 0 || (!n && !files)) return;
    {   /* Whitespace alone is nothing to say, exactly as the composer holds. */
        int only_ws = 1;
        for (int i = 0; i < n; i++)
            if (w[i] != u' ' && w[i] != u'\t' && w[i] != u'\n' && w[i] != u'\r') { only_ws = 0; break; }
        if (only_ws && !files) { ocg_composer_hint("There is nothing to send yet.", 0); return; }
        bare = only_ws;
    }
    /* An archived channel is read-only (REQ-035). Refuse here, with the message
     * still in the box, rather than emptying the box and letting the daemon
     * refuse it into a toast that no longer has the text. */
    if (g_tgt_chip[0].is_channel) {
        const oca_model *cm = ocg_ui_model();
        const oca_channel *cc = cm ? oca_model_channel((oca_model *)cm, g_tgt_chip[0].id) : NULL;
        if (cc && cc->archived) {
            ocg_composer_hint("That channel is archived, so it is read-only.", 1);
            return;
        }
    }
    /* One send at a time. A second press while the first is still waiting for its
     * conversation used to free the first message and replace it. */
    if (g_nm_pending) { ocg_composer_hint("Still sending the last one\u2026", 0); return; }
    char *b = bare ? strdup("") : ocg_composer_ed_md_all();     /* each table its Markdown (MARKDOWN.md §6) */
    if (!b) return;
    if (strlen(b) > OCW_MAX_BODY_SIZE) {
        free(b);
        ocg_composer_hint("This message is too long to send. Make a table smaller, or split it in two.", 1);
        return;
    }
    if (ocg_composer_ed_refuse_open_spoiler(b)) { free(b); return; }
    /* Into a channel or a DM that exists, checked as its own composer's send
     * is (ocg_composer_bc_gate, REQ-221): held, the text stays in the pane with its
     * recipients. */
    {
        uint64_t gcid = ocg_composer_newmsg_target(at);
        if (gcid && !ocg_composer_bc_gate(OCG_BCS_NEWMSG, gcid, at, b)) { free(b); return; }
    }

    /* Empty the ocg_field FIRST. ocg_ui_select_channel() flushes the outgoing conversation's
     * draft on its way out, and with the message still in the box it wrote the
     * message being sent into the previous channel's draft. */
    ocg_composer_ed_clear();
    /* The pane is done with the editor: its draft is already being cleared below,
     * and ocg_ui_select_channel() is about to put a conversation's draft in this field. */
    ocg_composer_newmsg_flush();
    ocg_composer_ed_is_newmsg_set(0);
    g_nm_pending_when = at;
    if (files) ocg_composer_ftray_nm_hold(ocg_composer_newmsg_target(at));
    if (ocg_composer_nm_e2e_on() && !at) {
        /* An encrypted DM, new: asked for now, shown when its channel comes, and
         * this message sent into it once it is open (ocg_calls_pdm_tick). */
        ocg_ui_pdm_start(g_tgt_chip[0].id, b);
        free(b);
        g_nm_e2e = 0;
        ocg_ui_view_set(OCG_VIEW_HOME);
        ocg_composer_tgt_clear();
        ocg_composer_layout_composer(hwnd);
        ocg_ui_invalidate();
        return;
    }
    if (g_tgt_chip[0].is_channel) {
        ocg_composer_newmsg_deliver(g_tgt_chip[0].id, b, at);
        if (!at) { ocg_ui_select_channel(g_tgt_chip[0].id); ocg_ui_view_set(OCG_VIEW_HOME); }
    } else if (g_n_tgt_chip == 1) {
        const oca_model *m = ocg_ui_model();
        const oca_channel *ex = m ? ocg_dms_dm_with(m, g_tgt_chip[0].id) : NULL;
        if (ex) {
            ocg_composer_newmsg_deliver(ex->channel_id, b, at);
            if (!at) { ocg_ui_select_channel(ex->channel_id); ocg_ui_view_set(OCG_VIEW_HOME); }
        } else {   /* ask for the DM, deliver when it exists */
            free(g_nm_pending); g_nm_pending = strdup(b);
            g_nm_wait_uid = g_tgt_chip[0].id;
            g_nm_pending_at = ocg_ui_now_ms();
            oca_client_open_dm(ocg_ui_client(), g_tgt_chip[0].id, 0);
        }
    } else {
        uint64_t ids[OCW_MAX_GROUP_DM]; int k = 0;
        for (int i = 0; i < g_n_tgt_chip && k < (int)OCW_MAX_GROUP_DM; i++)
            if (!g_tgt_chip[i].is_channel) ids[k++] = g_tgt_chip[i].id;
        free(g_nm_pending); g_nm_pending = strdup(b);
        g_nm_wait_uid = 0;
        g_nm_pending_at = ocg_ui_now_ms();
        g_n_group_pending = k;
        for (int i = 0; i < k; i++) g_group_pending[i] = ids[i];
        oca_client_open_group_dm(ocg_ui_client(), ids, k);
    }
    /* The unaddressed draft this pane was is finished with either way — through
     * the UNADDRESSED api, because oca_client_set_draft() takes a channel and
     * refuses channel 0 outright. Calling the wrong one left the draft behind,
     * so reopening the pane restored it and the next message was typed onto the
     * end of the last one. */
    oca_client_set_draft_to(ocg_ui_client(), "", "");
    {
        const oca_model *dm2 = ocg_ui_model();
        if (dm2) oca_model_draft_local((oca_model *)dm2, 0, 0, "");
    }
    free(b);
    ocg_composer_ed_clear();
    ocg_composer_tgt_clear();
    ocg_composer_layout_composer(hwnd);
}

/* This component's state, as the other components reach it. */
ocg_rectf ocg_composer_nm_ed(void) { return g_nm_ed; }
uint64_t *ocg_composer_group_pending(void) { return g_group_pending; }
int ocg_composer_n_group_pending(void) { return g_n_group_pending; }
void ocg_composer_n_group_pending_set(int v) { g_n_group_pending = v; }
ocg_tgt_chip *ocg_composer_tgt_chip(void) { return g_tgt_chip; }
int ocg_composer_n_tgt_chip(void) { return g_n_tgt_chip; }
void ocg_composer_n_tgt_chip_set(int v) { g_n_tgt_chip = v; }
void ocg_composer_tgt_chip_armed_set(int v) { g_tgt_chip_armed = v; }
float ocg_composer_tgt_qx(void) { return g_tgt_qx; }
int ocg_composer_tgt_top(void) { return g_tgt_top; }
void ocg_composer_tgt_top_set(int v) { g_tgt_top = v; }
ocg_rectf ocg_composer_tgt_list(void) { return g_tgt_list; }
oca_target *ocg_composer_tgt(void) { return g_tgt; }
int ocg_composer_n_tgt(void) { return g_n_tgt; }
ocg_rectf *ocg_composer_tgt_rows(void) { return g_tgt_rows; }
ocg_rectf *ocg_composer_tgt_chip_x(void) { return g_tgt_chip_x; }
ocg_rectf ocg_composer_tgt_box(void) { return g_tgt_box; }
int ocg_composer_nm_e2e(void) { return g_nm_e2e; }
void ocg_composer_nm_e2e_set(int v) { g_nm_e2e = v; }
ocg_rectf ocg_composer_nm_e2e_r(void) { return g_nm_e2e_r; }
uint64_t ocg_composer_nm_wait_uid(void) { return g_nm_wait_uid; }
void ocg_composer_nm_wait_uid_set(uint64_t v) { g_nm_wait_uid = v; }
char *ocg_composer_nm_pending(void) { return g_nm_pending; }
void ocg_composer_nm_pending_set(char *v) { g_nm_pending = v; }
uint64_t ocg_composer_nm_pending_at(void) { return g_nm_pending_at; }
uint64_t ocg_composer_nm_pending_when(void) { return g_nm_pending_when; }
void ocg_composer_nm_pending_when_set(uint64_t v) { g_nm_pending_when = v; }
ocg_rectf ocg_composer_mem_pick_add(void) { return g_mem_pick_add; }
void ocg_composer_mem_pick_add_set(ocg_rectf r) { g_mem_pick_add = r; }
ocg_rectf ocg_composer_mem_pick_cancel(void) { return g_mem_pick_cancel; }
void ocg_composer_mem_pick_cancel_set(ocg_rectf r) { g_mem_pick_cancel = r; }
uint64_t ocg_composer_grp_sel(void) { return g_grp_sel; }
void ocg_composer_grp_sel_set(uint64_t v) { g_grp_sel = v; }
ocg_rectf ocg_composer_grp_add_btn(void) { return g_grp_add_btn; }
void ocg_composer_grp_add_btn_set(ocg_rectf r) { g_grp_add_btn = r; }
int ocg_composer_tgt_host(void) { return g_tgt_host; }
int ocg_composer_mem_mode(void) { return g_mem_mode; }
uint64_t ocg_composer_mem_mode_cid(void) { return g_mem_mode_cid; }
