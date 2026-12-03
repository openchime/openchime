/* The composer: the poll composer (REQ-225, ARCH-119). */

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

/* ---- the poll composer (REQ-225, ARCH-119) ------------------------------------
 *
 * One card makes a poll and changes one: the question, a ocg_field for each option
 * with rows added and taken away one at a time, the two ways a poll can work,
 * and a deadline -- a day on the calendar and a time typed to the minute, both
 * in the user's own local time. It replaced a form whose options were one box,
 * a line each: that could not say which option was wrong, could not reopen a
 * poll to change it, and closed one only an hour, a day or a week from now.
 *
 * Once anyone has voted the daemon refuses a change to the options or to how
 * the poll works (OCW_ERR_POLL_HAS_VOTES), so the card shows them then and takes
 * no change to them; the question and the deadline still move. A deadline moved
 * into the past is refused here, as the daemon would refuse a new poll's -- the
 * one way to close a poll early is "Close poll now", which says so. */
enum { PCE_NONE = 0, PCE_Q, PCE_OPTS, PCE_TIME };

#define PC_LABEL_H  OCG_UIS(24.0f)

#define PC_FIELD_H  OCG_UIS(34.0f)

#define PC_ROW_GAP  OCG_UIS(8.0f)

#define PC_ERR_H    OCG_UIS(22.0f)

#define PC_SECT_GAP OCG_UIS(18.0f)

#define PC_CHECK_H  OCG_UIS(30.0f)

#define PC_ADD_H    OCG_UIS(30.0f)

#define PC_RM_W     OCG_UIS(34.0f)

#define PC_COL_GAP  OCG_UIS(36.0f)

#define PC_RIGHT_W  (7 * OCG_SCH_CELL_W)

#define PC_TIME_W   OCG_UIS(124.0f)

#define PC_WHEN_H   OCG_UIS(40.0f)

static int *g_modal_stack[OCG_COMPOSER_MODAL_STACK_MAX];

static int  g_n_modal_stack;

static int      g_pc_mode;                  /* 0 a new poll, 1 changing one */

static uint64_t g_pc_cid;         /* the conversation; the poll changed */

static uint64_t g_pc_mid;

static int      g_pc_n;                     /* option rows, 2..OCW_POLL_MAX_OPTIONS */

static int      g_pc_multi;

static int      g_pc_anon;

static int      g_pc_locked;                /* somebody has voted: options and flags stand */

static int      g_pc_dl;                    /* 1 "Closes at", 0 "No deadline" */

static int      g_pc_dl_moved;              /* the deadline was touched since the card opened */

static int      g_pc_y;     /* the deadline's day; month 0-11 */

static int      g_pc_m;

static int      g_pc_d;

static int      g_pc_min;                   /* its minute of that day; -1 the time does not read */

static int      g_pc_vy;           /* the month on view */

static int      g_pc_vm;

static uint64_t g_pc_was_close;             /* the poll's deadline when the card opened */

static char     g_pc_was_q[OCG_FIELD_BUF];      /* and its question, trimmed */

static int      g_pc_err_at;                /* PCE_*: the ocg_field the refusal is said at */

static uint16_t g_pc_err_rows;              /* PCE_OPTS: the rows it is about */

static const char *g_pc_err;

static int      g_pc_err_info;              /* it is a note, not a refusal (ocg_composer_pc_say) */

static char     g_pc_note[96];              /* the note's words */

static int      g_pc_quiet;                 /* the card is filling its own fields */

static ocg_rectf    g_pc_qrect;

static ocg_rectf    g_pc_orect[OCW_POLL_MAX_OPTIONS];

static ocg_rectf    g_pc_rm[OCW_POLL_MAX_OPTIONS];

static ocg_rectf    g_pc_add;

static ocg_rectf    g_pc_chk[2];

static ocg_rectf    g_pc_chip[2];

static ocg_rectf    g_pc_trect;

static ocg_rectf    g_pc_prev;

static ocg_rectf    g_pc_next;

static ocg_calday   g_pc_days[42];

static int      g_n_pc_days;

static const char *const g_pc_locked_note = "People have voted, so only the question and the deadline can change.";

/* "15:45", "3:45 PM", "3:45pm", "3 pm", "1545": a time of day as it is typed,
 * as a minute of the day, or -1 when it is not one. */
static int pc_time_parse(const char *s) {
    int h = 0, m = 0, nd = 0, ap = 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9' && nd < 5) { h = h * 10 + (*s - '0'); s++; nd++; }
    if (!nd || nd > 4) return -1;
    if (*s == ':' || *s == '.') {
        if (nd > 2 || s[1] < '0' || s[1] > '9' || s[2] < '0' || s[2] > '9') return -1;
        m = (s[1] - '0') * 10 + (s[2] - '0');
        s += 3;
    } else if (nd > 2) { m = h % 100; h /= 100; }
    while (*s == ' ') s++;
    if (*s == 'a' || *s == 'A') ap = 1;
    else if (*s == 'p' || *s == 'P') ap = 2;
    if (ap) {
        s++;
        if (*s == '.') s++;
        if (*s == 'm' || *s == 'M') s++;
        if (*s == '.') s++;
    }
    while (*s == ' ') s++;
    if (*s || m > 59) return -1;
    if (ap) { if (h < 1 || h > 12) return -1; h = h % 12 + (ap == 2 ? 12 : 0); }
    else if (h > 23) return -1;
    return h * 60 + m;
}

/* `s` without the blanks at either end, into `out`. */
static void pc_trim(const char *s, char *out, size_t cap) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(out, s, n);
    out[n] = '\0';
}

const oca_poll_view *ocg_composer_pc_poll(void) {
    const oca_model *m = ocg_ui_model();
    return g_pc_mode && m ? oca_model_poll(m, g_pc_cid, g_pc_mid) : NULL;
}

/* The deadline the card stands for: 0 for none. A deadline nobody touched is
 * the poll's own to the millisecond, so saving only a question leaves it be --
 * even one already past. */
