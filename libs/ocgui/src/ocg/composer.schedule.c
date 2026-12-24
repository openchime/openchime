/* The composer: send later and inserting a time (REQ-224). */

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

#define SCH_ROW_H   OCG_UIS(28.0f)

#define SCH_LIST_W  OCG_UIS(112.0f)

static void sched_custom_open(ocg_window *hwnd);

/* Content-measured card height for the status body, in unscaled DIPs. */
/* ---- send later, at a date and time you pick (REQ-224) -----------------------
 *
 * The send-later menu's presets are durations from now and one fixed morning; a
 * message meant for Friday afternoon could not be scheduled at all. This is the
 * fourth choice: a month calendar and the day's half-hour slots, both INSIDE the
 * card. A floating time dropdown was the obvious reuse and the wrong one here —
 * the frame reads a click outside the card as cancel, and this card is small
 * enough that a dropdown would hang off it.
 *
 * Nothing in the past is offered: past days and slots are drawn faint and take no
 * click, and Schedule re-checks at the moment it is pressed, because a slot that
 * was a minute away when the card opened may not be when the button is. */
static int   g_sch_vy;            /* the month on view: year, 0-11 */

/* ---- send later, at a date and time you pick (REQ-224) -----------------------
 *
 * The send-later menu's presets are durations from now and one fixed morning; a
 * message meant for Friday afternoon could not be scheduled at all. This is the
 * fourth choice: a month calendar and the day's half-hour slots, both INSIDE the
 * card. A floating time dropdown was the obvious reuse and the wrong one here —
 * the frame reads a click outside the card as cancel, and this card is small
 * enough that a dropdown would hang off it.
 *
 * Nothing in the past is offered: past days and slots are drawn faint and take no
 * click, and Schedule re-checks at the moment it is pressed, because a slot that
 * was a minute away when the card opened may not be when the button is. */
static int   g_sch_vm;

static int   g_sch_min;                     /* the chosen minute of that day, in 30s */

static int   g_sch_err;                     /* Schedule was refused: the time had passed */

static float g_sch_tscroll;                 /* the slot list's scroll, in DIPs */

static ocg_rectf g_sch_prev;

static ocg_rectf g_sch_next;

static ocg_rectf g_sch_tlist;

static ocg_calday g_sch_days[42];

static int   g_n_sch_days;

static ocg_sch_times g_sch_times[48];

static int   g_n_sch_times;

/* ---- named drafts (REQ-223) --------------------------------------------------
 *
 * Up to ten a conversation, beside the composer's own draft: text set aside
 * under a name, from the send button's menu, and loaded back into the box from
 * the same menu. Loading one takes it out of the list, since its text is now
 * the composer's; what was in the box is not lost but set aside as "Earlier".
 * The menu lists them as they stood when it opened, by id, so a draft that
 * changed meanwhile on another device is loaded as it is now, or not at all. */
#define ND_CMD_SAVE 310
#define ND_CMD_LOAD 320           /* ..ND_CMD_LOAD + OCW_MAX_NAMED_DRAFTS - 1 */
static uint64_t g_nd_ids[OCW_MAX_NAMED_DRAFTS];
static int      g_nd_n;

int ocg_composer_named_here(void) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_sel() || ocg_ui_view() != OCG_VIEW_HOME || m->thread_open || ocg_ui_conv_is_e2e()) return 0;
    if (ocg_composer_edit_msg()) return 0;
    return (int)oca_model_named_drafts(m, ocg_ui_sel(), NULL, 0);
}

/* The conversation's own composer, where named drafts live: not a thread, not
 * New message, not an encrypted DM (the server would hold the text). */
static int named_ok(void) {
    const oca_model *m = ocg_ui_model();
    return m && ocg_ui_sel() && ocg_ui_view() == OCG_VIEW_HOME && !m->thread_open &&
           !ocg_ui_conv_is_e2e() && !ocg_composer_edit_msg();
}

