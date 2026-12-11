/* The emoji picker and the emoji search. */

#include "ocg/emoji.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/reactions.h"
#include "ocg/ui.h"

/* The emoji this person picks (REQ-265): see ocg_emoji_usage_load. */
#define EMOJI_USAGE_SETTING_KEY "emoji.frequent"

static int g_adm_tab;

static float g_composer_h = 142.0f;

static oca_emoji_usage g_emoji_usage;

static char           g_emoji_usage_seen[OCW_SETTING_VALUE_MAX];

static int   g_pick_hover = -1;       /* emoji-picker cell under the pointer */

static ocg_rectf g_pick_manage;

static char g_q[48];             /* its search box's text */

static int g_focus = -1;

static int g_reveal;

static ocg_rectf    g_search_box;

static uint64_t g_pick_mid;

static int      g_pick_target = OCG_PICK_COMPOSER;

static ocg_rectf    g_pick_anchor;          /* OCG_PICK_STATUS / OCG_PICK_QUICK: what opened it */

static int      g_pick_quick_slot = -1; /* OCG_PICK_QUICK: the slot being chosen for */

static float    g_pick_scroll;

static ocg_rectf g_pick_panel;

static ocg_rectf g_pick_box;

static ocg_pick_cells g_pick_cells[256];

static int      g_n_pick_cells;

static ocg_pick_tones g_pick_tones[OCA_SKIN_COUNT];

static int      g_n_pick_tones;

void ocg_emoji_layout_emoji_find(ocg_window *hwnd) {
    (void)hwnd;
    if (!ocg_field_efind()) return;
    /* Custom emoji's find box, and the Members tab's: one box, one tab shown at a time. */
    int want = (ocg_ui_view() == OCG_VIEW_ADMIN) && (g_adm_tab == OCG_ADM_EMOJI || g_adm_tab == OCG_ADM_MEMBERS) &&
               !ocg_ui_window_is_covered() &&
               g_search_box.right > g_search_box.left;
    ocg_field_show(ocg_field_efind(), want);
}

void ocg_emoji_efind_changed(ocg_field *f) {
    snprintf(g_q, sizeof g_q, "%s", f->buf);
    g_focus = -1;        /* another list: its first row is a key away */
}

int ocg_emoji_efind_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (key == OCG_KEY_ESCAPE) { ocg_field_focus_set(NULL); return 1; }
    if (key == OCG_KEY_DOWN || key == OCG_KEY_RETURN || key == OCG_KEY_TAB) {
        ocg_field_focus_set(NULL);
        g_focus = 0;     /* the paint takes it back to -1 on an empty list */
        g_reveal = 1;
        return 1;
    }
    return 0;
}

/* A cell the picker shows whole, as a control: pressed, it is chosen as a
 * click on it is. Named by what it inserts. */
static void pick_cell_publish(int k, const char *emoji, ocg_rectf r, ocg_rectf body) {
    if (!emoji || r.top < body.top || r.bottom > body.bottom) return;
    char aid[32];
    snprintf(aid, sizeof aid, "emoji.pick.%d", k);
    ocg_draw_control(aid, emoji, r);
}

