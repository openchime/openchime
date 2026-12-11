/* Search: the search panel, its filters and results. */

#include "ocg/search.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/files.h"
#include "ocg/members.h"
#include "ocg/modal.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

static ocg_searchrows g_searchrows[128];

static int g_n_searchrows;

static ocg_rectf g_srch_more_btn;   /* next page of search results */
static ocg_rectf g_srch_excl_btn;   /* "N conversations left out of search" (REQ-081) */

/* How many are left out, said after the results, where it opens the list to put
 * them back. Its height, or 0 when none are. */
static float excluded_line(ocg_gfx *rt, const oca_model *m, float x, float y, float right) {
    g_srch_excl_btn = ocg_draw_rf(0, 0, 0, 0);
    if (!m->n_search_excluded) return 0;
    char line[96];
    snprintf(line, sizeof line, m->n_search_excluded == 1 ? "1 conversation left out of search"
                                                         : "%u conversations left out of search",
             (unsigned)m->n_search_excluded);
    float w = ocg_draw_text_width(line, ocg_draw_meta()) + 4;
    if (x + w > right) w = right - x;
    g_srch_excl_btn = ocg_draw_rf(x, y, x + w, y + 22);
    ocg_draw_text(rt, line, ocg_draw_meta(), g_srch_excl_btn, OCG_COL_ACCENT);
    ocg_draw_control("search.excluded", line, g_srch_excl_btn);
    return 28;
}

ocg_rectf ocg_search_excluded_btn(void) { return g_srch_excl_btn; }

/* The conversations left out, each ticked; unticking one and OK puts it back. */
void ocg_search_excluded_open(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!m || !m->n_search_excluded || !ocg_ui_client()) return;
    static char labels[OCG_FORM_MAX_FIELDS][96];
    uint64_t ids[OCG_FORM_MAX_FIELDS];
    ocg_text_field f[OCG_FORM_MAX_FIELDS];
    memset(f, 0, sizeof f);
    int n = 0;
    for (uint16_t i = 0; i < m->n_search_excluded && n < OCG_FORM_MAX_FIELDS; i++) {
        const oca_channel *c = oca_model_channel((oca_model *)m, m->search_excluded[i]);
        if (c) ocg_ui_channel_label(m, c, labels[n], sizeof labels[n]);
        else   snprintf(labels[n], sizeof labels[n], "A conversation you have left");
        ids[n] = m->search_excluded[i];
        f[n].kind = OCG_FF_CHECK; f[n].label = labels[n]; f[n].hint = "Left out of search";
        snprintf(f[n].value, sizeof f[n].value, "1");
        n++;
    }
    if (!ocg_modal_form_dialog(hwnd, "Left out of search", f, n)) return;
    for (int k = 0; k < n; k++)
        if (f[k].value[0] != '1') oca_client_set_search_exclude(ocg_ui_client(), ids[k], 0);
}

static uint8_t g_sort;

static ocg_rectf g_srch_sort_btn[3];

static ocg_rectf    g_top_box;

static uint8_t  g_top_kind = OCA_ST_MESSAGES;

static uint64_t g_top_scope;

static ocg_rectf    g_srch_widen;           /* "Search everywhere", in a scoped search's results */
static ocg_rectf    g_srch_save[2];         /* "Save as channel", "Save for me" (SEARCH-CHANNELS.md) */

static ocg_rectf  g_sf_r[OCG_SF_N];

static int    g_sf_focus = -1;

static float    g_srch_scroll;          /* search-results scroll offset, px */

static float    g_srch_max;             /* its maximum, computed at paint */

void ocg_search_layout_search(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_field_srch()) return;
    /* `covered` matters here too: the search box is a middle-column overlay, and
     * a modal drawn over it would otherwise leave this ocg_field taking input under
     * its card.
     *
     * And `ocg_ui_transcript_shell()`, for the same reason as the natives take above.
     * This box was gated on `ocg_search_open` ALONE, which is a MODEL flag and so
     * outlives the view that owns the surface: leaving search open and going to
     * DMs left the box (a native EDIT then) floating over the "New direct message" list,
     * covering the third person in it. That the other two boxes were safe is not
     * an accident — each is gated on its own view (`OCG_VIEW_FILES`, `OCG_SBK_CHANNELS`)
     * — and ocg_ui_layout_find's comment claiming search "is already gated on its own
     * pane's open flag" is exactly the assumption that was wrong: `ocg_ui_pick_open()`
     * is a static the paint pass clears on leaving the shell, `ocg_search_open` is
     * not. Reported from a screenshot of the running client. */
    /* It lives in the top bar now, so it is shown whenever the bar is,
     * unless something covers the window. */
    (void)hwnd;
    ocg_field_show(ocg_field_srch(), m && ocg_ui_scene_dy() > 0 && !ocg_ui_window_is_covered() && g_top_box.right > g_top_box.left);
    /* The filters panel's date fields: with the results, as the panel is. */
    int panel = m && m->search_open && ocg_ui_transcript_shell() && !ocg_ui_dm_index_view() && !ocg_ui_window_is_covered();
    for (int i = 0; i < 3; i++)
        if (ocg_field_sf_date()[i]) ocg_field_show(ocg_field_sf_date()[i], panel && g_sf_r[OCG_SF_AFTER + i].right > g_sf_r[OCG_SF_AFTER + i].left);
}