static void named_save(ocg_window *hwnd) {
    if (!named_ok() || ocg_composer_ed_len() <= 0) return;
    uint64_t cid = ocg_ui_sel();
    if (ocg_composer_named_here() >= (int)OCW_MAX_NAMED_DRAFTS) {
        ocg_composer_hint("This conversation already keeps ten named drafts. Load or delete one first.", 1);
        return;
    }
    ocg_text_field f[1] = { { OCG_FF_TEXT, "Name", "So you can find it again in this conversation's send menu.", "" } };
    if (!ocg_modal_form_dialog(hwnd, "Save as a named draft", f, 1)) return;
    if (cid != ocg_ui_sel() || ocg_composer_ed_len() <= 0) return;   /* the box moved on while asked */
    char *b = ocg_composer_ed_md_all();
    if (!b) return;
    char name[OCW_DRAFT_NAME_MAX + 1];
    snprintf(name, sizeof name, "%s", f[0].value[0] ? f[0].value : "Draft");
    oca_client_set_named_draft(ocg_ui_client(), cid, 0, name, b);
    free(b);
    ocg_composer_ed_clear();
    ocg_composer_draft_dirty_set(1);
    ocg_composer_draft_flush(cid);                 /* the box is empty: its own draft goes */
    ocg_feedback_confirm("Saved as a named draft. Load it again from the send button\u2019s menu.");
    ocg_composer_ed_changed(hwnd);
}

static void named_load(ocg_window *hwnd, int k) {
    if (!named_ok() || k < 0 || k >= g_nd_n) return;
    const oca_model *m = ocg_ui_model();
    uint64_t cid = ocg_ui_sel();
    const oca_draft_view *list[OCW_MAX_NAMED_DRAFTS];
    size_t n = oca_model_named_drafts(m, cid, list, OCW_MAX_NAMED_DRAFTS);
    const oca_draft_view *d = NULL;
    for (size_t i = 0; i < n && i < OCW_MAX_NAMED_DRAFTS; i++) if (list[i]->id == g_nd_ids[k]) d = list[i];
    if (!d) { ocg_composer_hint("That named draft is gone: it was loaded or deleted elsewhere.", 1); return; }
    char *body = strdup(d->body ? d->body : ""), *name = strdup(d->name ? d->name : "");
    uint64_t id = d->id;
    if (!body || !name) { free(body); free(name); return; }
    /* What is in the box is set aside, not lost; loading this one frees its slot. */
    if (ocg_composer_ed_len() > 0) {
        char *had = ocg_composer_ed_md_all();
        if (had) { oca_client_set_named_draft(ocg_ui_client(), cid, 0, "Earlier", had); free(had); }
    }
    oca_client_set_named_draft(ocg_ui_client(), cid, id, name, "");   /* now the composer's */
    ocg_composer_ed_set_md(body);
    ocg_composer_draft_dirty_set(1);
    ocg_composer_draft_flush(cid);                 /* and saved as the composer's draft */
    free(body); free(name);
    ocg_composer_ed_changed(hwnd);
}

void ocg_composer_sched_menu_open(float x, float y) {
    /* Presets are DURATIONS from now, plus a fixed morning — the two ways people
     * actually name a send time. "Tomorrow morning" is 09:00 local because a
     * scheduled message is about the recipient's day. */
    ocg_menu_n_mi_set(0);
    if (ocg_composer_ed_len() > 0) {
        OCG_MI_SECTION("SEND LATER");
        OCG_MI_ITEM(300, "In 30 minutes");
        OCG_MI_ITEM(301, "In 1 hour");
        OCG_MI_ITEM(302, "Tomorrow, 9:00");
        OCG_MI_ITEM(303, "Custom date and time");
    }
    g_nd_n = 0;
    if (named_ok()) {
        const oca_draft_view *list[OCW_MAX_NAMED_DRAFTS];
        size_t n = oca_model_named_drafts(ocg_ui_model(), ocg_ui_sel(), list, OCW_MAX_NAMED_DRAFTS);
        if (n > OCW_MAX_NAMED_DRAFTS) n = OCW_MAX_NAMED_DRAFTS;
        if (n || ocg_composer_ed_len() > 0) OCG_MI_SECTION("DRAFTS HERE");
        if (ocg_composer_ed_len() > 0 && n < OCW_MAX_NAMED_DRAFTS) OCG_MI_ITEM(ND_CMD_SAVE, "Save as a named draft\u2026");
        for (size_t i = 0; i < n; i++) {
            g_nd_ids[g_nd_n] = list[i]->id;
            OCG_MI_ITEM(ND_CMD_LOAD + g_nd_n, list[i]->name);
            g_nd_n++;
        }
    }
    /* Wider with its drafts (REQ-223), for "Save as a named draft…" and the
     * names, grown leftward: the button is at the window's right edge. */
    float mw = named_ok() ? 260.0f : 200.0f;
    ocg_ui_menu_set(OCG_MENU_SCHED); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(mw);
    ocg_menu_x_set(x - 40 - (mw - 200.0f));
    /* MEASURED, and grown upward from a fixed bottom edge. This was a literal
     * `y - 120`, which fit three presets; the fourth row pushed the panel past the
     * window's bottom edge and cut "Custom date and time" in half. */
    float total = 12.0f;
    for (int i = 0; i < ocg_menu_n_mi(); i++) total += ocg_menu_item_h(ocg_menu_mi()[i].kind);
    ocg_menu_y_set(y + 24.0f - total);
    if (ocg_menu_y() < 8) ocg_menu_y_set(8);
}

