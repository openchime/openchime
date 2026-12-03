/* Status: the status card, recent statuses, and out of office. */

#include "ocg/status.h"
#include "ocg/bars.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/ui.h"

#define STATUS_SETTING_KEY "status.recents"

#define STATUS_RECENTS_MAX 4

typedef struct { char emoji[24]; char text[80]; uint8_t clear; } status_recents;

static status_recents g_status_recents[STATUS_RECENTS_MAX];

static int g_n_status_recents;

const char *const ocg_status_clears[5] = { "Never", "30 minutes", "1 hour", "4 hours", "Today" };

static char g_emoji[OCG_STATUS_EMOJI_CAP];           /* fwd-declared: the picker fills it */

static int   g_clear;                 /* chip index 0..4 */

static ocg_rectf g_emoji_btn;

static ocg_rectf g_erect;

static ocg_rectf g_chip_hits[5];

static ocg_status_sugg g_suggs[9];

static int   g_n_suggs;

void ocg_status_snooze_until_sentence(uint64_t until_ms, char *out, size_t cap) {
    time_t t = (time_t)(until_ms / 1000);
    struct tm tv; char when[24] = "";
    if (ocs_localtime_r(&t, &tv))
        strftime(when, sizeof when, ocg_ui_pref_time24() ? "%H:%M" : "%I:%M %p", &tv);
    snprintf(out, cap, "Paused until %s", when);
}

uint32_t ocg_status_minutes_until_local(int hh, int mm, int force_tomorrow) {
    time_t now = ocg_ui_app_time();
    struct tm tv;
    if (!ocs_localtime_r(&now, &tv)) return 0;
    return oca_minutes_until_local(tv.tm_hour, tv.tm_min, hh, mm, force_tomorrow);   /* the core's, shared */
}

/* "2026-12-03" as local midnight, in ms; 0 when it is not a date. */
static uint64_t ooo_parse_day(const char *s) {
    int y = 0, mo = 0, d = 0;
    char tail = 0;
    if (!s || sscanf(s, "%d-%d-%d%c", &y, &mo, &d, &tail) != 3) return 0;
    if (y < 2000 || y > 2200 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d; tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1 || tm.tm_mday != d) return 0;   /* 31 February is not a day */
    return (uint64_t)t * 1000u;
}

static void ooo_format_day(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000);
    struct tm lt;
    if (!ms || !ocs_localtime_r(&t, &lt)) { out[0] = '\0'; return; }
    snprintf(out, cap, "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
}

void ocg_status_ooo_dialog(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    ocg_text_field f[3] = {
        { OCG_FF_TEXT, "From",     "A day as 2026-12-01, or empty for now.", "" },
        { OCG_FF_TEXT, "Back on",  "The day you are back, as 2026-12-15. Out of office ends that morning. Both days empty clears it.", "" },
        { OCG_FF_TEXT, "Message",  "Shown to anyone who writes to you or mentions you. Optional.", "" },
    };
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id && m->users[i].ooo_end > ocg_ui_wall_ms()) {
            if (m->users[i].ooo_start > ocg_ui_wall_ms()) ooo_format_day(m->users[i].ooo_start, f[0].value, sizeof f[0].value);
            ooo_format_day(m->users[i].ooo_end, f[1].value, sizeof f[1].value);
            snprintf(f[2].value, sizeof f[2].value, "%s", m->users[i].ooo_message);
        }
    for (;;) {
        if (!ocg_modal_form_dialog(hwnd, "Out of office", f, 3)) return;
        /* Both days left empty: no absence, now or to come. */
        if (!f[0].value[0] && !f[1].value[0]) { oca_client_set_out_of_office(ocg_ui_client(), 0, 0, ""); return; }
        uint64_t start = f[0].value[0] ? ooo_parse_day(f[0].value) : ocg_ui_wall_ms();
        uint64_t end = ooo_parse_day(f[1].value);
        if (f[0].value[0] && !start) { ocg_modal_form_err_field_set(0); continue; }
        if (!end || end <= start || end <= ocg_ui_wall_ms()) { ocg_modal_form_err_field_set(1); continue; }
        if (strlen(f[2].value) > OCW_OOO_MESSAGE_MAX) { ocg_modal_form_err_field_set(2); continue; }
        oca_client_set_out_of_office(ocg_ui_client(), start, end, f[2].value);
        return;
    }
}

/* The status field's own keys: Enter commits the card, Esc closes the picker
 * first and the card second (the dropdown rule). */