/* Run whatever is currently in the query box. */
static void search_submit(void) {
    if (!ocg_field_srch() || !ocg_ui_client()) return;
    char q[256];
    snprintf(q, sizeof q, "%s", ocg_field_srch()->buf);
    if (!q[0]) return;
    g_srch_scroll = 0;
    ocg_ui_view_set(OCG_VIEW_HOME);                 /* the results are a middle-column overlay */
    oca_client_search_in(ocg_ui_client(), q, g_sort, g_top_scope);
}

/* A panel control writes its operator into the field's text and runs the
 * search again, in its order and its conversation (REQ-081). */
static void sf_apply(const char *op, const char *value) {
    if (!ocg_field_srch()) return;
    char nq[256];
    if (oct_searchq_set(ocg_field_srch()->buf, op, value, nq, sizeof nq) != 0) {
        ocg_feedback_failed("That filter does not fit the search. Shorten the words first.");
        return;
    }
    ocg_field_set(ocg_field_srch(), nq);
    search_submit();
}

/* The author: everyone by display name, Anyone first. */
static void sf_pick_author(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    static char opts[16384];
    static const char *names[1024];
    size_t used = 0; int n = 0;
    used += (size_t)snprintf(opts, sizeof opts, "Anyone");
    names[n++] = "";
    oct_searchq pq; oct_searchq_parse(ocg_field_srch() ? ocg_field_srch()->buf : "", &pq);
    int cur = 0;
    for (size_t i = 0; i < m->n_users && n < 1024; i++) {
        const char *nm = m->users[i].name;
        if (!nm[0] || strchr(nm, '|') || strchr(nm, '"') || used + strlen(nm) + 2 >= sizeof opts) continue;
        used += (size_t)snprintf(opts + used, sizeof opts - used, "|%s", nm);
        if (!strcmp(nm, pq.from)) cur = n;
        names[n++] = nm;
    }
    char dflt[8]; snprintf(dflt, sizeof dflt, "%d", cur);
    ocg_text_field f[1] = { { OCG_FF_SELECT, "From", opts, "" } };
    snprintf(f[0].value, sizeof f[0].value, "%s", dflt);
    if (!ocg_modal_form_dialog(hwnd, "Messages from", f, 1)) return;
    int pick = atoi(f[0].value);
    if (pick >= 0 && pick < n) sf_apply("from", names[pick]);
}

/* The channel: the person's channels by name, Anywhere first. */
static void sf_pick_channel(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    static char opts[16384];
    static const char *names[1024];
    size_t used = 0; int n = 0;
    used += (size_t)snprintf(opts, sizeof opts, "Anywhere");
    names[n++] = "";
    oct_searchq pq; oct_searchq_parse(ocg_field_srch() ? ocg_field_srch()->buf : "", &pq);
    int cur = 0;
    for (size_t i = 0; i < m->n_channels && n < 1024; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind == OCW_CHANNEL_KIND_DM || !c->joined || !c->name || !c->name[0]) continue;
        if (strchr(c->name, '|') || used + strlen(c->name) + 3 >= sizeof opts) continue;
        used += (size_t)snprintf(opts + used, sizeof opts - used, "|#%s", c->name);
        if (!strcmp(c->name, pq.in)) cur = n;
        names[n++] = c->name;
    }
    ocg_text_field f[1] = { { OCG_FF_SELECT, "In", opts, "" } };
    snprintf(f[0].value, sizeof f[0].value, "%d", cur);
    if (!ocg_modal_form_dialog(hwnd, "Messages in", f, 1)) return;
    int pick = atoi(f[0].value);
    if (pick >= 0 && pick < n) sf_apply("in", names[pick]);
}

/* One of "what it has", turned on or off: the whole set is written. */
static void sf_toggle_has(int i) {
    static const unsigned HB[4] = { OCT_SQ_HAS_FILE, OCT_SQ_HAS_LINK, OCT_SQ_HAS_IMAGE, OCT_SQ_HAS_VIDEO };
    static const char *const HN[4] = { "file", "link", "image", "video" };
    oct_searchq pq; oct_searchq_parse(ocg_field_srch() ? ocg_field_srch()->buf : "", &pq);
    unsigned mask = pq.has ^ HB[i];
    char v[48] = ""; size_t n = 0;
    for (int k = 0; k < 4; k++)
        if (mask & HB[k]) n += (size_t)snprintf(v + n, sizeof v - n, "%s%s", n ? "," : "", HN[k]);
    sf_apply("has", v);
}

/* A date field's text, applied: a day as YYYY-MM-DD, or nothing to remove it. */
static void sf_apply_date(int i) {
    static const char *const OP[3] = { "after", "before", "on" };
    if (!ocg_field_sf_date()[i]) return;
    const char *v = ocg_field_sf_date()[i]->buf;
    if (v[0] && !oct_day_start_ms(v)) { ocg_feedback_failed("Type the date as YYYY-MM-DD, for example 2026-03-04."); return; }
    sf_apply(OP[i], v);
}

