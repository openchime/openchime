/* The activity list: mentions, replies and reactions across conversations. */

#include "ocg/activity.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/summary.h"
#include "ocg/ui.h"

static ocg_listrows g_listrows[OCG_ACTIVITY_LISTROWS_MAX];

static int g_n_listrows;

static uint64_t g_listrow_hover;

static int g_act_filter;

static ocg_rectf g_act_filters[OCG_AF_COUNT];

static int g_act_from;                            /* OCA_ACT_FROM_* */

static ocg_rectf g_act_from_r[OCA_ACT_FROM_COUNT];

static uint64_t g_act_selected;

static ocg_browse_rows g_browse_rows[64];

static int       g_n_browse_rows;

uint8_t ocg_activity_act_wire_filter(void) {
    switch (g_act_filter) {
        case OCG_AF_UNREADS:  return OCW_ACTF_UNREADS;
        case OCG_AF_DMS:      return OCW_ACTF_DMS;
        case OCG_AF_CHANNELS: return OCW_ACTF_CHANNELS;
        default:          return OCW_ACTF_INVOLVED;
    }
}

static uint64_t act_key(const oca_activity_view *a) {
    return a->kind == OCW_ACT_SUMMARY ? (a->message_id | OCG_ACT_NOTICE_BIT)
         : a->kind == OCW_ACT_TODO    ? (a->message_id | OCG_ACT_TODO_BIT) : a->message_id;
}

static int act_passes(const oca_activity_view *a) {
    switch (g_act_filter) {
        case OCG_AF_MENTIONS:  return a->kind == OCW_ACT_MENTION;
        case OCG_AF_REACTIONS: return a->kind == OCW_ACT_REACTION;
        case OCG_AF_THREADS:   return a->kind == OCW_ACT_REPLY;
        /* The unread views are answered by the SERVER, so everything that came
         * back belongs to the tab that asked for it. */
        case OCG_AF_UNREADS: case OCG_AF_DMS: case OCG_AF_CHANNELS: return a->kind == OCW_ACT_UNREAD;
        default:           return 1;
    }
}