static int status_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (!ocg_ui_modal_open()) return 0;
    if (key == OCG_KEY_RETURN) { ocg_ui_modal_finish(1); return 1; }
    if (key == OCG_KEY_ESCAPE) {
        if (ocg_ui_pick_open() && ocg_emoji_pick_target() == OCG_PICK_STATUS) ocg_ui_picker_close(ocg_bars_main());
        else ocg_ui_modal_finish(0);
        return 1;
    }
    return 0;
}

/* emoji,clear,text;… — text last so only it needs escaping (\\ \; \,). */
static void status_recents_load(const oca_model *m) {
    g_n_status_recents = 0;
    const char *v = m ? oca_model_setting((oca_model *)m, STATUS_SETTING_KEY) : NULL;
    if (!v) return;
    while (*v && g_n_status_recents < STATUS_RECENTS_MAX) {
        char emo[24] = "", txt[80] = ""; int clear = 0;
        size_t k = 0;
        while (*v && *v != ',' && k + 1 < sizeof emo) emo[k++] = *v++;
        emo[k] = 0;
        if (*v == ',') v++;
        clear = atoi(v);
        while (*v && *v != ',') v++;
        if (*v == ',') v++;
        k = 0;
        while (*v && *v != ';' && k + 1 < sizeof txt) {
            char c = *v++;
            if (c == '\\' && *v) c = *v++;
            txt[k++] = c;
        }
        txt[k] = 0;
        if (*v == ';') v++;
        if (!txt[0]) continue;
        snprintf(g_status_recents[g_n_status_recents].emoji,
                 sizeof g_status_recents[0].emoji, "%s", emo);
        snprintf(g_status_recents[g_n_status_recents].text,
                 sizeof g_status_recents[0].text, "%s", txt);
        g_status_recents[g_n_status_recents].clear = (uint8_t)(clear >= 0 && clear <= 4 ? clear : 0);
        g_n_status_recents++;
    }
}

static void status_recents_save(void) {
    char enc[512]; size_t o = 0;
    for (int i = 0; i < g_n_status_recents && o + 120 < sizeof enc; i++) {
        o += (size_t)snprintf(enc + o, sizeof enc - o, "%s,%d,",
                              g_status_recents[i].emoji, g_status_recents[i].clear);
        for (const char *t = g_status_recents[i].text; *t && o + 3 < sizeof enc; t++) {
            if (*t == '\\' || *t == ';' || *t == ',') enc[o++] = '\\';
            enc[o++] = *t;
        }
        enc[o++] = ';';
    }
    enc[o] = 0;
    if (ocg_ui_client()) oca_client_set_setting(ocg_ui_client(), STATUS_SETTING_KEY, enc);
}

static void status_recents_push(const char *emoji, const char *text, int clear) {
    if (!text || !text[0]) return;
    /* MRU with case-insensitive dedupe on the text. */
    int found = -1;
    for (int i = 0; i < g_n_status_recents; i++)
        if (!SDL_strcasecmp(g_status_recents[i].text, text)) { found = i; break; }
    if (found < 0) {
        if (g_n_status_recents < STATUS_RECENTS_MAX) g_n_status_recents++;
        found = g_n_status_recents - 1;
    }
    for (int i = found; i > 0; i--) g_status_recents[i] = g_status_recents[i - 1];
    snprintf(g_status_recents[0].emoji, sizeof g_status_recents[0].emoji, "%s", emoji ? emoji : "");
    snprintf(g_status_recents[0].text,  sizeof g_status_recents[0].text,  "%s", text);
    g_status_recents[0].clear = (uint8_t)clear;
    status_recents_save();
}

/* The suggestion list: five defaults (the reference's), then recents that do
 * not repeat a default. Each row carries its own default clear chip. */