static uint64_t pc_close_at(void) {
    if (g_pc_mode && !g_pc_dl_moved) return g_pc_was_close;
    if (!g_pc_dl || g_pc_min < 0) return 0;
    return ocg_ui_sch_ms(g_pc_y, g_pc_m, g_pc_d, g_pc_min);
}

/* Put the deadline's day and time in the card, the time written as the user
 * reads times (ocg_ui_pref_time24()). */
static void pc_deadline_set(int y, int m, int d, int min) {
    g_pc_y = y; g_pc_m = m; g_pc_d = d; g_pc_min = min;
    g_pc_vy = y; g_pc_vm = m;
    char tl[16]; ocg_ui_sched_time_label((uint16_t)min, tl, sizeof tl);
    g_pc_quiet = 1;
    if (ocg_field_pc_time()) ocg_field_set(ocg_field_pc_time(), tl);
    g_pc_quiet = 0;
}

static int pc_row_of(const ocg_field *f) {
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) if (f && ocg_field_pc_opt()[i] == f) return i;
    return -1;
}

/* One more option row, and the keyboard in it. */
static int pc_add_row(void) {
    if (g_pc_locked || g_pc_n >= OCW_POLL_MAX_OPTIONS) return 0;
    ocg_field *f = ocg_field_pc_opt()[g_pc_n++];
    g_pc_quiet = 1; ocg_field_set(f, ""); g_pc_quiet = 0;
    ocg_field_show(f, 1);
    ocg_field_focus_set(f);
    if (g_pc_err_at == PCE_OPTS) g_pc_err_at = PCE_NONE;
    ocg_ui_invalidate();
    return 1;
}

/* Option row `i` out, the rows under it moved up a place. Never below two. */
static int pc_remove_row(int i) {
    if (g_pc_locked || g_pc_n <= 2 || i < 0 || i >= g_pc_n) return 0;
    int had = pc_row_of(ocg_field_focus());
    g_pc_quiet = 1;
    for (int k = i; k + 1 < g_pc_n; k++) ocg_field_set(ocg_field_pc_opt()[k], ocg_field_pc_opt()[k + 1]->buf);
    g_pc_n--;
    ocg_field_set(ocg_field_pc_opt()[g_pc_n], "");
    g_pc_quiet = 0;
    ocg_field_show(ocg_field_pc_opt()[g_pc_n], 0);
    g_pc_orect[g_pc_n] = g_pc_rm[g_pc_n] = ocg_draw_rf(0, 0, 0, 0);
    if (had >= 0) ocg_field_focus_set(ocg_field_pc_opt()[had < g_pc_n ? had : g_pc_n - 1]);
    if (g_pc_err_at == PCE_OPTS) g_pc_err_at = PCE_NONE;
    ocg_ui_invalidate();
    return 1;
}

/* Tab and Shift+Tab: the question, each option that can change, the time. */
static void pc_focus_step(ocg_field *f, int dir) {
    ocg_field *order[OCW_POLL_MAX_OPTIONS + 2]; int n = 0, at = -1;
    order[n++] = ocg_field_pc_q();
    for (int i = 0; i < g_pc_n && !g_pc_locked; i++) order[n++] = ocg_field_pc_opt()[i];
    order[n++] = ocg_field_pc_time();
    for (int i = 0; i < n; i++) if (order[i] == f) at = i;
    ocg_field *to = order[((at < 0 ? 0 : at) + n + dir) % n];
    ocg_field_focus_set(to);
    ocg_field_select_all(to);
}

/* Enter goes down the card: the question to the first option, an option to
 * the next, and the last option to a new one -- a list typed straight down,
 * as Slack's poll takes it. Anywhere else, or on an empty last row, it is the
 * primary button. */
static int pc_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)ctrl;
    if (!ocg_ui_pc_open()) return 0;
    if (key == OCG_KEY_ESCAPE) { ocg_ui_modal_finish(0); return 1; }
    if (key == OCG_KEY_TAB) { pc_focus_step(f, shift ? -1 : 1); return 1; }
    if (key != OCG_KEY_RETURN) return 0;
    int row = pc_row_of(f);
    if (f == ocg_field_pc_q() && !g_pc_locked) { ocg_field_focus_set(ocg_field_pc_opt()[0]); return 1; }
    if (row >= 0 && row + 1 < g_pc_n) { ocg_field_focus_set(ocg_field_pc_opt()[row + 1]); return 1; }
    if (row >= 0 && f->len > 0 && pc_add_row()) return 1;
    ocg_ui_command(ocg_bars_main(), 91);
    return 1;
}

/* What was typed: a refusal said at a ocg_field goes once that ocg_field changes; a
 * time is read as it is typed, and typing one means the poll has a deadline. */
static void pc_changed(ocg_field *f) {
    if (g_pc_quiet) return;
    if (f == ocg_field_pc_time()) {
        g_pc_min = pc_time_parse(f->buf);
        g_pc_dl = 1; g_pc_dl_moved = 1;
        if (g_pc_err_at == PCE_TIME) g_pc_err_at = PCE_NONE;
    } else if (f == ocg_field_pc_q()) {
        if (g_pc_err_at == PCE_Q) g_pc_err_at = PCE_NONE;
    } else if (g_pc_err_at == PCE_OPTS) {
        g_pc_err_at = PCE_NONE;
    }
    ocg_ui_invalidate();
}