void ocg_activity_draw_activity_list(ocg_gfx *rt, const oca_model *m, float h) {
    float x0 = OCG_RAIL_W, x1 = OCG_RAIL_W + OCG_SIDEBAR_W;
    ocg_draw_sidebar_surface(rt, h);
    ocg_draw_text(rt, "Activity", ocg_draw_display(), ocg_draw_rf(x0 + 16, 0, x1 - 12, OCG_EMOJI_HEADER_H), OCG_COL_TEXT);

    static const char *L[OCG_AF_COUNT] = { "All", "Mentions", "Reactions", "Threads",
                                       "Unreads", "DMs", "Channels" };
    float fx = x0 + 12, fy = OCG_EMOJI_HEADER_H - 2;
    for (int i = 0; i < OCG_AF_COUNT; i++) {
        /* 12px of padding and a 3px gap rather than 16 and 4: seven chips then
         * fit TWO rows in a 248px column instead of three, and three rows of
         * chrome above a list is chrome outweighing content. */
        float fw = ocg_draw_text_width(L[i], ocg_draw_meta()) + 12;
        if (fx > x0 + 12 && fx + fw > x1 - 8) { fx = x0 + 12; fy += 26; }
        ocg_rectf b = ocg_draw_rf(fx, fy, fx + fw, fy + 22);
        int on = (g_act_filter == i);
        int hover = !on && ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (on) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_ACCENT);
        else if (hover) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, L[i], ocg_draw_meta(), b,
                  on ? OCG_COL_ON_ACCENT : hover ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        g_act_filters[i] = b;
        fx = b.right + 3;
    }
    /* From: who caused it, on a row of its own under the kinds. */
    {
        static const char *F[OCA_ACT_FROM_COUNT] = { "Anyone", "People", "Agents" };
        fy += 26;
        ocg_draw_text(rt, "From", ocg_draw_meta(), ocg_draw_rf(x0 + 12, fy, x0 + 56, fy + 22), OCG_COL_FAINT);
        fx = x0 + 12 + ocg_draw_text_width("From", ocg_draw_meta()) + 8;
        for (int i = 0; i < OCA_ACT_FROM_COUNT; i++) {
            float fw = ocg_draw_text_width(F[i], ocg_draw_meta()) + 12;
            ocg_rectf b = ocg_draw_rf(fx, fy, fx + fw, fy + 22);
            int on = (g_act_from == i);
            int hover = !on && ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            if (on) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_ACCENT);
            else if (hover) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, F[i], ocg_draw_meta(), b, on ? OCG_COL_ON_ACCENT : hover ? OCG_COL_TEXT : OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            g_act_from_r[i] = b;
            fx = b.right + 3;
        }
    }

    g_n_listrows = 0;
    float y = fy + OCG_UIS(30);
    if (m->activity_loading) {
        ocg_draw_text(rt, "Loading\u2026", ocg_draw_meta(), ocg_draw_rf(x0 + 16, y + 8, x1 - 12, y + 30), OCG_COL_FAINT);
        return;
    }
    int shown = 0, of_kind = 0;
    for (size_t i = 0; i < m->n_activity; i++)
        if (act_passes(&m->activity[i])) of_kind++;
    for (size_t i = 0; i < m->n_activity && y < h - 40; i++) {
        const oca_activity_view *a = &m->activity[i];
        if (!act_passes(a) || !oca_model_activity_from(m, a, g_act_from)) continue;
        shown++;
        ocg_rectf row = ocg_draw_rf(x0 + 6, y, x1 - 6, y + OCG_UIS(74));
        uint64_t key = act_key(a);
        if (g_act_selected == key)      ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_SELECT);
        else if (g_listrow_hover == key) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
        /* Arrived since you last opened the feed — all the watermark buys us. */
        if (a->at > m->activity_seen)
            ocg_draw_fill(rt, ocg_draw_rf(row.left, row.top + 6, row.left + 3, row.bottom - 6), OCG_COL_ACCENT);

        if (a->kind == OCW_ACT_TODO) {
            /* A reminder on one of my to-dos (REQ-231): the bell, and its text;
             * clicking opens To-do. */
            char when[24];
            ocg_ui_rel_time(a->at, when, sizeof when);
            ocg_draw_lucide(rt, OCP_ICON_BELL, ocg_draw_rf(row.left + 16, y + 10, row.left + 36, y + 30), OCG_COL_ACCENT);
            ocg_draw_text(rt, "To-do reminder", ocg_draw_ui_b(), ocg_draw_rf(row.left + 46, y + 4, row.right - 56, y + 24), OCG_COL_TEXT);
            ocg_draw_meta()->align = ST_ALIGN_RIGHT;
            ocg_draw_text(rt, when, ocg_draw_meta(), ocg_draw_rf(row.left + 46, y + 6, row.right - 8, y + 24), OCG_COL_FAINT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            ocg_draw_text(rt, a->text ? a->text : "", ocg_draw_meta_w(), ocg_draw_rf(row.left + 46, y + 26, row.right - 8, y + 72), OCG_COL_MUTED);
            if (g_n_listrows < (int)(sizeof g_listrows / sizeof g_listrows[0])) {
                g_listrows[g_n_listrows].row = row;
                g_listrows[g_n_listrows].act = ocg_draw_rf(0, 0, 0, 0);
                g_listrows[g_n_listrows].mid = a->message_id | OCG_ACT_TODO_BIT;
                g_listrows[g_n_listrows].cid = 0;
                g_n_listrows++;
            }
            char aid[48], an[OCW_TODO_TEXT_MAX + 40];
            snprintf(aid, sizeof aid, "activity.item.%llu.%d", (unsigned long long)a->message_id, (int)a->kind);
            snprintf(an, sizeof an, "To-do reminder: %s", a->text ? a->text : "");
            ocg_draw_control(aid, an, row);
            y += OCG_UIS(78);
            continue;
        }
        if (a->kind == OCW_ACT_SUMMARY) {
            /* A summary the reader asked for, made while they were away: the
             * sparkles, where, and which span; clicking opens it. */
            int okd = a->action == OCW_SUM_OK;
            char where[96], span[48], line[160];
            ocg_summary_conv_where(m, a->channel_id, where, sizeof where);
            snprintf(span, sizeof span, "%s", oca_summary_scope_name((uint8_t)atoi(a->text ? a->text : "")));
            char when[24]; ocg_ui_rel_time(a->at, when, sizeof when);
            ocg_draw_lucide(rt, OCP_ICON_SPARKLES, ocg_draw_rf(row.left + 17, y + 12, row.left + 35, y + 30), OCG_COL_ACCENT);
            ocg_draw_text(rt, okd ? "Summary" : "Summary not made", ocg_draw_ui_b(),
                      ocg_draw_rf(row.left + 46, y + 4, row.right - 56, y + 24), OCG_COL_TEXT);
            ocg_draw_meta()->align = ST_ALIGN_RIGHT;
            ocg_draw_text(rt, when, ocg_draw_meta(),
                      ocg_draw_baseline_align(ocg_draw_rf(row.left + 46, y + 4, row.right - 56, y + 24),
                                     ocg_draw_ui_b(), ocg_draw_meta(), row.left + 46, row.right - 8),
                      OCG_COL_FAINT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            snprintf(line, sizeof line, "%s in %s", span, where);
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(row.left + 46, y + 24, row.right - 8, y + 42), OCG_COL_FAINT);
            ocg_draw_text(rt, okd ? "Ready to read." : "Couldn't summarize. Open it to try again.", ocg_draw_meta_w(),
                      ocg_draw_rf(row.left + 12, y + 44, row.right - 8, y + 72), OCG_COL_MUTED);
            if (g_n_listrows < (int)(sizeof g_listrows / sizeof g_listrows[0])) {
                g_listrows[g_n_listrows].row = row;
                g_listrows[g_n_listrows].act = ocg_draw_rf(0, 0, 0, 0);
                g_listrows[g_n_listrows].mid = key;
                g_listrows[g_n_listrows].cid = a->channel_id;
                g_n_listrows++;
            }
            y += OCG_UIS(78);
            continue;
        }

        const char *who = oca_model_user_name((oca_model *)m, a->actor_id);
        ocg_draw_user_avatar(rt, m, a->actor_id, (who && who[0]) ? who : "?",
                         ocg_draw_rf(row.left + 13, y + 8, row.left + 39, y + 34), ocg_draw_meta());

        char when[24]; ocg_ui_rel_time(a->at, when, sizeof when);
        ocg_draw_text(rt, (who && who[0]) ? who : "someone", ocg_draw_ui_b(),
                  ocg_draw_rf(row.left + 46, y + 4, row.right - 56, y + 24), OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, when, ocg_draw_meta(),
                  ocg_draw_baseline_align(ocg_draw_rf(row.left + 46, y + 4, row.right - 56, y + 24),
                                 ocg_draw_ui_b(), ocg_draw_meta(), row.left + 46, row.right - 8),
                  OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        /* What kind, and where — the line Slack puts under the name. */
        const oca_channel *ch = oca_model_channel((oca_model *)m, a->channel_id);
        int icon = a->kind == OCW_ACT_MENTION ? OCP_ICON_AT
                 : a->kind == OCW_ACT_REACTION ? OCP_ICON_SMILE
                 : (a->kind == OCW_ACT_UNREAD || a->kind == OCW_ACT_REMINDER) ? OCP_ICON_BELL : OCP_ICON_DMS;
        ocg_draw_lucide(rt, icon, ocg_draw_rf(row.left + 46, y + 25, row.left + 60, y + 39), OCG_COL_FAINT);
        char whereline[128];
        /* A DM has no name, so "in a conversation" would be the whole answer for
         * every unread from a person — say who it is with instead. */
        const char *peer = (ch && ch->kind == OCW_CHANNEL_KIND_DM)
                         ? oca_model_user_name((oca_model *)m, ch->peer_id) : NULL;
        snprintf(whereline, sizeof whereline, "%s in %s%s",
                 a->kind == OCW_ACT_MENTION ? "Mention" :
                 a->kind == OCW_ACT_REACTION ? "Reaction" :
                 a->kind == OCW_ACT_UNREAD ? "Unread" :
                 a->kind == OCW_ACT_REMINDER ? "Reminder" : "Thread",
                 (ch && ch->name && ch->name[0]) ? "#" : (peer && peer[0]) ? "@" : "",
                 (ch && ch->name && ch->name[0]) ? ch->name
                                                 : (peer && peer[0]) ? peer : "a conversation");
        ocg_draw_text(rt, whereline, ocg_draw_meta(), ocg_draw_rf(row.left + 64, y + 24, row.right - 8, y + 42),
                  OCG_COL_FAINT);
        char said[512];   /* an action reads "<name> <text>" (REQ-058) */
        oca_model_line(m, a->actor_id, NULL, a->action, a->text ? a->text : "", said, sizeof said);
        ocg_draw_text(rt, said, ocg_draw_meta_w(),
                  ocg_draw_rf(row.left + 12, y + 44, row.right - 8, y + 72), OCG_COL_MUTED);

        if (g_n_listrows < (int)(sizeof g_listrows / sizeof g_listrows[0])) {
            g_listrows[g_n_listrows].row = row;
            g_listrows[g_n_listrows].act = ocg_draw_rf(0, 0, 0, 0);
            g_listrows[g_n_listrows].mid = a->message_id;
            g_listrows[g_n_listrows].cid = a->channel_id;
            g_n_listrows++;
        }
        {   /* The entry, as a control (REQ-290): who, what kind and where, and what was said. */
            char aid[48], an[300];
            snprintf(aid, sizeof aid, "activity.item.%llu.%d", (unsigned long long)a->message_id, (int)a->kind);
            snprintf(an, sizeof an, "%s: %s: %s", (who && who[0]) ? who : "someone", whereline, said);
            ocg_draw_control(aid, an, row);
        }
        y += OCG_UIS(78);
    }
    if (!shown) {
        /* MEASURED, not a fixed 72 DIP: that was three lines at 100% and not two
         * at the largest text size on a scaled display, so the sentence lost its
         * last word inside a box every rect-based check called correct. */
        /* The kind shows something and From hides it all: say so, not that
         * nothing of the kind exists. */
        const char *none = (of_kind && g_act_from == OCA_ACT_FROM_PEOPLE) ? "Nothing here from people."
                         : (of_kind && g_act_from == OCA_ACT_FROM_AGENTS) ? "Nothing here from agents."
                         : (g_act_filter == OCG_AF_UNREADS || g_act_filter == OCG_AF_DMS ||
                            g_act_filter == OCG_AF_CHANNELS)
                             ? "Nothing unread here. You are all caught up."
                         : m->n_activity ? "Nothing of that kind."
                                         : "Nothing yet. Mentions, reactions to your messages "
                                           "and replies to your threads land here.";
        ocg_draw_text(rt, none, ocg_draw_meta_w(),
                  ocg_draw_text_rect(x0 + 16, y + 8, x1 - 12, none, ocg_draw_meta_w(), OCG_UIS(24.0f)),
                  OCG_COL_FAINT);
    }
}