static void status_suggs_build(void) {
    static const struct { const char *emoji, *text; uint8_t clear; } DEF[5] = {
        { "\xF0\x9F\x97\x93\xEF\xB8\x8F", "In a meeting",     2 },  /* 1 hour  */
        { "\xF0\x9F\x9A\x8C",                "Commuting",        1 },  /* 30 min  */
        { "\xF0\x9F\xA4\x92",                "Out sick",         4 },  /* Today   */
        { "\xF0\x9F\x8C\xB4",                "Vacationing",      0 },  /* Never   */
        { "\xF0\x9F\x8F\xA0",                "Working remotely", 4 },  /* Today   */
    };
    g_n_suggs = 0;
    for (int i = 0; i < 5; i++) {
        snprintf(g_suggs[g_n_suggs].emoji, sizeof g_suggs[0].emoji, "%s", DEF[i].emoji);
        snprintf(g_suggs[g_n_suggs].text,  sizeof g_suggs[0].text,  "%s", DEF[i].text);
        g_suggs[g_n_suggs].clear = DEF[i].clear;
        g_n_suggs++;
    }
    for (int i = 0; i < g_n_status_recents &&
                    g_n_suggs < (int)(sizeof g_suggs / sizeof g_suggs[0]); i++) {
        int dup = 0;
        for (int k = 0; k < 5; k++)
            if (!SDL_strcasecmp(g_status_recents[i].text, g_suggs[k].text)) { dup = 1; break; }
        if (dup) continue;
        snprintf(g_suggs[g_n_suggs].emoji, sizeof g_suggs[0].emoji, "%s", g_status_recents[i].emoji);
        snprintf(g_suggs[g_n_suggs].text,  sizeof g_suggs[0].text,  "%s", g_status_recents[i].text);
        g_suggs[g_n_suggs].clear = g_status_recents[i].clear;
        g_n_suggs++;
    }
}

/* Chip index -> absolute expiry, the arithmetic the old form used verbatim. */
static uint64_t status_expiry_ms(int pick) {
    static const uint64_t MINS[5] = { 0, 30, 60, 240, 0 };
    if (pick >= 1 && pick <= 3) return (uint64_t)ocg_ui_app_time() * 1000ull + MINS[pick] * 60000ull;
    if (pick == 4) {
        time_t now = ocg_ui_app_time(); struct tm tv;
        if (ocs_localtime_r(&now, &tv)) {
            tv.tm_hour = 23; tv.tm_min = 59; tv.tm_sec = 59;
            return (uint64_t)mktime(&tv) * 1000ull;
        }
    }
    return 0;
}

void ocg_status_commit(void) {
    char txt[128] = "";
    if (ocg_field_status_edit()) snprintf(txt, sizeof txt, "%s", ocg_field_status_edit()->buf);
    if (ocg_ui_client())
        oca_client_set_status(ocg_ui_client(), g_emoji, txt, status_expiry_ms(g_clear));
    if (txt[0]) status_recents_push(g_emoji, txt, g_clear);
}

void ocg_status_open(ocg_window *hwnd) {
    const oca_model *sm = ocg_ui_model();
    g_emoji[0] = 0;
    g_clear = 0;
    char cur[80] = "";
    if (sm) for (size_t i = 0; i < sm->n_users; i++)
        if (sm->users[i].user_id == sm->user_id) {
            snprintf(g_emoji, sizeof g_emoji, "%s", sm->users[i].status_emoji);
            snprintf(cur, sizeof cur, "%s", sm->users[i].status_text);
            /* Bucket the live expiry back onto a chip — the old form always
             * reopened on "Never" whatever was actually set. */
            if (sm->users[i].status_expires) {
                uint64_t now = (uint64_t)ocg_ui_app_time() * 1000ull;
                uint64_t rem = sm->users[i].status_expires > now
                             ? sm->users[i].status_expires - now : 0;
                g_clear = rem <= 45ull * 60000ull ? 1
                               : rem <= 120ull * 60000ull ? 2
                               : rem <= 360ull * 60000ull ? 3 : 4;
            }
            break;
        }
    status_recents_load(sm);
    status_suggs_build();
    if (!ocg_field_status_edit()) {
        static ocg_field fld;
        ocg_field_init(&fld, "What are you up to?", 0, 0);
        fld.key = status_key;
        ocg_field_status_edit_set(&fld);
    }
    ocg_field_set(ocg_field_status_edit(), cur);
    ocg_ui_modal_enter(hwnd, ocg_ui_status_open_ref());   /* paints once; rects exist after */
    ocg_field_show(ocg_field_status_edit(), 1); ocg_field_focus_set(ocg_field_status_edit());
}