static void pc_fields_init(void) {
    static ocg_field fq, fo[OCW_POLL_MAX_OPTIONS], ft;
    static const char *const CUE[OCW_POLL_MAX_OPTIONS] = { "Option 1", "Option 2", "Option 3",
        "Option 4", "Option 5", "Option 6", "Option 7", "Option 8", "Option 9", "Option 10" };
    if (ocg_field_pc_q()) return;
    ocg_field_init(&fq, "What do you want to ask?", 0, 0);
    fq.key = pc_key; fq.changed = pc_changed;
    ocg_field_pc_q_set(&fq);
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) {
        /* Room past the limit, so a label too long is said to be, at its row,
         * rather than cut off unseen. */
        ocg_field_init(&fo[i], CUE[i], 0, 0);
        fo[i].maxlen = 4 * OCW_POLL_OPTION_MAX;
        fo[i].key = pc_key; fo[i].changed = pc_changed;
        ocg_field_pc_opt()[i] = &fo[i];
    }
    ocg_field_init(&ft, "", 0, 0);
    ft.maxlen = 16;
    ft.key = pc_key; ft.changed = pc_changed;
    ocg_field_pc_time_set(&ft);
}

void ocg_composer_pc_fields_hide(void) {
    if (ocg_field_pc_q()) ocg_field_show(ocg_field_pc_q(), 0);
    if (ocg_field_pc_time()) ocg_field_show(ocg_field_pc_time(), 0);
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) if (ocg_field_pc_opt()[i]) ocg_field_show(ocg_field_pc_opt()[i], 0);
}

/* The options and flags as the poll has them, into the card: what a card for
 * a poll with votes shows, and what it is first filled with. */
static void pc_fill_from(const oca_poll_view *p) {
    g_pc_quiet = 1;
    g_pc_n = p->n_options < 2 ? 2 : p->n_options;
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++)
        ocg_field_set(ocg_field_pc_opt()[i], i < p->n_options ? p->labels[i] : "");
    g_pc_quiet = 0;
    g_pc_multi = (p->flags & OCW_POLL_MULTI) != 0;
    g_pc_anon = (p->flags & OCW_POLL_ANONYMOUS) != 0;
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) ocg_field_pc_opt()[i]->enabled = !g_pc_locked;
}

void ocg_composer_poll_compose_open(ocg_window *hwnd, uint64_t cid, uint64_t mid) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m || !cid) return;
    const oca_msg *msg = NULL;
    if (mid) {
        msg = ocg_ui_find_msg(oca_model_channel((oca_model *)m, cid), mid);
        if (!msg && m->thread_open)
            for (size_t i = 0; i < m->n_thread_msgs; i++)
                if (m->thread_msgs[i].message_id == mid) { msg = &m->thread_msgs[i]; break; }
        if (!msg || !msg->poll || msg->deleted || msg->author_id != m->user_id) return;
    } else if (cid != ocg_ui_sel() || !ocg_msgtext_poll_offered(m)) return;
    pc_fields_init();
    g_pc_mode = mid != 0;
    g_pc_cid = cid; g_pc_mid = mid;
    g_pc_err_at = PCE_NONE; g_pc_err_rows = 0; g_pc_err = NULL;
    g_pc_dl_moved = 0;
    ocg_field_pc_time()->placeholder = ocg_ui_pref_time24() ? "15:45" : "3:45 PM";
    /* The deadline offered when there is none yet: this time tomorrow, on the
     * next half hour. */
    time_t t = ocg_ui_app_time() + 24 * 60 * 60; struct tm tv;
    if (!ocs_localtime_r(&t, &tv)) return;
    int min = ((tv.tm_hour * 60 + tv.tm_min + 29) / 30) * 30;
    if (min >= 1440) {
        t += 24 * 60 * 60;
        if (!ocs_localtime_r(&t, &tv)) return;
        min = 0;
    }
    pc_deadline_set(tv.tm_year + 1900, tv.tm_mon, tv.tm_mday, min);
    g_pc_dl = 0; g_pc_was_close = 0;
    g_pc_quiet = 1;
    if (msg) {
        /* Copied out before ocg_ui_modal_enter, which closes the thread a reply's
         * poll lives in. */
        const oca_poll_view *p = msg->poll;
        g_pc_locked = p->voters > 0;
        pc_trim(msg->body ? msg->body : "", g_pc_was_q, sizeof g_pc_was_q);
        ocg_field_set(ocg_field_pc_q(), g_pc_was_q);
        pc_fill_from(p);
        g_pc_was_close = p->close_at_ms;
        if (p->close_at_ms) {
            time_t ct = (time_t)(p->close_at_ms / 1000); struct tm cv;
            if (ocs_localtime_r(&ct, &cv))
                pc_deadline_set(cv.tm_year + 1900, cv.tm_mon, cv.tm_mday, cv.tm_hour * 60 + cv.tm_min);
            g_pc_dl = 1;
        }
    } else {
        g_pc_locked = 0; g_pc_was_q[0] = '\0';
        g_pc_multi = g_pc_anon = 0;
        g_pc_n = 2;
        ocg_field_set(ocg_field_pc_q(), "");
        for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) { ocg_field_set(ocg_field_pc_opt()[i], ""); ocg_field_pc_opt()[i]->enabled = 1; }
    }
    g_pc_quiet = 0;
    ocg_ui_modal_enter(hwnd, ocg_ui_pc_open_ref());
    ocg_field_show(ocg_field_pc_q(), 1);
    ocg_field_focus_set(ocg_field_pc_q());
    ocg_field_select_all(ocg_field_pc_q());
}

/* A day of the deadline's calendar: open while some of it is still ahead;
 * chosen when it is the deadline's. */
static int pc_look(int y, int m, int d, int *on, void *ctx) {
    (void)ctx;
    *on = ocg_ui_sch_ms(y, m, d, 23 * 60 + 59) > ocg_ui_wall_ms();
    return g_pc_dl && y == g_pc_y && m == g_pc_m && d == g_pc_d ? 2 : 0;
}