void ocg_activity_draw_browse(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_browse_rows = 0;
    if (!m) return;
    int n_public = 0;
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].kind != OCW_CHANNEL_KIND_DM && m->channels[i].is_public) n_public++;
    if (!n_public) {
        ocg_draw_overlay_empty(rt, body, "No public channels yet.");
        return;
    }
    float rowh = OCG_UIS(54.0f);
    ocg_draw_ovl_use(OCG_OVL_BROWSE);
    float y = ocg_draw_ovl_begin(rt, body, (float)n_public * rowh + 12);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < m->n_channels; i++) {
            const oca_channel *c = &m->channels[i];
            if (c->kind == OCW_CHANNEL_KIND_DM || !c->is_public) continue;
            if ((pass == 0) == (c->joined != 0)) continue;    /* unjoined first */
            if (y + rowh < body.top) { y += rowh; continue; }
            if (y > body.bottom) break;
            char nm[128]; snprintf(nm, sizeof nm, "#%s", c->name[0] ? c->name : "channel");
            ocg_draw_text(rt, nm, ocg_draw_ui_b(), ocg_draw_rf(body.left + 8, y + 6, body.right - 130, y + 26),
                      OCG_COL_TEXT);
            ocg_draw_text(rt, (c->topic && c->topic[0]) ? c->topic : "No topic set.", ocg_draw_meta(),
                      ocg_draw_rf(body.left + 8, y + 26, body.right - 130, y + 46), OCG_COL_FAINT);
            ocg_rectf b = ocg_draw_rf(body.right - 110, y + 12, body.right - 8, y + 40);
            int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            if (c->joined) {
                ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
                ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            } else {
                ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_ACCENT_DIM : OCG_COL_ACCENT);
            }
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, c->joined ? "Open" : "Join", ocg_draw_ui(), ocg_draw_rf(b.left, b.top + 1, b.right, b.bottom),
                      c->joined ? OCG_COL_TEXT : OCG_COL_ON_ACCENT);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            {   /* Join or Open, a control a screen reader presses */
                char aid[48], bn[160];
                snprintf(aid, sizeof aid, "browse.%llu", (unsigned long long)c->channel_id);
                snprintf(bn, sizeof bn, "%s %s", c->joined ? "Open" : "Join", nm);
                ocg_draw_control(aid, bn, b);
            }
            if (g_n_browse_rows < 64) {
                g_browse_rows[g_n_browse_rows].r = b;
                g_browse_rows[g_n_browse_rows].cid = c->channel_id;
                g_n_browse_rows++;
            }
            ocg_draw_fill(rt, ocg_draw_rf(body.left + 8, y + rowh - 1, body.right - 8, y + rowh), OCG_COL_BORDER);
            y += rowh;
        }
    }
    ocg_draw_ovl_end(rt, body);
}

/* This component's state, as the other components reach it. */
ocg_listrows *ocg_activity_listrows(void) { return g_listrows; }
int  ocg_activity_n_listrows(void) { return g_n_listrows; }
void ocg_activity_n_listrows_set(int n) { g_n_listrows = n; }
uint64_t ocg_activity_listrow_hover(void) { return g_listrow_hover; }
void     ocg_activity_listrow_hover_set(uint64_t id) { g_listrow_hover = id; }
void ocg_activity_act_filter_set(int filter) { g_act_filter = filter; }
void ocg_activity_act_from_set(int from) { if (from >= 0 && from < OCA_ACT_FROM_COUNT) g_act_from = from; }
int  ocg_activity_act_from(void) { return g_act_from; }
const ocg_rectf *ocg_activity_act_from_r(void) { return g_act_from_r; }
const ocg_rectf *ocg_activity_act_filters(void) { return g_act_filters; }
void ocg_activity_act_selected_set(uint64_t id) { g_act_selected = id; }
const ocg_browse_rows *ocg_activity_browse_rows(void) { return g_browse_rows; }
int ocg_activity_n_browse_rows(void) { return g_n_browse_rows; }