void ocg_emoji_draw_emoji_picker(ocg_gfx *rt, float x0, float w, float h) {
    g_n_pick_cells = 0;
    g_pick_manage = ocg_draw_rf(0, 0, 0, 0);
    g_n_pick_tones = 0;
    if (!ocg_ui_pick_open()) { g_pick_panel = ocg_draw_rf(0, 0, 0, 0); return; }

    float pw = 360; if (pw > w - 40) pw = w - 40;
    float ph = 300; if (ph > h - OCG_EMOJI_HEADER_H - g_composer_h - 20) ph = h - OCG_EMOJI_HEADER_H - g_composer_h - 20;
    float px, py;
    if (ocg_emoji_picker_floats()) {
        /* Anchored to the control that opened it, like the time picker
         * to its field: below the button, flipped above when the window's
         * bottom edge would clip it, clamped inside the window either way. */
        px = g_pick_anchor.left;
        if (px + pw > x0 + w - 8) px = x0 + w - 8 - pw;
        if (px < x0 + 8) px = x0 + 8;
        py = g_pick_anchor.bottom + 6;
        if (py + ph > h - 8) py = g_pick_anchor.top - ph - 6;
        if (py < 8) py = 8;
    } else {
        px = x0 + 20; py = h - g_composer_h - ph - 6;
        if (py < OCG_EMOJI_HEADER_H + 6) py = OCG_EMOJI_HEADER_H + 6;
    }
    g_pick_panel = ocg_draw_rf(px, py, px + pw, py + ph);

    ocg_draw_fill_round(rt, ocg_draw_rf(px + 2, py + 4, px + pw + 2, py + ph + 4), OCG_R_OVERLAY, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, g_pick_panel, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_pick_panel, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);

    /* THE TITLE STOPS WHERE THE SWATCHES START. Its rect used to run the full
     * width of the panel while the tone swatches were drawn, right-aligned,
     * into the same band -- fine while the title was short, and at the largest
     * text sizes "Add reaction" grew until it ran underneath six hands and
     * neither could be read.
     *
     * The swatch run is measured here, once, and both the title and the
     * swatches below take their geometry from it, so the two cannot disagree
     * about where the boundary is. The cell follows the text scale for the same
     * reason: the glyph inside it is drawn in an emoji format that grows, and a
     * cell fixed at 24 DIP was a cell the glyph outgrew. */
    /* THE WHOLE HEADER BAND FOLLOWS THE TEXT SCALE. Its offsets were plain
     * DIPs -- title at +8, swatches at +6 with a 22 tall cell, search box at
     * +32, grid at +68 -- while everything DRAWN in them is text and grows.
     * Scaling only the swatch cell's width, as the first pass did, left its
     * height at 22 and the taller glyph overflowed the cell and was cut by the
     * panel's own top edge: the row of hands came out with their tops shaved
     * off. A band whose height is fixed while its contents scale has a size at
     * which it clips, and the only question is which size. */
    float tone_w = OCG_UIS(24.0f), tone_h = OCG_UIS(22.0f);
    float hdr_pad = OCG_UIS(6.0f);
    float box_top = py + hdr_pad + tone_h + OCG_UIS(4.0f);
    float box_bot = box_top + OCG_SEARCH_BOX_H;
    float tones_w = tone_w * OCA_SKIN_COUNT;
    float title_r = px + pw - 14 - tones_w - 8;
    /* When there is not room for both, the TITLE goes. The swatches are a
     * control and the title is a label for a panel you just opened on purpose,
     * so the title is what can be spared. Clamping it to a minimum instead --
     * which is what the first attempt did -- gave it a rect too small for its
     * ink and let the ink run out of the rect and under the swatches, which is
     * the same collision arriving through the fix for it. */
    const char *ptitle = g_pick_target == OCG_PICK_STATUS ? "Status emoji"
                       : g_pick_target == OCG_PICK_QUICK ? "Quick reaction"
                       : g_pick_mid ? "Add reaction" : "Emoji";
    if (title_r - (px + 14) >= ocg_draw_text_width(ptitle, ocg_draw_title()))
        ocg_draw_text(rt, ptitle, ocg_draw_title(),
                  ocg_draw_rf(px + 14, py + hdr_pad, title_r, py + hdr_pad + tone_h),
                  OCG_COL_TEXT);

    g_pick_box = ocg_draw_rf(px + 12, box_top, px + pw - 12, box_bot);
    ocg_field_search_box_draw(rt, g_pick_box, OCG_COL_BASE);
    ocg_draw_control("emoji.search", "Search emoji", g_pick_box);   /* the box, as a control: pressed, it takes the keys */
    if (ocg_field_pick_edit()) ocg_field_draw(rt, ocg_field_pick_edit(), ocg_field_search_text_box(g_pick_box), OCG_COL_TEXT);

    char q[64] = "";
    if (ocg_field_pick_edit()) {
        snprintf(q, sizeof q, "%s", ocg_field_pick_edit()->buf);
    }

    /* Skin-tone swatches, in the panel header beside the title. Drawn from a
     * real tonable emoji rather than an abstract colour chip, so the choice is
     * shown in the thing it affects.
     *
     * Above the body clip on purpose: the first version drew these at the title
     * row AFTER PushAxisAlignedClip(body), where body starts 68px down the
     * panel — so they were clipped away entirely and the row simply never
     * appeared. Coordinates come from the panel, not from `body`, for the same
     * reason. */
    {
        const oca_emoji *sample = NULL;
        size_t all_n = 0;
        const oca_emoji *all = oca_emoji_all(&all_n);
        for (size_t i = 0; i < all_n && !sample; i++) if (all[i].tonable) sample = &all[i];
        if (sample) {
            static char sw[OCA_SKIN_COUNT][24];
            float tw = tone_w, tx = px + pw - 14 - tones_w;
            float ty = py + hdr_pad;
            for (int t = 0; t < OCA_SKIN_COUNT; t++) {
                ocg_rectf r = ocg_draw_rf(tx, ty, tx + tw - 2, ty + tone_h);
                oca_emoji_with_tone(sample, (uint8_t)t, sw[t], sizeof sw[t]);
                if (t == ocg_ui_skin_tone()) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_ACCENT_DIM);
                ocg_draw_emoji_glyph(rt, sw[t], r);
                {   /* A swatch, as a control: which tone, and whether it is the one in use. */
                    static const char *const TN[] = { "No skin tone", "Light skin tone", "Medium-light skin tone",
                                                      "Medium skin tone", "Medium-dark skin tone", "Dark skin tone" };
                    char aid[24], an[64];
                    snprintf(aid, sizeof aid, "emoji.tone.%d", t);
                    snprintf(an, sizeof an, "%s%s", t < (int)(sizeof TN / sizeof TN[0]) ? TN[t] : "Skin tone",
                             t == ocg_ui_skin_tone() ? ", selected" : "");
                    ocg_draw_control(aid, an, r);
                }
                if (g_n_pick_tones < OCA_SKIN_COUNT) {
                    g_pick_tones[g_n_pick_tones].r = r;
                    g_pick_tones[g_n_pick_tones].tone = t;
                    g_n_pick_tones++;
                }
                tx += tw;
            }
        }
    }

    ocg_rectf body = ocg_draw_rf(px + 8, box_bot + OCG_UIS(6.0f), px + pw - 8, py + ph - 8);
    ocg_gfx_clip_push(rt, ocg_draw_gr(body));

    /* Sized by the catalogue's own bound, not a round number: at 256 a browse
     * showed the first 256 entries and silently dropped every category after
     * them, which an 800-entry catalogue makes into most of the picker. */
    const oca_emoji *hits[OCA_EMOJI_MAX];
    size_t nh = oca_emoji_search(q[0] ? q : NULL, hits, OCA_EMOJI_MAX);

    float cell = 34, cols = (float)(int)((body.right - body.left) / cell);
    if (cols < 1) cols = 1;
    float y = body.top - g_pick_scroll, x = body.left;
    int col = 0, last_cat = -1;

    /* Frequently used (REQ-265), before everything, while nothing is searched:
     * the emoji used last, then by how often (oca_emoji_usage_rank). Ordinary
     * cells, so a pick here does what any pick does; a catalogue one drawn in
     * the reader's skin tone; a workspace one only while the workspace still
     * has it, and never in a quick-reaction slot's picker, which is catalogue
     * shortcodes alone. The strings a cell points at live in a pool that
     * outlives the frame and a pick's own note. */
    if (!q[0]) {
        static char fpool[OCA_EMOJI_FREQUENT_SHOW][OCA_EMOJI_USE_KEY];
        const char *ranked[OCA_EMOJI_FREQUENT_SHOW];
        size_t nr = oca_emoji_usage_rank(&g_emoji_usage, ranked, OCA_EMOJI_FREQUENT_SHOW);
        const oca_model *fm = ocg_ui_model();
        int nf = 0;
        for (size_t i = 0; i < nr; i++) {
            const char *key = ranked[i];
            if (key[0] == ':') {
                if (g_pick_target == OCG_PICK_QUICK || !fm) continue;
                size_t kl = strlen(key);
                int have = 0;
                for (size_t c = 0; c < fm->n_cemoji && !have; c++) {
                    const oca_custom_emoji *ce = &fm->cemoji[c];
                    if (strlen(ce->name) == kl - 2 && !strncmp(ce->name, key + 1, kl - 2)) have = 1;
                    for (uint8_t a = 0; a < ce->n_aliases && !have; a++)
                        if (strlen(ce->aliases[a]) == kl - 2 && !strncmp(ce->aliases[a], key + 1, kl - 2)) have = 1;
                }
                if (!have) continue;
                snprintf(fpool[nf++], sizeof fpool[0], "%s", key);
            } else {
                size_t an = 0;
                const oca_emoji *all = oca_emoji_all(&an), *e = NULL;
                for (size_t c = 0; c < an && !e; c++) if (!strcmp(all[c].name, key)) e = &all[c];
                if (!e) continue;
                char tb[OCA_EMOJI_USE_KEY];
                snprintf(fpool[nf++], sizeof fpool[0], "%s", ocg_ui_toned(e, tb, sizeof tb));
            }
        }
        if (nf) {
            ocg_draw_text(rt, "Frequently used", ocg_draw_meta(),
                      ocg_draw_rf(body.left + 4, y, body.right, y + 18), OCG_COL_FAINT);
            y += 20;
            for (int i = 0; i < nf; i++) {
                if (y + cell >= body.top && y <= body.bottom) {
                    ocg_rectf r = ocg_draw_rf(x, y, x + cell, y + cell);
                    if (g_n_pick_cells < 256) {
                        if (g_pick_hover == g_n_pick_cells)
                            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
                        g_pick_cells[g_n_pick_cells].r = r;
                        g_pick_cells[g_n_pick_cells].emoji = fpool[i];
                        pick_cell_publish(g_n_pick_cells, fpool[i], r, body);
                        g_n_pick_cells++;
                    }
                    ocg_draw_emoji_glyph(rt, fpool[i], r);
                }
                x += cell;
                if (++col >= (int)cols) { col = 0; x = body.left; y += cell; }
            }
            if (col != 0) { y += cell; col = 0; x = body.left; }
        }
    }

    /* The workspace's own emoji FIRST (REQ-072): they are the ones this workspace
     * invented and the ones a stock catalogue cannot offer, so burying them under
     * 1800 standard glyphs would make them unfindable. The cell stores a pointer, so
     * the ":name:" strings live in a pool that outlives the frame. */
    {
        static char pool[64][52];
        const oca_model *pm = ocg_ui_model();
        int np = 0;
        /* Not for a quick reaction: that set is catalogue shortcodes only. */
        if (pm && g_pick_target != OCG_PICK_QUICK) for (size_t i = 0; i < pm->n_cemoji && np < 64; i++) {
            if (q[0] && !strstr(pm->cemoji[i].name, q)) continue;
            snprintf(pool[np], sizeof pool[np], ":%s:", pm->cemoji[i].name);
            np++;
        }
        if (np) {
            if (!q[0]) {
                ocg_draw_text(rt, "This workspace", ocg_draw_meta(),
                          ocg_draw_rf(body.left + 4, y, body.right, y + 18), OCG_COL_FAINT);
                /* Manage: the catalogue behind these, for everyone (REQ-072). */
                float mw = ocg_draw_text_width("Manage", ocg_draw_meta()) + 8;
                ocg_rectf ml = ocg_draw_rf(body.right - 4 - mw, y, body.right - 4, y + 18);
                if (y + 18 >= body.top && y <= body.bottom) {
                    int hot = ocg_draw_in_rect(ml, ocg_draw_mouse_x(), ocg_draw_mouse_y());
                    ocg_draw_meta()->align = ST_ALIGN_RIGHT;
                    ocg_draw_text(rt, "Manage", ocg_draw_meta(), ml, hot ? OCG_COL_TEXT : OCG_COL_ACCENT);
                    ocg_draw_meta()->align = ST_ALIGN_LEFT;
                    g_pick_manage = ml;
                    ocg_draw_control("emoji.manage", "Manage custom emoji", ml);
                }
                y += 20;
            }
            for (int i = 0; i < np; i++) {
                if (y + cell >= body.top && y <= body.bottom) {
                    ocg_rectf r = ocg_draw_rf(x, y, x + cell, y + cell);
                    if (g_n_pick_cells < 256) {
                        if (g_pick_hover == g_n_pick_cells)
                            ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
                        g_pick_cells[g_n_pick_cells].r = r;
                        g_pick_cells[g_n_pick_cells].emoji = pool[i];
                        pick_cell_publish(g_n_pick_cells, pool[i], r, body);
                        g_n_pick_cells++;
                    }
                    ocg_draw_emoji_glyph(rt, pool[i], r);
                }
                x += cell;
                if (++col >= (int)cols) { col = 0; x = body.left; y += cell; }
            }
            if (col != 0) { y += cell; col = 0; x = body.left; }
        }
    }
    /* The toned strings a cell points at must outlive the frame, as with the
     * custom-emoji pool above. */
    static char tpool[256][24];
    int tn = 0;
    for (size_t i = 0; i < nh; i++) {
        /* Category headings only when browsing; a filtered list is already the
         * answer to a question and section breaks just fragment it. */
        if (!q[0] && hits[i]->category != last_cat) {
            if (col != 0) { y += cell; col = 0; x = body.left; }
            if (y + 18 >= body.top && y <= body.bottom)
                ocg_draw_text(rt, oca_emoji_category_name(hits[i]->category), ocg_draw_meta(),
                          ocg_draw_rf(body.left + 4, y, body.right, y + 18), OCG_COL_FAINT);
            y += 20;
            last_cat = hits[i]->category;
        }
        if (y + cell >= body.top && y <= body.bottom) {
            ocg_rectf r = ocg_draw_rf(x, y, x + cell, y + cell);
            const char *glyph = hits[i]->emoji;
            if (hits[i]->tonable && ocg_ui_skin_tone() != OCA_SKIN_DEFAULT && tn < 256) {
                glyph = ocg_ui_toned(hits[i], tpool[tn], sizeof tpool[tn]);
                tn++;
            }
            if (g_n_pick_cells < 256) {
                if (g_pick_hover == g_n_pick_cells)
                    ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
                g_pick_cells[g_n_pick_cells].r = r;
                g_pick_cells[g_n_pick_cells].emoji = glyph;
                pick_cell_publish(g_n_pick_cells, glyph, r, body);
                g_n_pick_cells++;
            }
            ocg_draw_emoji_glyph(rt, glyph, r);
        }
        x += cell;
        if (++col >= (int)cols) { col = 0; x = body.left; y += cell; }
    }
    if (col != 0) y += cell;

    float content = (y + g_pick_scroll) - body.top, visible = body.bottom - body.top;
    float maxs = content > visible ? content - visible : 0;
    if (g_pick_scroll > maxs) g_pick_scroll = maxs;
    if (g_pick_scroll < 0) g_pick_scroll = 0;
    if (nh == 0) ocg_draw_overlay_empty(rt, body, "No emoji match that.");
    ocg_gfx_clip_pop(rt);
}