/* The deadline in words, or what is wrong with it; *bad when it is wrong. */
static void pc_when_text(char *out, size_t cap, int *bad) {
    *bad = 0;
    uint64_t at = pc_close_at();
    if (g_pc_mode && !g_pc_dl_moved) {
        char w[96];
        if (!at) { snprintf(out, cap, "No deadline: open until you close it."); return; }
        ocg_composer_sch_describe(at, w, sizeof w);
        snprintf(out, cap, "%s %s", at <= ocg_ui_wall_ms() ? "Closed" : "Closes", w);
        return;
    }
    if (!g_pc_dl) { snprintf(out, cap, "No deadline: open until you close it."); return; }
    *bad = 1;
    if (g_pc_min < 0) {
        snprintf(out, cap, "Type a time of day, such as %s.", ocg_ui_pref_time24() ? "15:45" : "3:45 PM");
        return;
    }
    char w[96]; ocg_composer_sch_describe(at, w, sizeof w);
    if (at <= ocg_ui_wall_ms()) { snprintf(out, cap, "%s has passed. Pick a time in the future.", w); return; }
    *bad = 0;
    snprintf(out, cap, "Closes %s", w);
}

/* The two columns' heights, measured as they are drawn: the left grows with
 * the rows and with a refusal said under a field, the right is fixed -- the
 * calendar keeps room for six weeks, so paging months does not move the card. */
static float pc_left_w(void) {
    float w = OCG_UIS(720.0f) - 2 * OCG_MODAL_PAD - PC_RIGHT_W - PC_COL_GAP;
    return w > OCG_UIS(200.0f) ? w : OCG_UIS(200.0f);
}

static float pc_left_h(float w) {
    float h = OCG_UIS(2.0f) + PC_LABEL_H + PC_FIELD_H + (g_pc_err_at == PCE_Q ? PC_ERR_H : 0) + PC_SECT_GAP;
    h += PC_LABEL_H;
    if (g_pc_locked) h += ocg_draw_text_height(g_pc_locked_note, ocg_draw_meta_w(), w) + OCG_UIS(8.0f);
    h += (float)g_pc_n * (PC_FIELD_H + PC_ROW_GAP);
    if (g_pc_err_at == PCE_OPTS) h += PC_ERR_H;
    if (!g_pc_locked && g_pc_n < OCW_POLL_MAX_OPTIONS) h += PC_ADD_H;
    return h + OCG_UIS(10.0f) + 2 * PC_CHECK_H;
}

static float pc_right_h(void) {
    return OCG_UIS(2.0f) + PC_LABEL_H + OCG_UIS(28.0f) + OCG_UIS(16.0f) + OCG_UIS(30.0f) + OCG_UIS(22.0f) + 6 * OCG_SCH_CELL_H
         + OCG_UIS(10.0f) + PC_LABEL_H + PC_FIELD_H + OCG_UIS(10.0f) + PC_WHEN_H;
}

float ocg_composer_poll_compose_body_h(void) {
    float l = pc_left_h(pc_left_w()), r = pc_right_h();
    return (l > r ? l : r) + OCG_UIS(4.0f);
}

/* A field's box: red when the refusal is about it, the accent when it has the
 * keyboard, flat when it cannot change. */
static void pc_box(ocg_gfx *rt, ocg_rectf b, int bad, int focused, int off) {
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, off ? OCG_COL_BASE : OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, bad ? OCG_COL_DANGER : focused ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.5f);
}

