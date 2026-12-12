/* The sidebar's suggestions (suggest.h). */

#include "ocg/suggest.h"

#include <stdio.h>
#include <string.h>

#include "ocg/checklist.h"
#include "ocg/feedback.h"
#include "ocg/menu.h"

static const char *const NAME[OCW_MAX_SUGGESTIONS] = { "Unread often", "Announcements", "Quiet" };

static oca_client *g_asked;                       /* the sign-in it was asked for in */
static uint8_t     g_off[OCW_MAX_SUGGESTIONS];    /* unticked, by kind */
static ocg_rectf   g_box[OCW_MAX_SUGGESTIONS], g_create, g_later;
static uint8_t     g_box_kind[OCW_MAX_SUGGESTIONS];
static int         g_n_box;

/* Could it show: signed in, their settings here, no sections, not put away. */
static int wanted(const oca_model *m) {
    const char *v = m && m->authed && m->settings_synced ? oca_model_setting(m, OCG_SUGGEST_KEY) : "1";
    return !(v && v[0]) && !ocg_menu_sb()->n_custom;
}

void ocg_suggest_tick(const oca_model *m) {
    oca_client *c = ocg_ui_client();
    if (!c || c == g_asked || !wanted(m)) return;
    /* Their sections may be in the settings and not read yet. */
    oca_sidebar_opts o;
    oca_sidebar_opts_defaults(&o);
    oca_sidebar_opts_load(&o, m);
    g_asked = c;
    memset(g_off, 0, sizeof g_off);
    if (!o.n_custom) oca_client_sidebar_suggestions(c);
}

/* Suggestion `i`'s channels that have no place yet, into `ids`: their count,
 * 0 when fewer than two are left. */
static int left_of(const oca_model *m, int i, uint64_t *ids) {
    int n = 0;
    for (uint16_t k = 0; k < m->suggest.items[i].n; k++) {
        uint64_t id = m->suggest.items[i].ids[k];
        const oca_channel *c = oca_model_channel((oca_model *)m, id);
        if (!c || !c->joined || c->archived || oca_sidebar_is_starred(ocg_menu_sb(), id) || oca_sidebar_section_of(ocg_menu_sb(), id) >= 0) continue;
        ids[n++] = id;
    }
    return n >= 2 ? n : 0;
}

static int shown(const oca_model *m) {
    uint64_t ids[OCW_MAX_SUGGEST_CHANNELS];
    int n = 0;
    if (!m || !m->suggest_known || !wanted(m) || ocg_checklist_h(m) > 0) return 0;   /* one card at a time */
    for (int i = 0; i < m->suggest.n; i++) n += left_of(m, i, ids) > 0 && m->suggest.items[i].kind < OCW_MAX_SUGGESTIONS;
    return n;
}

float ocg_suggest_h(const oca_model *m) {
    int n = shown(m);
    return n ? OCG_UIS(36) + (float)n * OCG_UIS(44) + OCG_UIS(48) : 0.0f;
}