void ocg_search_sf_activate(ocg_window *hwnd, int k) {
    g_sf_focus = k;
    if (k == OCG_SF_FROM) sf_pick_author(hwnd);
    else if (k == OCG_SF_IN) sf_pick_channel(hwnd);
    else if (k >= OCG_SF_FILE && k <= OCG_SF_VIDEO) sf_toggle_has(k - OCG_SF_FILE);
    else if (k >= OCG_SF_AFTER && k < OCG_SF_N && ocg_field_sf_date()[k - OCG_SF_AFTER]) {
        ocg_field_focus_set(ocg_field_sf_date()[k - OCG_SF_AFTER]);
        ocg_field_select_all(ocg_field_sf_date()[k - OCG_SF_AFTER]);
    }
    ocg_ui_invalidate();
}

/* Tab and Shift+Tab through the panel in the order drawn; past either end, back
 * to the top bar's field. */
static void sf_step(int dir) {
    int k = g_sf_focus + dir;
    if (k < 0 || k >= OCG_SF_N) { g_sf_focus = -1; ocg_field_focus_set(ocg_field_srch()); ocg_ui_invalidate(); return; }
    g_sf_focus = k;
    if (k >= OCG_SF_AFTER && ocg_field_sf_date()[k - OCG_SF_AFTER]) {
        ocg_field_focus_set(ocg_field_sf_date()[k - OCG_SF_AFTER]);
        ocg_field_select_all(ocg_field_sf_date()[k - OCG_SF_AFTER]);
    } else {
        ocg_field_focus_set(NULL);
    }
    ocg_ui_invalidate();
}

static void search_close_from_panel(void) {
    g_sf_focus = -1;
    if (ocg_field_srch()) ocg_field_set(ocg_field_srch(), "");
    if (ocg_ui_client()) oca_client_close_search(ocg_ui_client());
    ocg_composer_ed_focus(ocg_bars_main());
    ocg_ui_invalidate();
}

int ocg_search_sf_key(ocg_window *hwnd, int key) {
    const oca_model *m = ocg_ui_model();
    if (g_sf_focus < 0 || g_sf_focus >= OCG_SF_AFTER || !m || !m->search_open) { g_sf_focus = -1; return 0; }
    if (key == OCG_KEY_TAB) { sf_step(ocg_ui_mod_down(OCG_KEY_SHIFT) ? -1 : 1); return 1; }
    if (key == OCG_KEY_ESCAPE) { search_close_from_panel(); return 1; }
    if (key == OCG_KEY_SPACE && g_sf_focus >= OCG_SF_FILE) { ocg_search_sf_activate(hwnd, g_sf_focus); return 1; }
    if (key == OCG_KEY_RETURN) { ocg_search_sf_activate(hwnd, g_sf_focus); return 1; }
    return 1;
}

int ocg_search_sf_date_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)ctrl;
    int i = -1;
    for (int k = 0; k < 3; k++) if (ocg_field_sf_date()[k] == f) i = k;
    if (i < 0) return 0;
    g_sf_focus = OCG_SF_AFTER + i;
    if (key == OCG_KEY_RETURN) { sf_apply_date(i); return 1; }
    if (key == OCG_KEY_TAB) { sf_step(shift ? -1 : 1); return 1; }
    if (key == OCG_KEY_ESCAPE) { search_close_from_panel(); return 1; }
    return 0;
}

void ocg_search_open(ocg_window *hwnd) {
    if (!ocg_ui_client() || !ocg_field_srch()) return;
    ocg_search_layout_search(hwnd);
    ocg_field_focus_set(ocg_field_srch());
    ocg_field_select_all(ocg_field_srch());
    ocg_ui_invalidate();
}

int ocg_search_srch_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)ctrl;
    if (key == OCG_KEY_RETURN) { if (g_top_kind == OCA_ST_MESSAGES) search_submit(); return 1; }
    if (key == OCG_KEY_TAB && !shift) {          /* on into the results' filters (REQ-081) */
        const oca_model *tm = ocg_ui_model();
        if (tm && tm->search_open) { sf_step(1); return 1; }
    }
    if (key == OCG_KEY_ESCAPE) {
        ocg_field_set(f, "");
        ocg_files_file_q()[0] = '\0';
        ocg_members_dir_filter()[0] = '\0';
        if (ocg_ui_client()) oca_client_close_search(ocg_ui_client());
        ocg_composer_ed_focus(ocg_bars_main());
        return 1;
    }
    return 0;
}

void ocg_search_srch_changed(ocg_field *f) {
    if (g_top_kind == OCA_ST_FILES) snprintf(ocg_files_file_q(), OCG_FILES_FILE_Q_CAP, "%s", f->buf);
    else if (g_top_kind == OCA_ST_PEOPLE) {
        snprintf(ocg_members_dir_filter(), OCG_MEMBERS_DIR_FILTER_CAP, "%s", f->buf);
        ocg_draw_ovl_scroll_set(0);          /* a new query starts at the top */
    }
}

/* The filters panel, drawn from the field's text each frame (oct_searchq_parse)
 * under the top bar's field: the author, the channel, what the message has,
 * and its dates. Each control writes its operator into the text
 * (oct_searchq_set) and runs the search again. Returns where the results start. */