void ocg_composer_draw_poll_compose(ocg_gfx *rt, ocg_rectf body) {
    g_n_pc_days = 0;
    g_pc_add = g_pc_prev = g_pc_next = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) g_pc_orect[i] = g_pc_rm[i] = ocg_draw_rf(0, 0, 0, 0);
    /* A poll voted in while the card is open is locked from then on: the
     * daemon would refuse the change now. Its options are shown as they are. */
    const oca_poll_view *p = ocg_composer_pc_poll();
    if (p && !g_pc_locked && p->voters > 0) {
        g_pc_locked = 1;
        pc_fill_from(p);
        if (g_pc_err_at == PCE_OPTS) g_pc_err_at = PCE_NONE;
    }

    float rw = PC_RIGHT_W;
    float lx = body.left, lr = body.right - rw - PC_COL_GAP;
    if (lr < lx + OCG_UIS(200.0f)) lr = lx + OCG_UIS(200.0f);
    float br = lr - PC_RM_W;                     /* where the boxes end; the remove buttons after */
    float y = body.top + OCG_UIS(2.0f);

    /* The question. */
    ocg_draw_text(rt, "Question", ocg_draw_ui_b(), ocg_draw_rf(lx, y, lr, y + OCG_UIS(20.0f)), OCG_COL_TEXT);
    y += PC_LABEL_H;
    ocg_rectf qb = ocg_draw_rf(lx + OCG_FORM_BOX_INSET, y, br, y + PC_FIELD_H);
    pc_box(rt, qb, g_pc_err_at == PCE_Q && !g_pc_err_info, ocg_field_focus() == ocg_field_pc_q(), 0);
    g_pc_qrect = qb;
    ocg_field_draw(rt, ocg_field_pc_q(), ocg_draw_rf(qb.left + OCG_UIS(10.0f), qb.top + OCG_UIS(4.0f), qb.right - OCG_UIS(10.0f), qb.bottom - OCG_UIS(4.0f)),
               OCG_COL_TEXT);
    y = qb.bottom;
    if (g_pc_err_at == PCE_Q && g_pc_err) {
        ocg_draw_text(rt, g_pc_err, ocg_draw_meta(), ocg_draw_rf(lx, y + OCG_UIS(3.0f), lr, y + PC_ERR_H),
                  g_pc_err_info ? OCG_COL_MUTED : OCG_COL_DANGER);
        y += PC_ERR_H;
    }
    y += PC_SECT_GAP;

    /* The options: a ocg_field each, a remove button beside each while there are
     * more than two, and a row to add one more while there are fewer than ten. */
    ocg_draw_text(rt, "Options", ocg_draw_ui_b(), ocg_draw_rf(lx, y, lr, y + OCG_UIS(20.0f)), OCG_COL_TEXT);
    y += PC_LABEL_H;
    if (g_pc_locked) {
        float nh = ocg_draw_text_height(g_pc_locked_note, ocg_draw_meta_w(), lr - lx);
        ocg_draw_text(rt, g_pc_locked_note, ocg_draw_meta_w(), ocg_draw_rf(lx, y, lr, y + nh), OCG_COL_MUTED);
        y += nh + OCG_UIS(8.0f);
    }
    for (int i = 0; i < g_pc_n; i++) {
        ocg_rectf b = ocg_draw_rf(lx + OCG_FORM_BOX_INSET, y, br, y + PC_FIELD_H);
        int bad = g_pc_err_at == PCE_OPTS && ((g_pc_err_rows >> i) & 1);
        pc_box(rt, b, bad, ocg_field_focus() == ocg_field_pc_opt()[i], g_pc_locked);
        g_pc_orect[i] = b;
        ocg_field_draw(rt, ocg_field_pc_opt()[i], ocg_draw_rf(b.left + OCG_UIS(10.0f), b.top + OCG_UIS(4.0f), b.right - OCG_UIS(10.0f), b.bottom - OCG_UIS(4.0f)),
                   g_pc_locked ? OCG_COL_MUTED : OCG_COL_TEXT);
        if (!g_pc_locked && g_pc_n > 2) {
            float d = OCG_UIS(26.0f), cy = (b.top + b.bottom) / 2;
            ocg_rectf x = ocg_draw_rf(br + (PC_RM_W - d) / 2 + OCG_UIS(2.0f), cy - d / 2, br + (PC_RM_W + d) / 2 + OCG_UIS(2.0f), cy + d / 2);
            int hov = ocg_draw_in_rect(x, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            if (hov) ocg_draw_fill_round(rt, x, OCG_R_CONTROL, OCG_COL_HOVER);
            float ih = OCG_UIS(14.0f);
            ocg_draw_lucide(rt, OCP_ICON_CLOSE, ocg_draw_rf(x.left + (d - ih) / 2, x.top + (d - ih) / 2,
                                              x.left + (d + ih) / 2, x.top + (d + ih) / 2),
                        hov ? OCG_COL_TEXT : OCG_COL_MUTED);
            g_pc_rm[i] = x;
        }
        y += PC_FIELD_H + PC_ROW_GAP;
    }
    if (g_pc_err_at == PCE_OPTS && g_pc_err) {
        ocg_draw_text(rt, g_pc_err, ocg_draw_meta(), ocg_draw_rf(lx, y - OCG_UIS(4.0f), lr, y - OCG_UIS(4.0f) + PC_ERR_H), OCG_COL_DANGER);
        y += PC_ERR_H;
    }
    if (!g_pc_locked && g_pc_n < OCW_POLL_MAX_OPTIONS) {
        const char *lbl = "Add option";
        float ih = OCG_UIS(14.0f), tw = ocg_draw_text_width(lbl, ocg_draw_ui());
        ocg_rectf a = ocg_draw_rf(lx, y, lx + OCG_UIS(8.0f) + ih + OCG_UIS(8.0f) + tw + OCG_UIS(10.0f), y + OCG_UIS(28.0f));
        int hov = ocg_draw_in_rect(a, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hov) ocg_draw_fill_round(rt, a, OCG_R_CONTROL, OCG_COL_HOVER);
        float iy = (a.top + a.bottom) / 2 - ih / 2;
        ocg_draw_lucide(rt, OCP_ICON_PLUS, ocg_draw_rf(a.left + OCG_UIS(8.0f), iy, a.left + OCG_UIS(8.0f) + ih, iy + ih), OCG_COL_ACCENT);
        ocg_draw_text(rt, lbl, ocg_draw_ui(), ocg_draw_rf(a.left + OCG_UIS(8.0f) + ih + OCG_UIS(8.0f), a.top, a.right, a.bottom), OCG_COL_ACCENT);
        g_pc_add = a;
        y += PC_ADD_H;
    }
    y += OCG_UIS(10.0f);

    /* How it works: two checks, as a form draws them; still shown, and faint,
     * once they cannot change. */
    static const char *const CHK[2] = { "Let people choose more than one", "Anonymous: nobody can see who voted" };
    for (int k = 0; k < 2; k++) {
        int on = k ? g_pc_anon : g_pc_multi;
        ocg_rectf box = ocg_draw_rf(lx + OCG_UIS(1.0f), y + OCG_UIS(5.0f), lx + OCG_UIS(21.0f), y + OCG_UIS(25.0f));
        uint32_t fillc = on ? (g_pc_locked ? OCG_COL_MUTED : OCG_COL_ACCENT) : (g_pc_locked ? OCG_COL_BASE : OCG_COL_INPUT);
        ocg_draw_fill_round(rt, box, OCG_R_CONTROL, fillc);
        if (!on) ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        if (on) {
            int oa = ocg_draw_meta()->align;
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "✓", ocg_draw_meta(), box, OCG_COL_ON_ACCENT);
            ocg_draw_meta()->align = oa;
        }
        ocg_draw_text(rt, CHK[k], ocg_draw_ui(), ocg_draw_rf(lx + OCG_UIS(31.0f), y + OCG_UIS(3.0f), lr, y + OCG_UIS(27.0f)),
                  g_pc_locked ? OCG_COL_MUTED : OCG_COL_TEXT);
        /* The label is part of the target: a 20px box is not a click. */
        g_pc_chk[k] = g_pc_locked ? ocg_draw_rf(0, 0, 0, 0)
                                  : ocg_draw_rf(lx, y, lx + OCG_UIS(31.0f) + ocg_draw_text_width(CHK[k], ocg_draw_ui()) + OCG_UIS(6.0f), y + OCG_UIS(30.0f));
        y += PC_CHECK_H;
    }

    /* The deadline, in the right column: none, or a day and a time. */
    float rx = body.right - rw, ry = body.top + OCG_UIS(2.0f);
    ocg_draw_text(rt, "Deadline", ocg_draw_ui_b(), ocg_draw_rf(rx, ry, body.right, ry + OCG_UIS(20.0f)), OCG_COL_TEXT);
    ry += PC_LABEL_H;
    static const char *const CHIP[2] = { "No deadline", "Closes at" };
    float cx = rx + OCG_UIS(1.0f);
    for (int k = 0; k < 2; k++) {
        float cw = ocg_draw_text_width(CHIP[k], ocg_draw_meta()) + OCG_UIS(26.0f);
        ocg_rectf b = ocg_draw_rf(cx, ry, cx + cw, ry + OCG_UIS(28.0f));
        int on = k ? g_pc_dl : !g_pc_dl;
        ocg_draw_chip_r(rt, b, CHIP[k], on);
        g_pc_chip[k] = b;
        cx = b.right + OCG_UIS(8.0f);
    }
    ry += OCG_UIS(28.0f) + OCG_UIS(16.0f);
    /* The month, with its arrows; no earlier than this month, every day before
     * it having passed. */
    time_t nowt = ocg_ui_app_time(); struct tm nv; int ty = 0, tmo = 0;
    if (ocs_localtime_r(&nowt, &nv)) { ty = nv.tm_year + 1900; tmo = nv.tm_mon; }
    char title[40]; snprintf(title, sizeof title, "%s %d", ocg_composer_sch_months[g_pc_vm], g_pc_vy);
    ocg_draw_text(rt, title, ocg_draw_ui_b(), ocg_draw_rf(rx + OCG_UIS(4.0f), ry, rx + rw - OCG_UIS(60.0f), ry + OCG_UIS(26.0f)), OCG_COL_TEXT);
    int can_prev = g_pc_vy > ty || (g_pc_vy == ty && g_pc_vm > tmo);
    ocg_rectf pb = ocg_draw_rf(rx + rw - OCG_UIS(56.0f), ry, rx + rw - OCG_UIS(30.0f), ry + OCG_UIS(26.0f));
    g_pc_prev = can_prev ? pb : ocg_draw_rf(0, 0, 0, 0);
    g_pc_next = ocg_draw_rf(rx + rw - OCG_UIS(26.0f), ry, rx + rw - OCG_UIS(2.0f), ry + OCG_UIS(26.0f));
    for (int k = 0; k < 2; k++) {
        ocg_rectf b = k ? g_pc_next : pb;
        int live = k ? 1 : can_prev;
        if (live && ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
        int oa = ocg_draw_ui_b()->align;
        ocg_draw_ui_b()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, k ? "\xE2\x80\xBA" : "\xE2\x80\xB9", ocg_draw_ui_b(), b, live ? OCG_COL_TEXT : OCG_COL_FAINT);
        ocg_draw_ui_b()->align = oa;
    }
    ry += OCG_UIS(30.0f);
    static const char *const INI[7] = { "S", "M", "T", "W", "T", "F", "S" };
    ocg_modal_cal_month_draw(rt, rx, ry, g_pc_vy, g_pc_vm, INI, pc_look, NULL, g_pc_days, &g_n_pc_days);
    ry += OCG_UIS(22.0f) + 6 * OCG_SCH_CELL_H + OCG_UIS(10.0f);
    /* The time, typed to the minute; the zone it is read in beside it. */
    ocg_draw_text(rt, "Time", ocg_draw_ui_b(), ocg_draw_rf(rx, ry, body.right, ry + OCG_UIS(20.0f)), OCG_COL_TEXT);
    ry += PC_LABEL_H;
    ocg_rectf tb = ocg_draw_rf(rx + OCG_FORM_BOX_INSET, ry, rx + PC_TIME_W, ry + PC_FIELD_H);
    pc_box(rt, tb, g_pc_err_at == PCE_TIME, ocg_field_focus() == ocg_field_pc_time(), 0);
    g_pc_trect = tb;
    ocg_field_draw(rt, ocg_field_pc_time(), ocg_draw_rf(tb.left + OCG_UIS(10.0f), tb.top + OCG_UIS(4.0f), tb.right - OCG_UIS(10.0f), tb.bottom - OCG_UIS(4.0f)),
               g_pc_dl ? OCG_COL_TEXT : OCG_COL_MUTED);
    {
        /* As an offset, not a zone name: %Z is "EDT" on one platform and
         * "Eastern Daylight Time" on another, too long for the room here. */
        int off = ocs_utc_offset_min(), a = off < 0 ? -off : off;
        char zone[48];
        if (a % 60) snprintf(zone, sizeof zone, "Local time, UTC%c%d:%02d", off < 0 ? '-' : '+', a / 60, a % 60);
        else if (a) snprintf(zone, sizeof zone, "Local time, UTC%c%d", off < 0 ? '-' : '+', a / 60);
        else        snprintf(zone, sizeof zone, "Local time, UTC");
        ocg_draw_text(rt, zone, ocg_draw_meta(), ocg_draw_rf(tb.right + OCG_UIS(10.0f), tb.top, body.right, tb.bottom), OCG_COL_FAINT);
    }
    ry = tb.bottom + OCG_UIS(10.0f);
    char when[160]; int bad = 0;
    pc_when_text(when, sizeof when, &bad);
    ocg_draw_text(rt, when, ocg_draw_meta_w(), ocg_draw_rf(rx, ry, body.right - OCG_UIS(2.0f), ry + PC_WHEN_H),
              bad && (g_pc_err_at == PCE_TIME || g_pc_dl_moved) ? OCG_COL_DANGER
                                                                : g_pc_dl ? OCG_COL_TEXT : OCG_COL_MUTED);
}