void ocg_suggest_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf r) {
    g_n_box = 0;
    g_create = g_later = ocg_draw_rf(0, 0, 0, 0);
    if (!shown(m)) return;
    ocg_rectf box = ocg_draw_rf(r.left + 8, r.top + 4, r.right - 8, r.bottom - 6);
    ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_text(rt, "Organise your sidebar?", ocg_draw_ui_b(), ocg_draw_rf(box.left + 12, box.top + 8, box.right - 12, box.top + 8 + OCG_UIS(22)), OCG_COL_TEXT);
    ocg_draw_control("suggest", "Organise your sidebar?", ocg_draw_rf(box.left, box.top, box.right, box.top + 8 + OCG_UIS(22)));
    float y = box.top + OCG_UIS(34);
    for (int i = 0; i < m->suggest.n; i++) {
        uint64_t ids[OCW_MAX_SUGGEST_CHANNELS];
        int n = left_of(m, i, ids), k = m->suggest.items[i].kind;
        if (!n || k >= (int)OCW_MAX_SUGGESTIONS) continue;
        char names[400];
        size_t o = 0;
        names[0] = '\0';
        for (int c = 0; c < n && o + 80 < sizeof names; c++) {
            const oca_channel *ch = oca_model_channel((oca_model *)m, ids[c]);
            o += (size_t)snprintf(names + o, sizeof names - o, "%s#%s", c ? ", " : "", ch && ch->name ? ch->name : "");
        }
        ocg_rectf row = ocg_draw_rf(box.left + 8, y, box.right - 8, y + OCG_UIS(42));
        ocg_rectf tick = ocg_draw_rf(row.left + 4, y + 3, row.left + 4 + OCG_UIS(16), y + 3 + OCG_UIS(16));
        if (!g_off[k]) {
            ocg_draw_fill_round(rt, tick, 3, OCG_COL_ACCENT);
            ocg_draw_lucide(rt, OCP_ICON_CHECK, ocg_draw_rf(tick.left + 2, tick.top + 2, tick.right - 2, tick.bottom - 2), OCG_COL_ON_ACCENT);
        } else ocg_draw_stroke_round(rt, tick, 3, OCG_COL_BORDER, 1.0f);
        ocg_draw_text(rt, NAME[k], ocg_draw_ui(), ocg_draw_rf(tick.right + 8, y, row.right, y + OCG_UIS(22)), OCG_COL_TEXT);
        ocg_draw_text(rt, names, ocg_draw_meta(), ocg_draw_rf(tick.right + 8, y + OCG_UIS(21), row.right, y + OCG_UIS(40)), OCG_COL_MUTED);
        char aid[32], an[480];
        snprintf(aid, sizeof aid, "suggest.%d", k);
        snprintf(an, sizeof an, "%s, %s: %s", NAME[k], g_off[k] ? "not ticked" : "ticked", names);
        ocg_draw_control(aid, an, row);
        g_box[g_n_box] = row;
        g_box_kind[g_n_box++] = (uint8_t)k;
        y += OCG_UIS(44);
    }
    const char *const LB[2] = { "Create", "Not now" };
    ocg_rectf *out[2] = { &g_create, &g_later };
    float x = box.left + 12;
    for (int k = 0; k < 2; k++) {
        float w = ocg_draw_text_width(LB[k], ocg_draw_meta()) + OCG_UIS(28);
        ocg_rectf b = ocg_draw_rf(x, y + 2, x + w, y + 2 + OCG_UIS(26));
        if (!k) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_ACCENT);
        else    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, LB[k], ocg_draw_meta(), ocg_draw_rf(b.left, b.top + 4, b.right, b.bottom), k ? OCG_COL_TEXT : OCG_COL_ON_ACCENT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        ocg_draw_control(k ? "suggest.later" : "suggest.create", LB[k], b);
        *out[k] = b;
        x = b.right + 8;
    }
}

static void create_ticked(const oca_model *m) {
    uint64_t ids[OCW_MAX_SUGGESTIONS][OCW_MAX_SUGGEST_CHANNELS];
    int n[OCW_MAX_SUGGESTIONS] = { 0 }, made = 0;
    for (int i = 0; i < m->suggest.n && i < (int)OCW_MAX_SUGGESTIONS; i++) n[i] = left_of(m, i, ids[i]);
    for (int i = 0; i < m->suggest.n && i < (int)OCW_MAX_SUGGESTIONS; i++) {
        int k = m->suggest.items[i].kind;
        if (!n[i] || k >= (int)OCW_MAX_SUGGESTIONS || g_off[k]) continue;
        int at = oca_sidebar_section_add(ocg_menu_sb(), NAME[k]);
        if (at < 0) break;
        for (int c = 0; c < n[i]; c++) oca_sidebar_assign(ocg_menu_sb(), ids[i][c], at);
        made++;
    }
    if (made) ocg_menu_sb_save();
    else ocg_feedback_failed("Tick a section to make first.");
}

int ocg_suggest_click(float x, float y) {
    const oca_model *m = ocg_ui_model();
    if (!m || !g_n_box) return 0;
    for (int i = 0; i < g_n_box; i++)
        if (ocg_draw_in_rect(g_box[i], x, y)) { g_off[g_box_kind[i]] ^= 1; ocg_ui_invalidate(); return 1; }
    if (ocg_draw_in_rect(g_create, x, y)) create_ticked(m);
    else if (ocg_draw_in_rect(g_later, x, y)) {
        if (ocg_ui_client()) oca_client_set_setting(ocg_ui_client(), OCG_SUGGEST_KEY, "1");
    } else return 0;
    ocg_ui_invalidate();
    return 1;
}