static float sf_panel_draw(ocg_gfx *rt, ocg_rectf body) {
    oct_searchq pq;
    oct_searchq_parse(ocg_field_srch() ? ocg_field_srch()->buf : "", &pq);
    for (int k = 0; k < OCG_SF_N; k++) g_sf_r[k] = ocg_draw_rf(0, 0, 0, 0);
    float x = body.left + 20, y = body.top, h = OCG_UIS(26.0f);
    char lbl[96];
    for (int k = OCG_SF_FROM; k <= OCG_SF_IN; k++) {           /* the two pickers */
        if (k == OCG_SF_FROM) snprintf(lbl, sizeof lbl, "From: %s \xE2\x96\xBE", pq.from[0] ? pq.from : "Anyone");
        else              snprintf(lbl, sizeof lbl, "In: %s%s \xE2\x96\xBE", pq.in[0] ? "#" : "", pq.in[0] ? pq.in : "Anywhere");
        float w = ocg_draw_text_width(lbl, ocg_draw_meta()) + OCG_UIS(20.0f);
        ocg_rectf b = ocg_draw_rf(x, y, x + w, y + h);
        int on = (k == OCG_SF_FROM) ? pq.from[0] != 0 : pq.in[0] != 0;
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y()) ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, on ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, lbl, ocg_draw_meta(), b, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        g_sf_r[k] = b;
        x = b.right + OCG_UIS(8.0f);
    }
    static const char *const HL[4] = { "Files", "Links", "Images", "Videos" };
    static const unsigned HB[4] = { OCT_SQ_HAS_FILE, OCT_SQ_HAS_LINK, OCT_SQ_HAS_IMAGE, OCT_SQ_HAS_VIDEO };
    x += OCG_UIS(8.0f);
    for (int i = 0; i < 4; i++) {                       /* what it has */
        float bx = OCG_UIS(14.0f), w = bx + OCG_UIS(6.0f) + ocg_draw_text_width(HL[i], ocg_draw_meta()) + OCG_UIS(10.0f);
        if (x + w > body.right - 16) { x = body.left + 20; y += h + OCG_UIS(6.0f); }
        ocg_rectf b = ocg_draw_rf(x, y, x + w, y + h);
        ocg_rectf chk = ocg_draw_rf(x + OCG_UIS(4.0f), y + (h - bx) / 2, x + OCG_UIS(4.0f) + bx, y + (h + bx) / 2);
        if (pq.has & HB[i]) {
            ocg_draw_fill_round(rt, chk, OCG_R_CONTROL, OCG_COL_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "\u2713", ocg_draw_meta(), chk, OCG_COL_ON_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        } else {
            ocg_draw_stroke_round(rt, chk, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        }
        ocg_draw_text(rt, HL[i], ocg_draw_meta(), ocg_draw_rf(chk.right + OCG_UIS(6.0f), y, b.right, y + h), OCG_COL_TEXT);
        g_sf_r[OCG_SF_FILE + i] = b;
        x = b.right + OCG_UIS(4.0f);
    }
    y += h + OCG_UIS(8.0f);
    x = body.left + 20;
    static const char *const DL[3] = { "After", "Before", "On" };
    int on_day = pq.after[0] && !strcmp(pq.after, pq.before);
    const char *dv[3] = { on_day ? "" : pq.after, on_day ? "" : pq.before, on_day ? pq.after : "" };
    for (int i = 0; i < 3; i++) {                       /* the dates, as typed */
        float lw = ocg_draw_text_width(DL[i], ocg_draw_meta()) + OCG_UIS(6.0f), fw = OCG_UIS(104.0f);
        ocg_draw_text(rt, DL[i], ocg_draw_meta(), ocg_draw_rf(x, y, x + lw, y + h), OCG_COL_MUTED);
        ocg_rectf b = ocg_draw_rf(x + lw, y, x + lw + fw, y + h);
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, ocg_field_focus() == ocg_field_sf_date()[i] ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
        if (ocg_field_sf_date()[i]) {
            if (ocg_field_focus() != ocg_field_sf_date()[i] && strcmp(ocg_field_sf_date()[i]->buf, dv[i])) ocg_field_set(ocg_field_sf_date()[i], dv[i]);
            ocg_field_draw(rt, ocg_field_sf_date()[i], ocg_draw_rf(b.left + 6, b.top, b.right - 6, b.bottom), OCG_COL_TEXT);
        }
        g_sf_r[OCG_SF_AFTER + i] = b;
        x = b.right + OCG_UIS(12.0f);
    }
    /* The control with the keyboard, ringed. */
    if (g_sf_focus >= 0 && g_sf_focus < OCG_SF_AFTER && g_sf_r[g_sf_focus].right > g_sf_r[g_sf_focus].left)
        ocg_draw_stroke_round(rt, g_sf_r[g_sf_focus], OCG_R_CONTROL, OCG_COL_ACCENT, 2.0f);
    return y + h + OCG_UIS(10.0f);
}

/* ---- Search's tabs (Messages, Files, Channels, People) ---- */

static int g_stab;
static ocg_rectf g_stab_r[OCG_STAB_COUNT];
#define KROW_MAX 64
static struct { ocg_rectf r; int kind; uint64_t id, cid, mid; } g_krow[KROW_MAX];
static int g_n_krow;
static ocg_rectf g_kmore;

int ocg_search_tab(void) { return g_stab; }

/* The tab strip, each with what it holds: the rows loaded, "+" with more. */
static float stab_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    static const char *const L[OCG_STAB_COUNT] = { "Messages", "Files", "Channels", "People" };
    static const char *const AID[OCG_STAB_COUNT] = { "search.tab.messages", "search.tab.files", "search.tab.channels", "search.tab.people" };
    size_t ix[256];
    size_t cnt[OCG_STAB_COUNT] = {
        m->n_search, m->n_sfiles,
        m->search_query[0] ? oca_model_search_channels(m, m->search_query, ix, 256) : 0,
        m->search_query[0] ? oca_model_search_people(m, m->search_query, ix, 256) : 0,
    };
    int more[OCG_STAB_COUNT] = { m->search_truncated != 0, m->sfiles_more != 0, 0, 0 };
    float x = body.left + 20, y = body.top, h = OCG_UIS(28);
    for (int k = 0; k < OCG_STAB_COUNT; k++) {
        char t[48];
        if (m->search_query[0]) snprintf(t, sizeof t, "%s %zu%s", L[k], cnt[k], more[k] ? "+" : "");
        else snprintf(t, sizeof t, "%s", L[k]);
        float w = ocg_draw_text_width(t, ocg_draw_ui()) + OCG_UIS(16);
        ocg_rectf r = ocg_draw_rf(x, y, x + w, y + h);
        int on = g_stab == k, hot = !on && ocg_draw_in_rect(r, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hot) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, t, ocg_draw_ui(), ocg_draw_rf(r.left, r.top + 2, r.right, r.bottom), on ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        if (on) ocg_draw_fill(rt, ocg_draw_rf(r.left + 4, r.bottom - 2, r.right - 4, r.bottom), OCG_COL_ACCENT);
        g_stab_r[k] = r;
        char nm[64];
        snprintf(nm, sizeof nm, "%s%s", t, on ? ", selected" : "");
        ocg_draw_control(AID[k], nm, r);
        x = r.right + OCG_UIS(6);
    }
    ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + h, body.right - 16, y + h + 1), OCG_COL_BORDER);
    return y + h + OCG_UIS(10);
}