void ocg_emoji_usage_load(const oca_model *m) {
    const char *v = m ? oca_model_setting((oca_model *)m, EMOJI_USAGE_SETTING_KEY) : NULL;
    if (!v) v = "";
    if (!strcmp(v, g_emoji_usage_seen)) return;
    snprintf(g_emoji_usage_seen, sizeof g_emoji_usage_seen, "%s", v);
    oca_emoji_usage_parse(&g_emoji_usage, v);
}

void ocg_emoji_usage_note(const char *emoji) {
    const oca_model *m = ocg_ui_model();
    if (!emoji || !emoji[0] || !ocg_ui_client() || !m || !m->settings_synced) return;
    ocg_emoji_usage_load(m);
    const char *key = emoji[0] == ':' ? emoji : ocg_reactions_quick_name_for(emoji);
    if (!key) return;
    oca_emoji_usage_note(&g_emoji_usage, key);
    char enc[OCW_SETTING_VALUE_MAX];
    oca_emoji_usage_encode(&g_emoji_usage, enc, sizeof enc);
    oca_client_set_setting(ocg_ui_client(), EMOJI_USAGE_SETTING_KEY, enc);
}

void ocg_emoji_picker_open_status(ocg_window *hwnd, ocg_rectf anchor) {
    (void)hwnd;
    ocg_emoji_usage_load(ocg_ui_model());
    ocg_ui_pick_open_set(1); g_pick_mid = 0; g_pick_scroll = 0;
    g_pick_target = OCG_PICK_STATUS;
    g_pick_anchor = anchor;
    if (ocg_field_pick_edit()) {
        ocg_field_set(ocg_field_pick_edit(), "");
        ocg_field_show(ocg_field_pick_edit(), 1);
        ocg_field_focus_set(ocg_field_pick_edit());
    }
    ocg_ui_invalidate();
}