void ocg_composer_sched_menu_run(ocg_window *hwnd, int cmd) {
    if (!ocg_ui_client() || !ocg_ui_sel()) return;
    if (cmd == ND_CMD_SAVE) { named_save(hwnd); return; }
    if (cmd >= ND_CMD_LOAD && cmd < ND_CMD_LOAD + (int)OCW_MAX_NAMED_DRAFTS) { named_load(hwnd, cmd - ND_CMD_LOAD); return; }
    if (ocg_composer_ed_len() <= 0) return;
    if (cmd == 303) { sched_custom_open(hwnd); return; }
    uint64_t now = (uint64_t)ocg_ui_app_time() * 1000ULL, at = now;
    if (cmd == 300) at = now + 30ULL * 60 * 1000;
    else if (cmd == 301) at = now + 60ULL * 60 * 1000;
    else if (cmd == 302) {
        time_t t = (time_t)(now / 1000); struct tm tv;
        if (ocs_localtime_r(&t, &tv)) {
            tv.tm_mday += 1; tv.tm_hour = 9; tv.tm_min = 0; tv.tm_sec = 0;
            time_t when = mktime(&tv);
            if (when > 0) at = (uint64_t)when * 1000ULL;
        }
    } else return;
    ocg_composer_sched_at(hwnd, at);
}

void ocg_composer_sched_at(ocg_window *hwnd, uint64_t at) {
    if (!ocg_ui_client() || ocg_composer_ed_len() <= 0) return;
    /* From the New message pane the destination is the pane's, not sel -- and
     * it is the same journey as a send, with a time on it: the conversation is
     * resolved, created if it does not exist, and the message goes when it does.
     * Send later used to refuse anyone you had not already written to. */
    if (ocg_ui_view() == OCG_VIEW_NEWMSG) { ocg_composer_newmsg_send_at(hwnd, at); return; }
    if (!ocg_ui_sel()) return;
    char *b = ocg_composer_ed_md_all();                         /* each table its Markdown (MARKDOWN.md §6) */
    if (!b) return;
    if (strlen(b) > OCW_MAX_BODY_SIZE) {
        free(b);
        ocg_composer_hint("This message is too long to send. Make a table smaller, or split it in two.", 1);
        return;
    }
    if (ocg_composer_ed_refuse_open_spoiler(b)) { free(b); return; }
    /* Into the thread when the composer is replying in one, exactly as a send
     * would be (ocg_composer_send): the root rides the schedule, and the daemon posts
     * it as a reply when it fires. */
    const oca_model *tm = ocg_ui_model();
    int reply = tm && tm->thread_open;
    uint64_t cid  = reply ? tm->thread_channel : ocg_ui_sel();
    uint64_t root = reply ? tm->thread_parent  : 0;
    /* Checked as a send is (ocg_composer_bc_gate, REQ-221): the daemon judges it when it
     * posts, and the channel's size then is the one to warn about now. */
    if (!ocg_composer_bc_gate(OCG_BCS_LATER, cid, at, b)) { free(b); return; }
    oca_client_schedule(ocg_ui_client(), cid, root, at, b);
    free(b);
    ocg_composer_ed_clear();
    /* The draft it came from goes with it, as it would on a send. */
    ocg_composer_draft_flush(ocg_ui_sel());
    char when[96], msg[160];
    ocg_composer_sch_describe(at, when, sizeof when);
    snprintf(msg, sizeof msg, "%s for %s. See Drafts, scheduled & sent.",
             reply ? "Reply scheduled" : "Scheduled", when);
    ocg_feedback_confirm(msg);
    ocg_composer_ed_changed(hwnd);
}