void ocg_status_draw_status_body(ocg_gfx *rt, ocg_rectf body) {
    float y = body.top + 4;
    /* Emoji button + the text box beside it. */
    g_emoji_btn = ocg_draw_rf(body.left, y, body.left + 34, y + 34);
    int eb_hover = ocg_draw_in_rect(g_emoji_btn, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y());
    ocg_draw_fill_round(rt, g_emoji_btn, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_emoji_btn, OCG_R_CONTROL,
                 (ocg_ui_pick_open() && ocg_emoji_pick_target() == OCG_PICK_STATUS) ? OCG_COL_ACCENT
                 : eb_hover ? OCG_COL_ACCENT : OCG_COL_BORDER,
                 eb_hover ? 1.5f : 1.0f);
    if (g_emoji[0])
        ocg_draw_emoji_glyph(rt, g_emoji,
                         ocg_draw_rf(g_emoji_btn.left + 4, g_emoji_btn.top + 4,
                            g_emoji_btn.right - 4, g_emoji_btn.bottom - 4));
    else
        ocg_draw_lucide(rt, OCP_ICON_SMILE,
                    ocg_draw_rf(g_emoji_btn.left + 8, g_emoji_btn.top + 8,
                       g_emoji_btn.right - 8, g_emoji_btn.bottom - 8),
                    OCG_COL_MUTED);
    g_erect = ocg_draw_rf(body.left + 42, y + 2, body.right, y + 32);
    ocg_draw_fill_round(rt, g_erect, OCG_R_CONTROL, OCG_COL_INPUT);
    {
        int focused = (ocg_field_status_edit() && ocg_field_focus() == ocg_field_status_edit());
        ocg_draw_stroke_round(rt, g_erect, OCG_R_CONTROL,
                     focused ? OCG_COL_ACCENT : OCG_COL_BORDER, focused ? 1.5f : 1.0f);
        if (ocg_field_status_edit())
            ocg_field_draw(rt, ocg_field_status_edit(), ocg_draw_rf(g_erect.left + 9, g_erect.top,
                                             g_erect.right - 9, g_erect.bottom), OCG_COL_TEXT);
    }
    y += OCG_UIS(46.0f);

    ocg_draw_text(rt, "Suggestions", ocg_draw_ui_b(), ocg_draw_rf(body.left, y, body.right, y + 20), OCG_COL_TEXT);
    y += OCG_UIS(24.0f);
    for (int i = 0; i < g_n_suggs; i++) {
        ocg_rectf row = ocg_draw_rf(body.left, y, body.right, y + OCG_UIS(32.0f));
        g_suggs[i].r = row;
        if (ocg_draw_in_rect(row, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y()))
            ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_emoji_glyph(rt, g_suggs[i].emoji,
                         ocg_draw_rf(row.left + 6, row.top + 4, row.left + 30, row.top + 28));
        ocg_draw_text(rt, g_suggs[i].text, ocg_draw_ui(),
                  ocg_draw_rf(row.left + 38, row.top, row.right - 100, row.bottom), OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, ocg_status_clears[g_suggs[i].clear], ocg_draw_meta(),
                  ocg_draw_baseline_align(ocg_draw_rf(row.left + 38, row.top, row.right - 100, row.bottom),
                                 ocg_draw_ui(), ocg_draw_meta(), row.right - 96, row.right - 8),
                  OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        y += OCG_UIS(32.0f);
    }
    y += OCG_UIS(10.0f);

    ocg_draw_text(rt, "Clear after", ocg_draw_ui_b(), ocg_draw_rf(body.left, y, body.right, y + 20), OCG_COL_TEXT);
    {
        float bx = body.left, cy = y + OCG_UIS(24.0f);
        for (int k = 0; k < 5; k++) {
            float bw = ocg_draw_text_width(ocg_status_clears[k], ocg_draw_meta()) + 24;
            if (bx > body.left && bx + bw > body.right) { bx = body.left; cy += OCG_UIS(34.0f); }
            ocg_rectf b = ocg_draw_rf(bx, cy, bx + bw, cy + 28);
            int on = (k == g_clear);
            ocg_draw_chip_r(rt, b, ocg_status_clears[k], on);
            g_chip_hits[k] = b;
            bx = b.right + 8;
        }
    }
}

float ocg_status_want_h(void) {
    float rows = OCG_UIS(4.0f) + OCG_UIS(46.0f) + OCG_UIS(24.0f)
               + (float)g_n_suggs * OCG_UIS(32.0f)
               + OCG_UIS(10.0f) + OCG_UIS(24.0f) + OCG_UIS(34.0f) + OCG_UIS(8.0f);
    return (OCG_MODAL_TITLE_H + rows + OCG_MODAL_FOOT_H + OCG_UIS(16.0f)) / ocg_ui_text_scale();
}

/* This component's state, as the other components reach it. */
char *ocg_status_emoji(void) { return g_emoji; }
void  ocg_status_clear_set(int clear) { g_clear = clear; }
ocg_rectf ocg_status_emoji_btn(void) { return g_emoji_btn; }
ocg_rectf ocg_status_erect(void) { return g_erect; }
const ocg_rectf *ocg_status_chip_hits(void) { return g_chip_hits; }
ocg_status_sugg *ocg_status_suggs(void) { return g_suggs; }
int   ocg_status_n_status_suggs(void) { return g_n_suggs; }