static void krow_add(ocg_rectf r, int kind, uint64_t id, uint64_t cid, uint64_t mid, const char *aid, const char *name) {
    if (g_n_krow >= KROW_MAX) return;
    g_krow[g_n_krow].r = r; g_krow[g_n_krow].kind = kind; g_krow[g_n_krow].id = id;
    g_krow[g_n_krow].cid = cid; g_krow[g_n_krow].mid = mid; g_n_krow++;
    ocg_draw_control(aid, name, r);
}

/* Files, Channels or People: two lines a row, the match in the first. */
static void kind_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    float rowh = OCG_UIS(48), y = body.top;
    char l1[300], l2[300], aid[48], nm[600];
    const char *q = m->search_query;
    size_t ix[256], n = 0;
    if (g_stab == OCG_STAB_FILES) n = m->n_sfiles;
    else if (g_stab == OCG_STAB_CHANNELS) n = oca_model_search_channels(m, q, ix, 256);
    else n = oca_model_search_people(m, q, ix, 256);
    if (!n) {
        const char *none = g_stab == OCG_STAB_FILES ? (m->sfiles_loading ? "Looking\xE2\x80\xA6" : "No files match.")
                         : g_stab == OCG_STAB_CHANNELS ? "No channels match." : "No people match.";
        ocg_draw_text(rt, none, ocg_draw_meta(), ocg_draw_rf(body.left + 20, y, body.right - 16, y + 18), OCG_COL_MUTED);
        return;
    }
    ocg_gfx_clip_push(rt, ocg_draw_gr(body));
    for (size_t i = 0; i < n && y + rowh <= body.bottom + rowh; i++) {
        uint64_t id = 0, cid = 0, mid = 0;
        if (g_stab == OCG_STAB_FILES) {
            const oca_file_view *f = &m->sfiles[i];
            const oca_channel *c = oca_model_channel((oca_model *)m, f->channel_id);
            char sz[32];
            ocg_ui_human_bytes(f->size, sz, sizeof sz);
            snprintf(l1, sizeof l1, "%s", f->filename);
            snprintf(l2, sizeof l2, "%s  \xC2\xB7  %s  \xC2\xB7  %s", (c && c->name) ? c->name : "a channel", sz, f->mime);
            id = f->id; cid = f->channel_id; mid = f->message_id;
            snprintf(aid, sizeof aid, "search.file.%llu", (unsigned long long)id);
        } else if (g_stab == OCG_STAB_CHANNELS) {
            const oca_channel *c = &m->channels[ix[i]];
            snprintf(l1, sizeof l1, "%s %s", c->is_public ? "#" : "\xF0\x9F\x94\x92", c->name);
            snprintf(l2, sizeof l2, "%s%s%s", c->joined ? "" : "Not joined", (!c->joined && c->topic && c->topic[0]) ? "  \xC2\xB7  " : "",
                     c->topic ? c->topic : "");
            id = cid = c->channel_id;
            snprintf(aid, sizeof aid, "search.channel.%llu", (unsigned long long)id);
        } else {
            const oca_member *u = &m->users[ix[i]];
            snprintf(l1, sizeof l1, "%s", u->label[0] ? u->label : u->name);
            snprintf(l2, sizeof l2, "@%s%s%s", u->name, u->title[0] ? "  \xC2\xB7  " : "", u->title);
            id = u->user_id;
            snprintf(aid, sizeof aid, "search.person.%llu", (unsigned long long)id);
        }
        ocg_rectf r = ocg_draw_rf(body.left + 20, y, body.right - 16, y + rowh);
        if (ocg_draw_in_rect(r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_text_hl(rt, l1, ocg_draw_ui(), ocg_draw_rf(r.left + 6, y + 4, r.right - 6, y + 24), OCG_COL_TEXT, q);
        ocg_draw_text(rt, l2, ocg_draw_meta(), ocg_draw_rf(r.left + 6, y + 24, r.right - 6, y + 44), OCG_COL_MUTED);
        ocg_draw_fill(rt, ocg_draw_rf(r.left, y + rowh - 1, r.right, y + rowh), OCG_COL_BORDER);
        snprintf(nm, sizeof nm, "%s, %s", l1, l2);
        krow_add(r, g_stab, id, cid, mid, aid, nm);
        y += rowh;
    }
    ocg_gfx_clip_pop(rt);
    g_kmore = ocg_draw_rf(0, 0, 0, 0);
    if (g_stab == OCG_STAB_FILES && m->sfiles_more && y + 36 < body.bottom) {
        g_kmore = ocg_draw_rf(body.left + 20, y + 6, body.left + 170, y + 36);
        ocg_draw_fill_round(rt, g_kmore, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_kmore, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Load more files", ocg_draw_ui(), ocg_draw_rf(g_kmore.left, g_kmore.top + 1, g_kmore.right, g_kmore.bottom), OCG_COL_TEXT);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        ocg_draw_control("search.files.more", "Load more files", g_kmore);
    }
}

int ocg_search_click(ocg_window *hwnd, float x, float y) {
    (void)hwnd;
    for (int k = 0; k < OCG_STAB_COUNT; k++)
        if (ocg_draw_in_rect(g_stab_r[k], x, y)) { g_stab = k; g_srch_scroll = 0; ocg_ui_invalidate(); return 1; }
    if (g_stab == OCG_STAB_MESSAGES) return 0;
    if (ocg_draw_in_rect(g_kmore, x, y)) { oca_client_search_files_more(ocg_ui_client()); return 1; }
    for (int i = 0; i < g_n_krow; i++) {
        if (!ocg_draw_in_rect(g_krow[i].r, x, y)) continue;
        if (g_krow[i].kind == OCG_STAB_FILES) {           /* the message it came on */
            ocg_history_jump_mid_set(g_krow[i].mid);
            ocg_history_jump_deadline_set(ocg_ui_now_ms() + 4000);
            ocg_ui_select_channel(g_krow[i].cid);
            ocg_history_hist_jump(ocg_ui_sel(), ocg_history_jump_mid());
        } else if (g_krow[i].kind == OCG_STAB_CHANNELS) { /* opened, joined first if need be */
            const oca_model *m = ocg_ui_model();
            const oca_channel *c = m ? oca_model_channel((oca_model *)m, g_krow[i].cid) : NULL;
            if (c && !c->joined) oca_client_join_channel(ocg_ui_client(), g_krow[i].cid);
            ocg_ui_select_channel(g_krow[i].cid);
        } else {                                           /* their profile */
            ocg_ui_profile_uid_set(g_krow[i].id);
            ocg_ui_rp_push(OCG_RP_PROFILE);
        }
        return 1;
    }
    return 0;
}

void ocg_search_draw_search(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = ocg_draw_pane_header(rt, reg, "Search");
    g_n_searchrows = 0;
    g_n_krow = 0;
    g_kmore = ocg_draw_rf(0, 0, 0, 0);
    /* The Files tab follows the query, whichever way it was run. */
    if (ocg_ui_client() && strcmp(m->search_query, m->sfiles_query)) oca_client_search_files(ocg_ui_client(), m->search_query);
    body.top += 6;
    body.top = stab_draw(rt, m, body);
    if (g_stab != OCG_STAB_MESSAGES) { kind_draw(rt, m, body); return; }

    /* The query is typed in the top bar's field; this is its results.
     * A search limited to one conversation offers to look everywhere. */
    body.top += 10;
    body.top = sf_panel_draw(rt, body);
    g_srch_widen = ocg_draw_rf(0, 0, 0, 0);
    g_srch_save[0] = g_srch_save[1] = ocg_draw_rf(0, 0, 0, 0);
    if (m->search_query[0]) {
        /* The query as a place: a channel of what it finds in public channels,
         * which others may join, or one of what it finds anywhere you can
         * read, yours alone (SEARCH-CHANNELS.md). */
        static const char *const SL[2] = { "Save as channel", "Save for me" };
        static const char *const SN[2] = { "Save as a channel: what public channels say", "Save for me: what I can read anywhere" };
        static const char *const SID[2] = { "search.save.channel", "search.save.mine" };
        float x = body.right - 16;
        for (int k = 1; k >= 0; k--) {
            float bw = ocg_draw_text_width(SL[k], ocg_draw_meta()) + 16;
            g_srch_save[k] = ocg_draw_rf(x - bw, body.top, x, body.top + 20);
            int hot = ocg_draw_in_rect(g_srch_save[k], ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, g_srch_save[k], OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, g_srch_save[k], OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, SL[k], ocg_draw_meta(), g_srch_save[k], OCG_COL_TEXT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            ocg_draw_control(SID[k], SN[k], g_srch_save[k]);
            x = g_srch_save[k].left - 6;
        }
        if (!m->search_scope) body.top += 26;
    }
    if (m->search_scope && m->search_query[0]) {
        const char *wl = "Search everywhere";
        float ww = ocg_draw_text_width(wl, ocg_draw_meta()) + 16;
        g_srch_widen = ocg_draw_rf(body.left + 20, body.top, body.left + 20 + ww, body.top + 20);
        ocg_draw_control("search.everywhere", wl, g_srch_widen);   /* as a control (REQ-290) */
        int hot = ocg_draw_in_rect(g_srch_widen, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, g_srch_widen, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_srch_widen, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, wl, ocg_draw_meta(), g_srch_widen, OCG_COL_ACCENT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        body.top += 26;
    }

    /* A count line, so "5 results" and "no matches" are told apart at a glance. */
    char count[96];
    if (!m->search_query[0])   snprintf(count, sizeof count, "Type a query and press Enter.");
    else if (m->n_search == 0) snprintf(count, sizeof count, "No matches for \u201c%s\u201d.", m->search_query);
    else snprintf(count, sizeof count, "%zu %s for \u201c%s\u201d%s",
                  m->n_search, m->n_search == 1 ? "result" : "results", m->search_query,
                  /* gave the wire a cursor, so this stops apologising and the
                   * footer offers the next page instead. */
                  m->search_truncated ? ", more below" : "");
    /* The order, on the count line's right: newest first by default, oldest
     * first, or the best match first. */
    static const char *const SORTS[3] = { "Newest", "Oldest", "Best match" };
    float sx = body.right - 16;
    for (int k = 2; k >= 0; k--) {
        float bw = ocg_draw_text_width(SORTS[k], ocg_draw_meta()) + 16;
        ocg_rectf b = ocg_draw_rf(sx - bw, body.top - 2, sx, body.top + 18);
        int on = g_sort == (uint8_t)k, hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, on ? OCG_COL_ACCENT : hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, SORTS[k], ocg_draw_meta(), b, on ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        g_srch_sort_btn[k] = b;
        {   /* As controls (REQ-290): the three were drawn and clickable, and absent from the tree. */
            static const char *const SAID[3] = { "search.sort.newest", "search.sort.oldest", "search.sort.best" };
            char sn[40];
            snprintf(sn, sizeof sn, "%s%s", SORTS[k], on ? ", selected" : "");
            ocg_draw_control(SAID[k], sn, b);
        }
        sx = b.left - 4;
    }
    ocg_draw_text(rt, count, ocg_draw_meta(), ocg_draw_rf(body.left + 20, body.top, sx - 8, body.top + 18),
              m->search_truncated ? OCG_COL_NOTICE : OCG_COL_MUTED);
    body.top += 22;

    /* say what the query was UNDERSTOOD as, using the same parser that was
     * sent to the server. A filter that was silently ignored — or silently applied —
     * is the difference between a search you can trust and one you cannot. */
    if (m->search_query[0]) {
        oct_searchq sq;
        oct_searchq_parse(m->search_query, &sq);
        if (sq.n_filters > 0) {
            char desc[256], line[300];
            oct_searchq_describe(&sq, desc, sizeof desc);
            snprintf(line, sizeof line, "Filters: %s", desc);
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(body.left + 20, body.top, body.right - 16,
                      body.top + 18), OCG_COL_ACCENT);
            body.top += 20;
        }
    }

    if (m->n_search == 0) {
        g_srch_max = g_srch_scroll = 0;
        excluded_line(rt, m, body.left + 20, body.top + 6, body.right - 16);   /* why it may be empty */
        return;
    }

    float rowh = OCG_UIS(54);
    float visible = body.bottom - body.top;
    /* The "Load more" button is CONTENT, so its height belongs in the total: without
     * it the scroll stopped at the last row and the button sat permanently just past
     * the fold — drawn, and unreachable. */
    float total = (float)m->n_search * rowh + 12 + (m->search_truncated ? 42.0f : 0.0f) +
                  (m->n_search_excluded ? 28.0f : 0.0f);
    g_srch_max = total > visible ? total - visible : 0;
    if (g_srch_scroll > g_srch_max) g_srch_scroll = g_srch_max;
    if (g_srch_scroll < 0) g_srch_scroll = 0;

    ocg_gfx_clip_push(rt, ocg_draw_gr(body));
    float y = body.top + 6 - g_srch_scroll;
    for (size_t i = 0; i < m->n_search; i++) {
        if (y + rowh < body.top) { y += rowh; continue; }    /* above the fold */
        if (y > body.bottom) break;
        const oca_search_result *r = &m->search_results[i];
        const char *au = oca_model_user_name(m, r->author_id);
        const oca_channel *ch = oca_model_channel((oca_model *)m, r->channel_id);
        char head[160];
        /* The same relative form every other surface uses -- the transcript, the
         * DM list, activity, threads, Later. A result here and the same message
         * in the transcript were wearing two different time formats, which reads
         * as two different messages.
         *
         * The audit log keeps its absolute stamp on purpose: an audit entry is a
         * record of when something happened, and "3h" is not a record. */
        char when[24] = "";
        ocg_ui_rel_time(r->server_time, when, sizeof when);
        const char *aun = (au && au[0]) ? au : "user";
        ocg_rectf hrow = ocg_draw_rf(body.left + 20, y, body.right - 16, y + 20);
        float hx = body.left + 20;
        if (oca_model_user_is_agent(m, r->author_id)) {
            /* The name, its Agent tag, then the rest of the line after it. */
            ocg_draw_text(rt, aun, ocg_draw_meta(), hrow, OCG_COL_MUTED);
            hx += ocg_draw_text_width(aun, ocg_draw_meta()) + 6;
            hx += ocg_draw_agent_tag(rt, hx, hrow);
            snprintf(head, sizeof head, "·  %s  ·  %s", (ch && ch->name) ? ch->name : "channel", when);
        } else {
            snprintf(head, sizeof head, "%s  ·  %s  ·  %s", aun, (ch && ch->name) ? ch->name : "channel", when);
        }
        ocg_draw_text(rt, head, ocg_draw_meta(), ocg_draw_rf(hx, y, body.right - 16, y + 20), OCG_COL_MUTED);
        char said[512];   /* an action reads "<name> <text>" (REQ-058) */
        oca_model_line(m, r->author_id, NULL, r->action, r->snippet ? r->snippet : "", said, sizeof said);
        ocg_draw_text_hl(rt, said, ocg_draw_ui(),
                     ocg_draw_rf(body.left + 20, y + 20, body.right - 16, y + 46), OCG_COL_TEXT,
                     m->search_query);
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 16, y + rowh), OCG_COL_BORDER);
        if (g_n_searchrows < (int)(sizeof g_searchrows / sizeof g_searchrows[0])) {
            g_searchrows[g_n_searchrows].top = y; g_searchrows[g_n_searchrows].bot = y + rowh;
            g_searchrows[g_n_searchrows].cid = r->channel_id;
            g_searchrows[g_n_searchrows].mid = r->message_id; g_n_searchrows++;
            /* The hit, as a control (REQ-290): who, where, what; pressed, it opens there. */
            char aid[48], an[200];
            snprintf(aid, sizeof aid, "search.result.%llu", (unsigned long long)r->message_id);
            snprintf(an, sizeof an, "%s in %s: %s", aun, (ch && ch->name) ? ch->name : "a conversation", said);
            ocg_draw_control(aid, an, ocg_draw_rf(body.left + 20, y, body.right - 16, y + rowh));
        }
        y += rowh;
    }
    /* the next page. Only when the server SAID there is more — a button that
     * fetches nothing teaches the user to distrust it. It sits after the last row, so
     * paging is a continuation of reading rather than a control you hunt for. */
    g_srch_more_btn = ocg_draw_rf(0, 0, 0, 0);
    if (m->search_truncated && m->n_search > 0 && y < body.bottom) {
        float bw = 150, bh = 30;
        ocg_rectf b = ocg_draw_rf(body.left + 20, y + 6, body.left + 20 + bw, y + 6 + bh);
        int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Load more results", ocg_draw_ui(), ocg_draw_rf(b.left, b.top + 1, b.right, b.bottom),
                  OCG_COL_TEXT);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        g_srch_more_btn = b;
        ocg_draw_control("search.more", "Load more results", b);   /* as a control (REQ-290) */
        y += bh + 12;
    }
    if (y < body.bottom) y += excluded_line(rt, m, body.left + 20, y + 4, body.right - 16);
    if (g_srch_max > 0.5f) {
        float track_h = visible - 8, thumb_h = visible / total * track_h;
        if (thumb_h < 30) thumb_h = 30;
        float thumb_top = body.top + 4 + (g_srch_scroll / g_srch_max) * (track_h - thumb_h);
        ocg_draw_fill_round(rt, ocg_draw_rf(body.right - 10, thumb_top, body.right - 4, thumb_top + thumb_h), OCG_R_CONTROL, OCG_COL_FAINT);
    }
    ocg_gfx_clip_pop(rt);
}