void ocg_emoji_picker_open_quick(ocg_window *hwnd, int slot, ocg_rectf anchor) {
    ocg_emoji_picker_open_status(hwnd, anchor);
    g_pick_target = OCG_PICK_QUICK;
    g_pick_quick_slot = slot;
}

int ocg_emoji_picker_floats(void) {
    return g_pick_target == OCG_PICK_STATUS || g_pick_target == OCG_PICK_QUICK;
}

int ocg_emoji_runs(const char *utf8, ocg_emoji_run *out, int max) {
    const oca_model *m = ocg_ui_model();
    if (!m || !utf8) return 0;
    int n = 0;
    for (const char *p = strchr(utf8, ':'); p; p = strchr(p + 1, ':')) {
        const char *e = strchr(p + 1, ':');
        if (!e) break;
        size_t L = (size_t)(e - p - 1);
        if (L == 0 || L >= 48) { p = e; continue; }
        char name[48];
        memcpy(name, p + 1, L); name[L] = '\0';
        uint64_t aid = oca_model_custom_emoji(m, name);
        if (!aid) continue;          /* not a custom one: leave the text alone */
        if (out && n < max) {
            out[n].at = (size_t)(p - utf8);
            out[n].len = L + 2;
            out[n].aid = aid;
        }
        n++;
        p = e;                        /* do not let one colon start two runs */
    }
    return n;
}