void ocg_composer_sch_describe(uint64_t at, char *out, size_t cap) {
    time_t t = (time_t)(at / 1000); struct tm tv;
    if (!ocs_localtime_r(&t, &tv)) { snprintf(out, cap, "%s", ""); return; }
    char tl[16]; ocg_ui_sched_time_label((uint16_t)(tv.tm_hour * 60 + tv.tm_min), tl, sizeof tl);
    snprintf(out, cap, "%s, %s %d at %s", ocg_composer_sch_wdays[tv.tm_wday], ocg_composer_sch_months[tv.tm_mon],
             tv.tm_mday, tl);
}

/* Open on a sensible slot: the first half-hour at least thirty minutes away,
 * which rolls to tomorrow's midnight slot late at night. */
static void sched_custom_open(ocg_window *hwnd) {
    time_t t = ocg_ui_app_time() + 30 * 60; struct tm tv;
    if (!ocs_localtime_r(&t, &tv)) return;
    int min = ((tv.tm_hour * 60 + tv.tm_min + 29) / 30) * 30;
    if (min >= 1440) {
        t += 24 * 60 * 60;
        if (!ocs_localtime_r(&t, &tv)) return;
        min = 0;
    }
    ocg_ui_sch_y_set(tv.tm_year + 1900); ocg_ui_sch_m_set(tv.tm_mon); ocg_ui_sch_d_set(tv.tm_mday);
    g_sch_min = min; g_sch_err = 0;
    g_sch_vy = ocg_ui_sch_y(); g_sch_vm = ocg_ui_sch_m();
    g_sch_tscroll = (float)(min / 30) * SCH_ROW_H - 3 * SCH_ROW_H;
    if (g_sch_tscroll < 0) g_sch_tscroll = 0;
    ocg_ui_sch_insert_set(0);
    ocg_ui_modal_enter(hwnd, ocg_ui_sch_open_ref());
}

void ocg_composer_time_insert_open(ocg_window *hwnd) {
    time_t t = ocg_ui_app_time(); struct tm tv;
    if (!ocs_localtime_r(&t, &tv)) return;
    int min = ((tv.tm_hour * 60 + tv.tm_min + 29) / 30) * 30;
    if (min >= 1440) min = 1410;
    ocg_ui_sch_y_set(tv.tm_year + 1900); ocg_ui_sch_m_set(tv.tm_mon); ocg_ui_sch_d_set(tv.tm_mday);
    g_sch_min = min; g_sch_err = 0;
    g_sch_vy = ocg_ui_sch_y(); g_sch_vm = ocg_ui_sch_m();
    g_sch_tscroll = (float)(min / 30) * SCH_ROW_H - 3 * SCH_ROW_H;
    if (g_sch_tscroll < 0) g_sch_tscroll = 0;
    ocg_ui_sch_insert_set(1);
    ocg_ui_modal_enter(hwnd, ocg_ui_sch_open_ref());
}

void ocg_composer_time_insert_commit(ocg_window *hwnd, uint64_t at) {
    char tok[48];
    ocg_wch w[48];
    if (!oct_rt_time_token((int64_t)at, tok, sizeof tok)) return;
    ocg_ui_to_w(tok, w, 48);
    ocg_composer_ed_focus(hwnd);
    ocg_composer_ed_insert(w);
    ocg_composer_ed_changed(hwnd);
}

float ocg_composer_sched_custom_body_h(void) {
    return OCG_UIS(30.0f) + OCG_UIS(22.0f) + 6 * OCG_SCH_CELL_H + OCG_UIS(14.0f) + OCG_UIS(44.0f);
}

/* A day of the send-later card: open while its last slot is still ahead;
 * chosen when it is the day picked. */
static int sch_look(int y, int m, int d, int *on, void *ctx) {
    (void)ctx;
    *on = ocg_ui_sch_future(ocg_ui_sch_ms(y, m, d, 23 * 60 + 30));
    return y == ocg_ui_sch_y() && m == ocg_ui_sch_m() && d == ocg_ui_sch_d() ? 2 : 0;
}