int ocg_composer_poll_compose_click(ocg_window *hwnd, int x, int y) {
    (void)hwnd;
    if (ocg_draw_in_rect(g_pc_prev, x, y) || ocg_draw_in_rect(g_pc_next, x, y)) {
        if (ocg_draw_in_rect(g_pc_prev, x, y)) { if (--g_pc_vm < 0) { g_pc_vm = 11; g_pc_vy--; } }
        else if (++g_pc_vm > 11) { g_pc_vm = 0; g_pc_vy++; }
        ocg_ui_invalidate(); return 1;
    }
    for (int k = 0; k < 2; k++)
        if (ocg_draw_in_rect(g_pc_chip[k], x, y)) {
            g_pc_dl = k; g_pc_dl_moved = 1;
            if (g_pc_err_at == PCE_TIME) g_pc_err_at = PCE_NONE;
            if (k && ocg_field_pc_time()) { ocg_field_focus_set(ocg_field_pc_time()); ocg_field_select_all(ocg_field_pc_time()); }
            ocg_ui_invalidate(); return 1;
        }
    for (int i = 0; i < g_n_pc_days; i++)
        if (g_pc_days[i].on && ocg_draw_in_rect(g_pc_days[i].r, x, y)) {
            g_pc_y = g_pc_days[i].y; g_pc_m = g_pc_days[i].m; g_pc_d = g_pc_days[i].d;
            g_pc_dl = 1; g_pc_dl_moved = 1;
            if (g_pc_err_at == PCE_TIME) g_pc_err_at = PCE_NONE;
            ocg_ui_invalidate(); return 1;
        }
    for (int i = 0; i < g_pc_n; i++) {
        if (ocg_draw_in_rect(g_pc_rm[i], x, y)) { pc_remove_row(i); return 1; }
        if (ocg_draw_in_rect(g_pc_orect[i], x, y)) { ocg_field_focus_set(ocg_field_pc_opt()[i]); return 1; }
    }
    if (ocg_draw_in_rect(g_pc_add, x, y)) { pc_add_row(); return 1; }
    if (ocg_draw_in_rect(g_pc_qrect, x, y)) { ocg_field_focus_set(ocg_field_pc_q()); return 1; }
    if (ocg_draw_in_rect(g_pc_trect, x, y)) { ocg_field_focus_set(ocg_field_pc_time()); return 1; }
    for (int k = 0; k < 2; k++)
        if (ocg_draw_in_rect(g_pc_chk[k], x, y)) {
            if (k) g_pc_anon = !g_pc_anon; else g_pc_multi = !g_pc_multi;
            ocg_ui_invalidate(); return 1;
        }
    return ocg_draw_in_rect(ocg_modal_card(), x, y);
}