/* This component's state, as the other components reach it. */
const ocg_searchrows *ocg_search_searchrows(void) { return g_searchrows; }
int ocg_search_n_searchrows(void) { return g_n_searchrows; }
ocg_rectf ocg_search_srch_more_btn(void) { return g_srch_more_btn; }
uint8_t ocg_search_sort(void) { return g_sort; }
void    ocg_search_sort_set(uint8_t sort) { g_sort = sort; }
const ocg_rectf *ocg_search_srch_sort_btn(void) { return g_srch_sort_btn; }
ocg_rectf ocg_search_top_box(void) { return g_top_box; }
void      ocg_search_top_box_set(ocg_rectf box) { g_top_box = box; }
uint8_t  ocg_search_top_kind(void) { return g_top_kind; }
void     ocg_search_top_kind_set(uint8_t kind) { g_top_kind = kind; }
void     ocg_search_top_scope_set(uint64_t scope) { g_top_scope = scope; }
ocg_rectf ocg_search_srch_widen(void) { return g_srch_widen; }
ocg_rectf ocg_search_srch_save(int k) { return g_srch_save[k ? 1 : 0]; }
const ocg_rectf *ocg_search_sf_r(void) { return g_sf_r; }
int  ocg_search_sf_focus(void) { return g_sf_focus; }
void ocg_search_sf_focus_set(int i) { g_sf_focus = i; }
float ocg_search_srch_scroll(void) { return g_srch_scroll; }
void  ocg_search_srch_scroll_set(float y) { g_srch_scroll = y; }
float ocg_search_srch_max(void) { return g_srch_max; }