void ocg_composer_draw_sched_custom(ocg_gfx *rt, ocg_rectf body) {
    g_n_sch_days = 0; g_n_sch_times = 0;
    time_t nowt = ocg_ui_app_time(); struct tm nv; int ty = 0, tm_ = 0;
    if (ocs_localtime_r(&nowt, &nv)) { ty = nv.tm_year + 1900; tm_ = nv.tm_mon; }

    /* The calendar: month title with previous/next, weekday initials, six rows. */
    float cx = body.left, y = body.top + OCG_UIS(2.0f);
    float cw = 7 * OCG_SCH_CELL_W;
    char title[40]; snprintf(title, sizeof title, "%s %d", ocg_composer_sch_months[g_sch_vm], g_sch_vy);
    ocg_draw_text(rt, title, ocg_draw_ui_b(), ocg_draw_rf(cx + OCG_UIS(4.0f), y, cx + cw - OCG_UIS(60.0f), y + OCG_UIS(26.0f)), OCG_COL_TEXT);
    /* No earlier than this month: every day before it has passed. */
    int can_prev = g_sch_vy > ty || (g_sch_vy == ty && g_sch_vm > tm_);
    g_sch_prev = can_prev ? ocg_draw_rf(cx + cw - OCG_UIS(56.0f), y, cx + cw - OCG_UIS(30.0f), y + OCG_UIS(26.0f)) : ocg_draw_rf(0, 0, 0, 0);
    g_sch_next = ocg_draw_rf(cx + cw - OCG_UIS(26.0f), y, cx + cw, y + OCG_UIS(26.0f));
    for (int k = 0; k < 2; k++) {
        ocg_rectf b = k ? g_sch_next : ocg_draw_rf(cx + cw - OCG_UIS(56.0f), y, cx + cw - OCG_UIS(30.0f), y + OCG_UIS(26.0f));
        int live = k ? 1 : can_prev;
        if (live && ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
        int oa = ocg_draw_ui_b()->align;
        ocg_draw_ui_b()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, k ? "\xE2\x80\xBA" : "\xE2\x80\xB9", ocg_draw_ui_b(), b, live ? OCG_COL_TEXT : OCG_COL_FAINT);
        ocg_draw_ui_b()->align = oa;
    }
    y += OCG_UIS(30.0f);
    static const char *const INI[7] = { "S", "M", "T", "W", "T", "F", "S" };
    ocg_modal_cal_month_draw(rt, cx, y, g_sch_vy, g_sch_vm, INI, sch_look, NULL, g_sch_days, &g_n_sch_days);

    /* The slots of the chosen day, scrolling inside their own box. */
    /* Inset from the body's right edge: the body is clipped to itself, and a
     * border drawn ON that edge loses its right side. */
    float rx = body.right - OCG_UIS(2.0f);
    float lx = rx - SCH_LIST_W, ly = body.top + OCG_UIS(2.0f);
    ocg_draw_text(rt, "Time", ocg_draw_ui_b(), ocg_draw_rf(lx, ly, rx, ly + OCG_UIS(26.0f)), OCG_COL_TEXT);
    ocg_rectf list = ocg_draw_rf(lx, ly + OCG_UIS(30.0f), rx, body.top + OCG_UIS(30.0f) + OCG_UIS(22.0f) + 6 * OCG_SCH_CELL_H);
    g_sch_tlist = list;
    ocg_draw_stroke_round(rt, list, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    float full = 48 * SCH_ROW_H, view = (list.bottom - list.top) - OCG_UIS(8.0f);
    if (g_sch_tscroll > full - view) g_sch_tscroll = full - view;
    if (g_sch_tscroll < 0) g_sch_tscroll = 0;
    ocg_rectf inner = ocg_draw_rf(list.left + 1, list.top + OCG_UIS(4.0f), list.right - 1, list.bottom - OCG_UIS(4.0f));
    ocg_gfx_clip_push(rt, ocg_draw_gr(inner));
    for (int k = 0; k < 48; k++) {
        float ry = inner.top + k * SCH_ROW_H - g_sch_tscroll;
        if (ry + SCH_ROW_H < inner.top || ry > inner.bottom) continue;
        ocg_rectf r = ocg_draw_rf(inner.left + OCG_UIS(3.0f), ry, inner.right - OCG_UIS(3.0f), ry + SCH_ROW_H);
        int on = ocg_ui_sch_future(ocg_ui_sch_ms(ocg_ui_sch_y(), ocg_ui_sch_m(), ocg_ui_sch_d(), k * 30));
        int sel = g_sch_min == k * 30;
        if (sel)     ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_ACCENT);
        else if (on && ocg_draw_in_rect(r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
        char tl[16]; ocg_ui_sched_time_label((uint16_t)(k * 30), tl, sizeof tl);
        ocg_draw_text(rt, tl, ocg_draw_meta(), ocg_draw_rf(r.left + OCG_UIS(10.0f), r.top, r.right, r.bottom),
                  sel ? OCG_COL_ON_ACCENT : on ? OCG_COL_TEXT : OCG_COL_FAINT);
        /* Recorded clipped to the box, so a half-visible row cannot be clicked
         * outside it. */
        ocg_rectf hit = ocg_draw_rf(r.left, r.top > inner.top ? r.top : inner.top,
                       r.right, r.bottom < inner.bottom ? r.bottom : inner.bottom);
        if (g_n_sch_times < 48 && hit.bottom > hit.top) {
            g_sch_times[g_n_sch_times].r = hit; g_sch_times[g_n_sch_times].min = k * 30;
            g_sch_times[g_n_sch_times].on = on;
            g_n_sch_times++;
        }
    }
    ocg_gfx_clip_pop(rt);

    /* What will happen, in words — or why it will not. */
    float sy = list.bottom + OCG_UIS(14.0f);
    uint64_t at = ocg_ui_sch_ms(ocg_ui_sch_y(), ocg_ui_sch_m(), ocg_ui_sch_d(), g_sch_min);
    char line[128];
    if (!ocg_ui_sch_future(at)) {
        snprintf(line, sizeof line, "That time has already passed. Pick a later one.");
        ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(body.left, sy, body.right, sy + OCG_UIS(24.0f)), OCG_COL_DANGER);
    } else {
        char when[96]; ocg_composer_sch_describe(at, when, sizeof when);
        snprintf(line, sizeof line, ocg_ui_sch_insert() ? "Each reader sees %s in their own time" : "Sends %s", when);
        ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(body.left, sy, body.right, sy + OCG_UIS(24.0f)),
                  g_sch_err ? OCG_COL_DANGER : OCG_COL_TEXT);
    }
}