ocg_rectf ocg_composer_pc_control_rect(uint64_t c) {
    if (c < OCG_PCA_RM) return (int)c < g_pc_n ? g_pc_orect[c] : ocg_draw_rf(0, 0, 0, 0);
    if (c < OCG_PCA_ADD) return (int)(c - OCG_PCA_RM) < g_pc_n ? g_pc_rm[c - OCG_PCA_RM] : ocg_draw_rf(0, 0, 0, 0);
    switch (c) {
    case OCG_PCA_ADD:    return g_pc_add;
    case OCG_PCA_MULTI:  return g_pc_chk[0];
    case OCG_PCA_ANON:   return g_pc_chk[1];
    case OCG_PCA_NODL:   return g_pc_chip[0];
    case OCG_PCA_CLOSES: return g_pc_chip[1];
    case OCG_PCA_PREV:   return g_pc_prev;
    case OCG_PCA_NEXT:   return g_pc_next;
    case OCG_PCA_Q:      return g_pc_qrect;
    case OCG_PCA_TIME:   return g_pc_trect;
    }
    for (int i = 0; i < g_n_pc_days; i++)
        if ((uint64_t)(g_pc_days[i].y * 10000 + (g_pc_days[i].m + 1) * 100 + g_pc_days[i].d) == c)
            return g_pc_days[i].r;
    return ocg_draw_rf(0, 0, 0, 0);
}

int ocg_composer_pc_control_name(int c, char *aid, size_t acap, char *nm, size_t ncap) {
    static const char *const ID[] = { "add", "multi", "anon", "nodeadline", "closesat", "prev", "next",
                                      "question", "time" };
    static const char *const NM[] = { "Add option", "Let people choose more than one",
                                      "Anonymous: nobody can see who voted", "No deadline", "Closes at",
                                      "Previous month", "Next month", "Question", "Time" };
    if (c < OCG_PCA_RM) {
        if (c >= g_pc_n) return 0;
        snprintf(aid, acap, "pollc.option.%d", c);
        snprintf(nm, ncap, "Option %d", c + 1);
    } else if (c < OCG_PCA_ADD) {
        if (c - OCG_PCA_RM >= g_pc_n) return 0;
        snprintf(aid, acap, "pollc.remove.%d", c - OCG_PCA_RM);
        snprintf(nm, ncap, "Remove option %d", c - OCG_PCA_RM + 1);
    } else if (c < OCG_PCA_N) {
        snprintf(aid, acap, "pollc.%s", ID[c - OCG_PCA_ADD]);
        snprintf(nm, ncap, "%s", NM[c - OCG_PCA_ADD]);
    } else return 0;
    return 1;
}

/* Refuse at field `at`, rows `rows` of the options, saying `why`; the keyboard
 * goes there. Nothing is sent. */
static int pc_refuse(int at, uint16_t rows, const char *why, ocg_field *go) {
    g_pc_err_at = at; g_pc_err_rows = rows; g_pc_err = why; g_pc_err_info = 0;
    if (go) ocg_field_focus_set(go);
    ocg_ui_invalidate();
    return 0;
}

void ocg_composer_pc_say(const char *note) {
    snprintf(g_pc_note, sizeof g_pc_note, "%s", note ? note : "");
    g_pc_err_at = PCE_Q; g_pc_err_rows = 0; g_pc_err = g_pc_note; g_pc_err_info = 1;
    ocg_ui_invalidate();
}

/* The card is under a dialog opened from it -- the broadcast confirmation --
 * and comes back when that closes (g_modal_stack). */
static int pc_under(void) {
    return g_n_modal_stack > 0 && g_modal_stack[g_n_modal_stack - 1] == ocg_ui_pc_open_ref();
}

int ocg_composer_pc_holds(uint64_t cid, const char *q) {
    if ((!ocg_ui_pc_open() && !pc_under()) || g_pc_mode || g_pc_cid != cid || !q) return 0;
    char now[OCG_FIELD_BUF];
    pc_trim(ocg_field_pc_q()->buf, now, sizeof now);
    return !strcmp(now, q);
}