/* This component's state, as the other components reach it. */
int  ocg_emoji_adm_tab(void) { return g_adm_tab; }
void ocg_emoji_adm_tab_set(int tab) { g_adm_tab = tab; }
float ocg_emoji_composer_h(void) { return g_composer_h; }
void  ocg_emoji_composer_h_set(float h) { g_composer_h = h; }
int   ocg_emoji_pick_hover(void) { return g_pick_hover; }
void  ocg_emoji_pick_hover_set(int cell) { g_pick_hover = cell; }
ocg_rectf ocg_emoji_pick_manage(void) { return g_pick_manage; }
const char *ocg_emoji_q(void) { return g_q; }
int  ocg_emoji_focus(void) { return g_focus; }
void ocg_emoji_focus_set(int row) { g_focus = row; }
int  ocg_emoji_reveal(void) { return g_reveal; }
void ocg_emoji_reveal_set(int on) { g_reveal = on; }
ocg_rectf ocg_emoji_search_box(void) { return g_search_box; }
void      ocg_emoji_search_box_set(ocg_rectf box) { g_search_box = box; }
uint64_t ocg_emoji_pick_mid(void) { return g_pick_mid; }
void     ocg_emoji_pick_mid_set(uint64_t mid) { g_pick_mid = mid; }
int      ocg_emoji_pick_target(void) { return g_pick_target; }
void     ocg_emoji_pick_target_set(int target) { g_pick_target = target; }
int      ocg_emoji_pick_quick_slot(void) { return g_pick_quick_slot; }
void     ocg_emoji_pick_quick_slot_set(int slot) { g_pick_quick_slot = slot; }
float    ocg_emoji_pick_scroll(void) { return g_pick_scroll; }
void     ocg_emoji_pick_scroll_set(float y) { g_pick_scroll = y; }
ocg_rectf ocg_emoji_pick_panel(void) { return g_pick_panel; }
const ocg_pick_cells *ocg_emoji_pick_cells(void) { return g_pick_cells; }
int      ocg_emoji_n_pick_cells(void) { return g_n_pick_cells; }
const ocg_pick_tones *ocg_emoji_pick_tones(void) { return g_pick_tones; }
int      ocg_emoji_n_pick_tones(void) { return g_n_pick_tones; }
