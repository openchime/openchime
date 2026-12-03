/* Direct messages: the DM list, starting a DM or a group DM, and picking
 * people for one. */

#include "ocg/dms.h"
#include "ocg/bars.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/ui.h"

static uint64_t g_dm_hover;

static uint64_t g_dm_pending;

static ocg_pickrows g_pickrows[256];

static int g_n_pickrows;

static uint64_t g_pick_chosen[OCW_MAX_GROUP_DM];

static int      g_n_chosen;

static ocg_rectf g_pick_go;          /* the "Start group message" button */

void ocg_dms_open_dm_go(uint64_t uid) {
    if (!ocg_ui_client() || !uid || oca_model_is_workspace_sender(ocg_ui_model(), uid)) return;
    ocg_ui_view_set(OCG_VIEW_HOME);
    g_dm_pending = uid;
    oca_client_open_dm(ocg_ui_client(), uid, 0);
}

const oca_channel *ocg_dms_dm_with(const oca_model *m, uint64_t uid) {
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].kind == OCW_CHANNEL_KIND_DM && m->channels[i].peer_id == uid)
            return &m->channels[i];
    return NULL;
}

const oca_channel *ocg_dms_group_dm_with(const oca_model *m, const uint64_t *ids, int n) {
    if (n <= 0) return NULL;
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind != OCW_CHANNEL_KIND_DM) continue;
        if (c->n_peers != (uint16_t)(n + 1)) continue;   /* +1: you are in it too */
        int all = 1;
        for (int k = 0; k < n && all; k++) {
            int found = 0;
            for (uint16_t p = 0; p < c->n_peers; p++)
                if (c->peers[p] == ids[k]) { found = 1; break; }
            all = found;
        }
        if (all) return c;
    }
    return NULL;
}

static int pick_is_chosen(uint64_t uid) {
    for (int i = 0; i < g_n_chosen; i++) if (g_pick_chosen[i] == uid) return 1;
    return 0;
}

void ocg_dms_pick_toggle(uint64_t uid) {
    for (int i = 0; i < g_n_chosen; i++)
        if (g_pick_chosen[i] == uid) {
            g_pick_chosen[i] = g_pick_chosen[--g_n_chosen];
            return;
        }
    if (g_n_chosen < (int)(sizeof g_pick_chosen / sizeof g_pick_chosen[0]))
        g_pick_chosen[g_n_chosen++] = uid;
}

void ocg_dms_pick_clear(void) { g_n_chosen = 0; }