int ocg_composer_sched_custom_click(ocg_window *hwnd, int x, int y) {
    (void)hwnd;
    if (ocg_draw_in_rect(g_sch_prev, x, y)) {
        if (--g_sch_vm < 0) { g_sch_vm = 11; g_sch_vy--; }
        ocg_ui_invalidate(); return 1;
    }
    if (ocg_draw_in_rect(g_sch_next, x, y)) {
        if (++g_sch_vm > 11) { g_sch_vm = 0; g_sch_vy++; }
        ocg_ui_invalidate(); return 1;
    }
    for (int i = 0; i < g_n_sch_days; i++)
        if (g_sch_days[i].on && ocg_draw_in_rect(g_sch_days[i].r, x, y)) {
            ocg_ui_sch_y_set(g_sch_days[i].y); ocg_ui_sch_m_set(g_sch_days[i].m); ocg_ui_sch_d_set(g_sch_days[i].d);
            /* Keep the time if it is still ahead on the new day; otherwise move to
             * the first slot that is, rather than leave a choice that cannot be
             * scheduled selected. */
            if (!ocg_ui_sch_future(ocg_ui_sch_ms(ocg_ui_sch_y(), ocg_ui_sch_m(), ocg_ui_sch_d(), g_sch_min))) {
                int f = ocg_ui_sch_first_future_slot();
                if (f >= 0) { g_sch_min = f; g_sch_tscroll = (float)(f / 30) * SCH_ROW_H - 3 * SCH_ROW_H; }
            }
            g_sch_err = 0;
            ocg_ui_invalidate(); return 1;
        }
    for (int i = 0; i < g_n_sch_times; i++)
        if (g_sch_times[i].on && ocg_draw_in_rect(g_sch_times[i].r, x, y)) {
            g_sch_min = g_sch_times[i].min; g_sch_err = 0;
            ocg_ui_invalidate(); return 1;
        }
    return ocg_draw_in_rect(ocg_modal_card(), x, y);
}

/* This component's state, as the other components reach it. */
int ocg_composer_sch_min(void) { return g_sch_min; }
void ocg_composer_sch_err_set(int v) { g_sch_err = v; }
float ocg_composer_sch_tscroll(void) { return g_sch_tscroll; }
void ocg_composer_sch_tscroll_set(float v) { g_sch_tscroll = v; }
ocg_rectf ocg_composer_sch_prev(void) { return g_sch_prev; }
ocg_rectf ocg_composer_sch_next(void) { return g_sch_next; }
ocg_rectf ocg_composer_sch_tlist(void) { return g_sch_tlist; }
ocg_calday *ocg_composer_sch_days(void) { return g_sch_days; }
int ocg_composer_n_sch_days(void) { return g_n_sch_days; }
ocg_sch_times *ocg_composer_sch_times(void) { return g_sch_times; }
int ocg_composer_n_sch_times(void) { return g_n_sch_times; }