int ocg_composer_poll_compose_submit(void) {
    if ((!ocg_ui_pc_open() && !pc_under()) || !ocg_ui_client()) return 0;
    g_pc_err_at = PCE_NONE; g_pc_err_rows = 0; g_pc_err = NULL; g_pc_err_info = 0;
    char q[OCG_FIELD_BUF];
    pc_trim(ocg_field_pc_q()->buf, q, sizeof q);
    if (!q[0]) return pc_refuse(PCE_Q, 0, "A poll needs a question.", ocg_field_pc_q());
    const oca_poll_view *p = ocg_composer_pc_poll();
    if (g_pc_mode && !p) { ocg_ui_modal_finish(0); ocg_feedback_failed("That poll is no longer here."); return 0; }
    char opts[OCW_POLL_MAX_OPTIONS][OCW_POLL_OPTION_MAX + 1];
    const char *ov[OCW_POLL_MAX_OPTIONS];
    int n = 0;
    uint8_t flags;
    if (g_pc_locked && p) {
        /* As they stand: the daemon takes the same options and flags with a
         * new deadline, and refuses anything else once there are votes. */
        for (uint8_t i = 0; i < p->n_options; i++) ov[n++] = p->labels[i];
        flags = (uint8_t)(p->flags & (OCW_POLL_MULTI | OCW_POLL_ANONYMOUS));
    } else {
        uint16_t empty = 0;
        for (int i = 0; i < g_pc_n; i++) {
            char t[OCG_FIELD_BUF];
            pc_trim(ocg_field_pc_opt()[i]->buf, t, sizeof t);
            size_t len = strlen(t);
            if (!len) { empty |= (uint16_t)(1u << i); continue; }
            if (len > OCW_POLL_OPTION_MAX)
                return pc_refuse(PCE_OPTS, (uint16_t)(1u << i), "An option can be at most 100 characters.", ocg_field_pc_opt()[i]);
            memcpy(opts[n], t, len + 1);
            ov[n] = opts[n];
            n++;
        }
        if (n < 2) {
            int first = 0;
            while (first < g_pc_n && !((empty >> first) & 1)) first++;
            return pc_refuse(PCE_OPTS, empty, "A poll needs at least two options.",
                             first < g_pc_n ? ocg_field_pc_opt()[first] : NULL);
        }
        flags = (uint8_t)((g_pc_multi ? OCW_POLL_MULTI : 0) | (g_pc_anon ? OCW_POLL_ANONYMOUS : 0));
    }
    uint64_t close_at = pc_close_at();
    if (g_pc_dl && (!g_pc_mode || g_pc_dl_moved)) {
        if (g_pc_min < 0) return pc_refuse(PCE_TIME, 0, "Type a time of day.", ocg_field_pc_time());
        if (close_at <= ocg_ui_wall_ms()) return pc_refuse(PCE_TIME, 0, "The deadline has to be in the future.", ocg_field_pc_time());
    }
    if (!g_pc_mode) {
        /* The question is the message's body, so a broadcast in it notifies as
         * one in a message does: checked as a send is (ocg_composer_bc_gate, REQ-221).
         * Held, the card stays, saying why at the question, or under the
         * confirmation, and the poll goes from ocg_composer_bc_resume. */
        if (!ocg_composer_bc_gate(OCG_BCS_POLL, g_pc_cid, 0, q)) return 0;
        if (oca_client_post_poll(ocg_ui_client(), g_pc_cid, 0, q, ov, (uint8_t)n, flags, close_at) != 0) {
            ocg_feedback_failed("The poll could not be posted.");
            return 0;
        }
    } else {
        /* The question is the message's body, edited as any message is. */
        if (strcmp(q, g_pc_was_q) != 0) oca_client_edit(ocg_ui_client(), g_pc_cid, g_pc_mid, q);
        if (oca_client_edit_poll(ocg_ui_client(), g_pc_cid, g_pc_mid, ov, (uint8_t)n, flags, close_at) != 0) {
            ocg_feedback_failed("The poll could not be changed.");
            return 0;
        }
    }
    if (ocg_ui_pc_open()) ocg_ui_modal_finish(0);
    else g_n_modal_stack--;   /* under the confirmation: posted, so it does not come back */
    return 1;
}

int ocg_composer_poll_compose_close_now(void) {
    const oca_poll_view *p = ocg_composer_pc_poll();
    if (!ocg_ui_pc_open() || !ocg_ui_client() || !p || ocg_msgtext_poll_closed(p)) return 0;
    const char *ov[OCW_POLL_MAX_OPTIONS];
    for (uint8_t i = 0; i < p->n_options; i++) ov[i] = p->labels[i];
    if (oca_client_edit_poll(ocg_ui_client(), g_pc_cid, g_pc_mid, ov, p->n_options,
                            (uint8_t)(p->flags & (OCW_POLL_MULTI | OCW_POLL_ANONYMOUS)), ocg_ui_wall_ms()) != 0)
        return 0;
    ocg_ui_modal_finish(0);
    return 1;
}

/* This component's state, as the other components reach it. */
int **ocg_composer_modal_stack(void) { return g_modal_stack; }
int ocg_composer_n_modal_stack(void) { return g_n_modal_stack; }
void ocg_composer_n_modal_stack_set(int v) { g_n_modal_stack = v; }
int ocg_composer_pc_mode(void) { return g_pc_mode; }
int ocg_composer_pc_n(void) { return g_pc_n; }
ocg_rectf ocg_composer_pc_qrect(void) { return g_pc_qrect; }
ocg_rectf *ocg_composer_pc_orect(void) { return g_pc_orect; }
ocg_rectf ocg_composer_pc_trect(void) { return g_pc_trect; }
ocg_calday *ocg_composer_pc_days(void) { return g_pc_days; }
int ocg_composer_n_pc_days(void) { return g_n_pc_days; }
