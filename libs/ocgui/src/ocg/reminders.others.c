/* Reminders for me, another person or a channel, once or repeating (REQ-283):
 * one form for adding and changing, and a section at the top of Later that
 * lists mine, soonest first, with Edit and Delete. */
#include "ocg/reminders.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/theme.h"
#include "oca/client.h"
#include "oca/model.h"
#include "ocs/clock.h"
#include "ocs/port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *const REPEAT_NAMES[] = { "Once", "Daily", "Weekdays", "Weekly", "Monthly" };

/* The form's "Who": me, then the workspace's people, then my channels. */
enum { WHO_MAX = 200 };
static char     g_who_opts[12288];
static uint64_t g_who_user[WHO_MAX], g_who_chan[WHO_MAX];
static int      g_n_who;

static void who_build(const oca_model *m) {
    size_t o = (size_t)snprintf(g_who_opts, sizeof g_who_opts, "Me");
    g_n_who = 1;
    g_who_user[0] = m->user_id; g_who_chan[0] = 0;
    for (size_t u = 0; u < m->n_users && g_n_who < WHO_MAX; u++) {
        const oca_member *mb = &m->users[u];
        if (mb->user_id == m->user_id || mb->disabled || mb->agent || oca_model_is_workspace_sender(m, mb->user_id)) continue;
        int w = snprintf(g_who_opts + o, sizeof g_who_opts - o, "|@%s", mb->name);
        if (w <= 0 || (size_t)w >= sizeof g_who_opts - o) break;
        o += (size_t)w;
        g_who_user[g_n_who] = mb->user_id; g_who_chan[g_n_who] = 0; g_n_who++;
    }
    for (size_t c = 0; c < m->n_channels && g_n_who < WHO_MAX; c++) {
        const oca_channel *ch = &m->channels[c];
        if (ch->kind != OCW_CHANNEL_KIND || !ch->joined || ch->archived || ch->call_id || !ch->name) continue;
        int w = snprintf(g_who_opts + o, sizeof g_who_opts - o, "|#%s", ch->name);
        if (w <= 0 || (size_t)w >= sizeof g_who_opts - o) break;
        o += (size_t)w;
        g_who_user[g_n_who] = 0; g_who_chan[g_n_who] = ch->channel_id; g_n_who++;
    }
}

static void when_text(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000);
    struct tm tv;
    if (ocs_localtime_r(&t, &tv)) strftime(out, cap, "%Y-%m-%d %H:%M", &tv);
    else if (cap) out[0] = '\0';
}

/* "YYYY-MM-DD HH:MM" in local time, or 0. */
static uint64_t when_parse(const char *s) {
    int y, mo, d, h, mi;
    if (sscanf(s, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5) return 0;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59) return 0;
    struct tm tv;
    memset(&tv, 0, sizeof tv);
    tv.tm_year = y - 1900; tv.tm_mon = mo - 1; tv.tm_mday = d; tv.tm_hour = h; tv.tm_min = mi; tv.tm_isdst = -1;
    time_t t = mktime(&tv);
    return t == (time_t)-1 ? 0 : (uint64_t)t * 1000;
}

void ocg_reminders_form(ocg_window *hwnd, const struct oca_reminder *edit, uint64_t about, const char *text) {
    const oca_model *m = ocg_ui_model();
    if (!m) return;
    who_build(m);
    ocg_text_field f[4] = {
        { OCG_FF_SELECT, "Who", g_who_opts, "0" },
        { OCG_FF_TEXT,   "When", "As YYYY-MM-DD HH:MM, your time", "" },
        { OCG_FF_CHOICE, "Repeat", "Once|Daily|Weekdays|Weekly|Monthly", "0" },
        { OCG_FF_TEXT,   "What", "", "" },
    };
    uint64_t at;
    if (edit) {
        for (int i = 0; i < g_n_who; i++)
            if ((edit->target_user && g_who_user[i] == edit->target_user) ||
                (edit->target_channel && g_who_chan[i] == edit->target_channel))
                snprintf(f[0].value, sizeof f[0].value, "%d", i);
        at = edit->next_at;
        snprintf(f[2].value, sizeof f[2].value, "%u", (unsigned)edit->repeat);
        snprintf(f[3].value, sizeof f[3].value, "%s", edit->text);
        about = edit->message_id;
    } else {   /* tomorrow at nine, by default */
        time_t t = (time_t)(ocs_clock_wall_ms() / 1000) + 86400;
        struct tm tv;
        at = 0;
        if (ocs_localtime_r(&t, &tv)) { tv.tm_hour = 9; tv.tm_min = 0; tv.tm_sec = 0; tv.tm_isdst = -1; at = (uint64_t)mktime(&tv) * 1000; }
        snprintf(f[3].value, sizeof f[3].value, "%.400s", text ? text : "");
    }
    when_text(at, f[1].value, sizeof f[1].value);
    if (!ocg_modal_form_dialog(hwnd, edit ? "Edit reminder" : "New reminder", f, 4)) return;
    int who = atoi(f[0].value);
    if (who < 0 || who >= g_n_who) who = 0;
    int rep = atoi(f[2].value);
    if (rep < 0 || rep > (int)OCW_REPEAT_MONTHLY) rep = 0;
    uint64_t when = when_parse(f[1].value);
    if (!when || !f[3].value[0]) return;   /* the daemon would refuse it too */
    oca_client_reminder(ocg_ui_client(), edit ? edit->id : 0, OCW_REMINDER_SET, g_who_user[who], g_who_chan[who],
                        about, when, (uint8_t)rep, f[3].value);
}