void ocg_dms_draw_dm_compose(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = ocg_draw_pane_header(rt, reg,
        g_n_chosen ? "New group message" : "New direct message");
    g_n_pickrows = 0;
    g_pick_go = ocg_draw_rf(0, 0, 0, 0);
    float y = body.top + 8;

    /* The gathering bar, only once somebody is on it. It says what will happen
     * and what is still needed, because "Start" greyed out with no reason is the
     * same as no button at all. */
    if (g_n_chosen > 0) {
        ocg_rectf bar = ocg_draw_rf(body.left + 12, y, body.right - 12, y + 40);
        ocg_draw_fill_round(rt, bar, OCG_R_CONTROL, OCG_COL_SELECT);
        char who[256] = ""; size_t used = 0;
        for (int i = 0; i < g_n_chosen; i++) {
            const char *nm = oca_model_user_name((oca_model *)m, g_pick_chosen[i]);
            used += (size_t)snprintf(who + used, sizeof who - used, "%s%s",
                                     used ? ", " : "", (nm && nm[0]) ? nm : "user");
            if (used >= sizeof who - 1) break;
        }
        ocg_draw_text(rt, who, ocg_draw_ui(), ocg_draw_rf(bar.left + 10, bar.top + 4, bar.right - 150, bar.bottom - 4),
                  OCG_COL_TEXT);
        int ready = g_n_chosen >= 2;
        g_pick_go = ocg_draw_rf(bar.right - 140, bar.top + 6, bar.right - 10, bar.bottom - 6);
        ocg_draw_fill_round(rt, g_pick_go, OCG_R_CONTROL, ready ? OCG_COL_ACCENT : OCG_COL_BORDER);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, ready ? "Start group message" : "Pick one more",
                  ocg_draw_meta(), ocg_draw_rf(g_pick_go.left, g_pick_go.top + 4, g_pick_go.right, g_pick_go.bottom),
                  ready ? OCG_COL_ON_ACCENT : OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        y += 48;
    }
    for (size_t i = 0; i < m->n_users && y < body.bottom; i++) {
        const oca_member *u = &m->users[i];
        if (u->disabled) continue;
        ocg_rectf row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + 44);
        if (g_dm_hover == u->user_id) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_user_avatar(rt, m, u->user_id, u->name[0] ? u->name : "user",
                         ocg_draw_rf(row.left + 12, y + 6, row.left + 44, y + 38), ocg_draw_ui());
        char nm[96];
        snprintf(nm, sizeof nm, "%s%s", u->name[0] ? u->name : "user",
                 u->user_id == m->user_id ? " (you)" : "");
        ocg_draw_text(rt, nm, ocg_draw_ui(), ocg_draw_rf(row.left + 56, y + 3, row.right - 20, y + 25), OCG_COL_TEXT);
        ocg_draw_text(rt, u->user_id == m->user_id
                      ? "Message yourself: notes, links, reminders"
                      : (ocg_dms_dm_with(m, u->user_id) ? "Open the conversation" : "Start a conversation"),
                  ocg_draw_meta(), ocg_draw_rf(row.left + 56, y + 23, row.right - 20, y + 41), OCG_COL_FAINT);

        /* The gather tick. Not offered for yourself: you are in every
         * conversation you start, and the daemon drops you from the participant
         * list anyway (REQ-056), so a tick beside your own name would be a
         * control that cannot change anything. */
        ocg_rectf chk = ocg_draw_rf(0, 0, 0, 0);
        if (u->user_id != m->user_id) {
            chk = ocg_draw_rf(row.right - 40, y + 12, row.right - 16, y + 36);
            int on = pick_is_chosen(u->user_id);
            float ccx = (chk.left + chk.right) / 2, ccy = (chk.top + chk.bottom) / 2;
            if (on) {
                ocg_gfx_ellipse(rt, ccx, ccy, 11, 11, OCG_COL_ACCENT, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "\u2713", ocg_draw_meta(), ocg_draw_rf(chk.left, chk.top + 2, chk.right, chk.bottom), OCG_COL_ON_ACCENT);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            } else {
                ocg_gfx_ellipse_stroke(rt, ccx, ccy, 11, 11, 1.5f, OCG_COL_BORDER, 1.0f);
            }
        }
        if (g_n_pickrows < (int)(sizeof g_pickrows / sizeof g_pickrows[0])) {
            g_pickrows[g_n_pickrows].r = row;
            g_pickrows[g_n_pickrows].chk = chk;
            g_pickrows[g_n_pickrows].uid = u->user_id;
            g_n_pickrows++;
        }
        y += 48;
    }
}

int ocg_dms_pick_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (key == OCG_KEY_ESCAPE) { ocg_ui_picker_close(ocg_bars_main()); return 1; }
    return 0;
}

void ocg_dms_pick_changed(ocg_field *f) { (void)f; ocg_emoji_pick_scroll_set(0); }

/* This component's state, as the other components reach it. */
uint64_t ocg_dms_dm_hover(void) { return g_dm_hover; }
void     ocg_dms_dm_hover_set(uint64_t cid) { g_dm_hover = cid; }
uint64_t ocg_dms_dm_pending(void) { return g_dm_pending; }
void     ocg_dms_dm_pending_set(uint64_t uid) { g_dm_pending = uid; }
const ocg_pickrows *ocg_dms_pickrows(void) { return g_pickrows; }
int ocg_dms_n_pickrows(void) { return g_n_pickrows; }
uint64_t *ocg_dms_pick_chosen(void) { return g_pick_chosen; }
int      ocg_dms_n_chosen(void) { return g_n_chosen; }
ocg_rectf ocg_dms_pick_go(void) { return g_pick_go; }