/* Later's section: its hits, drawn each frame. */
typedef struct { ocg_rectf r; uint64_t id; int act; } rmd_hit;   /* act: 0 new, 1 edit, 2 delete */
static rmd_hit g_hits[64];
static int     g_n_hits;

static void hit(ocg_rectf r, uint64_t id, int act, const char *aid, const char *name) {
    if (g_n_hits < (int)(sizeof g_hits / sizeof g_hits[0])) g_hits[g_n_hits++] = (rmd_hit){ r, id, act };
    ocg_draw_control(aid, name, r);
}

static void button(ocg_gfx *rt, ocg_rectf r, const char *label) {
    ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), r, OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
}

float ocg_reminders_draw_section(ocg_gfx *rt, const oca_model *m, float left, float right, float top) {
    g_n_hits = 0;
    float y = top + 6;
    ocg_draw_text(rt, "Reminders", ocg_draw_ui_b(), ocg_draw_rf(left + 12, y, right - 140, y + 24), OCG_COL_TEXT);
    ocg_rectf nb = ocg_draw_rf(right - 132, y, right - 12, y + 26);
    button(rt, nb, "New reminder");
    hit(nb, 0, 0, "reminders.new", "New reminder");
    y += 32;
    if (!m->n_reminders) {
        ocg_draw_text(rt, "None set. A reminder can be for you, someone else or a channel, and can repeat.",
                      ocg_draw_meta(), ocg_draw_rf(left + 12, y, right - 12, y + 20), OCG_COL_FAINT);
        return y + 28;
    }
    for (uint16_t i = 0; i < m->n_reminders && i < 6; i++) {
        const oca_reminder *rm = &m->reminders[i];
        char when[40], who[96], line[700];
        when_text(rm->next_at, when, sizeof when);
        if (rm->target_channel) {
            const oca_channel *c = oca_model_channel((oca_model *)m, rm->target_channel);
            snprintf(who, sizeof who, "#%s", c && c->name ? c->name : "channel");
        } else if (rm->target_user == m->user_id) snprintf(who, sizeof who, "me");
        else {
            const char *n = oca_model_user_name((oca_model *)m, rm->target_user);
            snprintf(who, sizeof who, "@%s", n && n[0] ? n : "someone");
        }
        snprintf(line, sizeof line, "%s · %s · %s: %s", when, who,
                 REPEAT_NAMES[rm->repeat <= OCW_REPEAT_MONTHLY ? rm->repeat : 0], rm->text);
        ocg_rectf row = ocg_draw_rf(left + 12, y, right - 12, y + 30);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(row.left, row.top + 5, row.right - 150, row.bottom), OCG_COL_TEXT);
        ocg_rectf del = ocg_draw_rf(row.right - 70, row.top + 2, row.right, row.top + 26);
        ocg_rectf ed  = ocg_draw_rf(del.left - 76, row.top + 2, del.left - 6, row.top + 26);
        button(rt, ed, "Edit");
        button(rt, del, "Delete");
        char aid[48], nm[760];
        snprintf(aid, sizeof aid, "reminder.%llu", (unsigned long long)rm->id);
        ocg_draw_control(aid, line, row);
        snprintf(aid, sizeof aid, "reminder.%llu.edit", (unsigned long long)rm->id);
        snprintf(nm, sizeof nm, "Edit reminder: %.700s", rm->text);
        hit(ed, rm->id, 1, aid, nm);
        snprintf(aid, sizeof aid, "reminder.%llu.delete", (unsigned long long)rm->id);
        snprintf(nm, sizeof nm, "Delete reminder: %.700s", rm->text);
        hit(del, rm->id, 2, aid, nm);
        y += 34;
    }
    if (m->n_reminders > 6) {
        char more[48];
        snprintf(more, sizeof more, "and %u more", (unsigned)(m->n_reminders - 6));
        ocg_draw_text(rt, more, ocg_draw_meta(), ocg_draw_rf(left + 12, y, right - 12, y + 20), OCG_COL_FAINT);
        y += 24;
    }
    ocg_draw_fill(rt, ocg_draw_rf(left + 12, y + 2, right - 12, y + 3), OCG_COL_BORDER);
    return y + 8;
}

int ocg_reminders_click(ocg_window *hwnd, float x, float y) {
    for (int i = 0; i < g_n_hits; i++) {
        if (!ocg_draw_in_rect(g_hits[i].r, x, y)) continue;
        const oca_model *m = ocg_ui_model();
        if (g_hits[i].act == 0) { ocg_reminders_form(hwnd, NULL, 0, NULL); return 1; }
        for (uint16_t k = 0; m && k < m->n_reminders; k++) {
            if (m->reminders[k].id != g_hits[i].id) continue;
            if (g_hits[i].act == 1) { oca_reminder copy = m->reminders[k]; ocg_reminders_form(hwnd, &copy, 0, NULL); }
            else oca_client_reminder(ocg_ui_client(), g_hits[i].id, OCW_REMINDER_DELETE, 0, 0, 0, 0, 0, NULL);
            return 1;
        }
        return 1;
    }
    return 0;
}
