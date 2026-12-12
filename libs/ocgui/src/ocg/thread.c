/* Threads: the thread pane, the threads, drafts and later views, pins and poll
 * voters. */

#include "ocg/reminders.h"
#include "ocg/thread.h"
#include "ocg/activity.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/menu.h"
#include "ocg/msgtext.h"
#include "ocg/reactions.h"
#include "ocg/ui.h"

static ocg_rectf g_dtab_hit[OCG_DTAB_COUNT];

static ocg_rectf g_dnew_btn;

static uint64_t g_later_chan;

static ocg_rectf     g_thr_date_btn;
static ocg_rectf     g_thr_call_btn;   /* start a call from this thread (REQ-304) */

static ocg_rectf     g_thr_sum_btn;    /* Summarize thread (REQ-310), where summaries are offered */

static ocg_remhits g_remhits[64];

static int       g_n_remhits;

static int         g_threads_unread;

static ocg_rectf g_threads_unread_btn;

static ocg_rectf g_follow_hit[32];

static uint64_t    g_menu_root;   /* which card's overflow is open */

static int g_dtab;

static ocg_pinrows g_pinrows[64];

static int g_n_pinrows;

static uint64_t g_hover_pinrow;

void ocg_thread_draw_threads(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = ocg_msgtext_view_header(rt, reg, "Threads",
                                   "Conversations you are part of, wherever they are.");
    ocg_activity_n_listrows_set(0);
    g_threads_unread_btn = ocg_draw_rf(0, 0, 0, 0);
    for (int i = 0; i < 32; i++) g_follow_hit[i] = ocg_draw_rf(0, 0, 0, 0);

    /* Unread-only, the way Slack's Threads header offers it. A client-side filter
     * would lie the moment a reply arrived, so it re-asks the server. */
    {
        const char *lbl = g_threads_unread ? "Unreads only" : "All threads";
        float w = ocg_draw_text_width(lbl, ocg_draw_meta()) + 24;
        ocg_rectf b = ocg_draw_rf(body.right - 24 - w, body.top + 10, body.right - 24, body.top + 36);
        {
            int hover2 = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, b, OCG_R_CONTROL, g_threads_unread ? OCG_COL_ACCENT
                                    : hover2 ? OCG_COL_HOVER : OCG_COL_INPUT);
        }
        if (!g_threads_unread) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, lbl, ocg_draw_meta(), b, g_threads_unread ? OCG_COL_ON_ACCENT : OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        g_threads_unread_btn = b;
    }
    body.top += 46;

    if (m->threads_loading && !m->n_threads) {
        ocg_draw_text(rt, "Loading\u2026", ocg_draw_meta(),
                  ocg_draw_rf(body.left + 24, body.top + 8, body.right - 24, body.top + 30), OCG_COL_FAINT);
        return;
    }
    if (!m->n_threads) {
        ocg_msgtext_draw_empty(rt, body, OCP_ICON_DMS,
                         g_threads_unread ? "No unread replies"
                                          : "You are not in any threads yet",
                         g_threads_unread
                           ? "Threads you are part of appear here when somebody replies."
                           : "Reply to a message, or start a thread of your own, and it "
                             "will show up here with everything else you are following.",
                         NULL, NULL);
        return;
    }

    ocg_draw_ovl_use(OCG_OVL_LATER);
    const float CARDH = OCG_UIS(104.0f);
    float y = ocg_draw_ovl_begin(rt, body, (float)m->n_threads * CARDH + 16);
    for (size_t i = 0; i < m->n_threads && i < 32; i++) {
        const oca_thread_view *t = &m->threads[i];
        if (y + CARDH < body.top) { y += CARDH; continue; }
        if (y > body.bottom) break;
        ocg_rectf card = ocg_draw_rf(body.left + 20, y + 4, body.right - 20, y + CARDH - 10);
        ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_BASE);
        ocg_draw_stroke_round(rt, card, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        if (ocg_activity_listrow_hover() == t->root_id) ocg_draw_fill_round(rt, card, OCG_R_CONTROL, OCG_COL_HOVER);

        /* Where it is, which is the first thing you need in a cross-channel list. */
        char where[128];
        const oca_channel *ch = oca_model_channel((oca_model *)m, t->channel_id);
        if (ch && ch->kind == OCW_CHANNEL_KIND_DM) {
            const char *pn = oca_model_user_name((oca_model *)m, ch->peer_id);
            snprintf(where, sizeof where, "@ %s", (pn && pn[0]) ? pn : "direct message");
        } else snprintf(where, sizeof where, "# %s", (ch && ch->name[0]) ? ch->name : "channel");
        ocg_draw_text(rt, where, ocg_draw_meta(), ocg_draw_rf(card.left + 16, card.top + 8, card.right - OCG_UIS(200),
                                        card.top + 26), OCG_COL_MUTED);

        char when[24]; ocg_ui_rel_time(t->last_reply_at ? t->last_reply_at : t->root_at,
                                when, sizeof when);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, when, ocg_draw_meta(), ocg_draw_rf(card.right - OCG_UIS(120), card.top + 8, card.right - OCG_UIS(16),
                                       card.top + 26), OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        const char *who = oca_model_user_name((oca_model *)m, t->root_author);
        ocg_draw_user_avatar(rt, m, t->root_author, (who && who[0]) ? who : "?",
                         ocg_draw_rf(card.left + 16, card.top + 30, card.left + 44, card.top + 58),
                         ocg_draw_meta());
        ocg_draw_text(rt, (who && who[0]) ? who : "someone", ocg_draw_ui_b(),
                  ocg_draw_rf(card.left + 52, card.top + 28, card.right - OCG_UIS(140), card.top + 48),
                  OCG_COL_TEXT);
        char said[512];   /* an action root reads "<name> <text>" (REQ-058) */
        oca_model_line(m, t->root_author, NULL, t->action, t->preview ? t->preview : "", said, sizeof said);
        ocg_draw_text(rt, said, ocg_draw_meta_w(),
                  ocg_draw_rf(card.left + 52, card.top + 46, card.right - OCG_UIS(140), card.top + 84),
                  OCG_COL_MUTED);

        /* The reply count under the message and to the LEFT, where Slack puts it
         * — it belongs to the conversation above it, not to the card's far edge,
         * and right-aligning it left a hand's width of nothing between the text
         * and its own count. The unread pill sits beside it. */
        {
            char rc[48];
            snprintf(rc, sizeof rc, "%u repl%s", t->reply_count,
                     t->reply_count == 1 ? "y" : "ies");
            float fy = card.bottom - 26;
            ocg_draw_text(rt, rc, ocg_draw_meta(), ocg_draw_rf(card.left + 52, fy, card.left + 200, fy + 20),
                      OCG_COL_ACCENT);
            if (t->unread) {
                char up[24]; snprintf(up, sizeof up, "%u new", t->unread);
                float pw = ocg_draw_text_width(up, ocg_draw_micro()) + 16;
                float px2 = card.left + 56 + ocg_draw_text_width(rc, ocg_draw_meta()) + 10;
                ocg_rectf pill = ocg_draw_rf(px2, fy, px2 + pw, fy + 19);
                ocg_draw_fill_round(rt, pill, OCG_R_PILL, OCG_COL_ACCENT);
                { int oa = ocg_draw_micro()->align;
                  ocg_draw_micro()->align = ST_ALIGN_CENTER;
                  ocg_draw_text(rt, up, ocg_draw_micro(), pill, OCG_COL_ON_ACCENT);
                  ocg_draw_micro()->align = oa; }
            }
        }

        /* Turning replies off is REQ-062's other half, and it lives behind an
         * overflow rather than as a permanent label: Slack keeps it in the card's
         * ⋯ menu, and a standing "Turn off replies" in the corner is both clutter
         * and something to hit by accident on the way to opening the thread. */
        {
            ocg_rectf ob = ocg_draw_rf(card.right - 44, card.top + 26, card.right - 16, card.top + 50);
            if (ocg_activity_listrow_hover() == t->root_id || g_menu_root == t->root_id)
                ocg_draw_fill_round(rt, ob, OCG_R_CONTROL, OCG_COL_INPUT);
            ocg_draw_lucide(rt, OCP_ICON_ELLIPSIS, ocg_draw_rf(ob.left + 5, ob.top + 4, ob.right - 5, ob.bottom - 4),
                        OCG_COL_MUTED);
            g_follow_hit[i] = ob;
        }

        if (ocg_activity_n_listrows() < OCG_ACTIVITY_LISTROWS_MAX) {
            ocg_activity_listrows()[ocg_activity_n_listrows()].row = card;
            ocg_activity_listrows()[ocg_activity_n_listrows()].act = ocg_draw_rf(0, 0, 0, 0);
            ocg_activity_listrows()[ocg_activity_n_listrows()].mid = t->root_id;
            ocg_activity_listrows()[ocg_activity_n_listrows()].cid = t->channel_id;
            ocg_activity_n_listrows_set(ocg_activity_n_listrows() + 1);
        }
        y += CARDH;
    }
    ocg_draw_ovl_end(rt, body);
}

void ocg_thread_draw_drafts(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = ocg_msgtext_view_header(rt, reg, "Drafts, scheduled & sent",
                                   "Everything you have written but not said.");
    ocg_activity_n_listrows_set(0);
    g_dnew_btn = ocg_draw_rf(0, 0, 0, 0);
    /* The tab bar, drawn like the channel tabs so the two read as the same
     * control doing the same job in a different pane. */
    {
        /* MEASURE FIRST, then lay out. The strip used to advance by each label's
         * width with no bound, no wrap and no scroller: past a certain
         * accumulated width the last tab's rectangle lay beyond the pane, where
         * it was neither drawn nor clickable — which is how the Sent list, and
         * the `from:me` search behind it, became unreachable at large text size.
         *
         * PADDING is what gives, because squeezing the gaps keeps every label
         * legible and that matters more than the space between them. Below a
         * floor the tabs are clamped to the pane instead: a label may then be
         * clipped, but a tab's rect — and therefore its hit box and its
         * accessibility item — is never laid out off-window, which is the part
         * that made the tab unreachable rather than merely ugly. */
        static const char *NAMES[OCG_DTAB_COUNT] = { "Drafts", "Scheduled", "Sent" };
        char labels[OCG_DTAB_COUNT][48];
        float lw[OCG_DTAB_COUNT], total = 0;
        for (int i = 0; i < OCG_DTAB_COUNT; i++) {
            if (i == OCG_DTAB_DRAFTS && m->n_drafts)
                snprintf(labels[i], sizeof labels[i], "%s %zu", NAMES[i], m->n_drafts);
            else if (i == OCG_DTAB_SCHEDULED && m->n_scheds)
                snprintf(labels[i], sizeof labels[i], "%s %zu", NAMES[i], m->n_scheds);
            else snprintf(labels[i], sizeof labels[i], "%s", NAMES[i]);
            lw[i] = ocg_draw_text_width(labels[i], ocg_draw_ui_b());
            total += lw[i];
        }
        float tx = body.left + OCG_UIS(24), ty = body.top;
        float avail = body.right - tx;
        /* Every one of these used to be a raw constant while the boxes scaled,
         * so the strip crowded its own labels as the text grew. */
        float pad = OCG_UIS(28), pad_min = OCG_UIS(10);
        if (total + OCG_DTAB_COUNT * pad > avail) {
            pad = (avail - total) / (float)OCG_DTAB_COUNT;
            if (pad < pad_min) pad = pad_min;
        }
        for (int i = 0; i < OCG_DTAB_COUNT; i++) {
            float right = tx + lw[i] + pad;
            if (right > body.right) right = body.right;
            if (tx > body.right) tx = body.right;      /* nothing starts off-pane */
            ocg_rectf t = ocg_draw_rf(tx, ty, right, ty + OCG_UIS(34));
            ocg_draw_text(rt, labels[i], g_dtab == i ? ocg_draw_ui_b() : ocg_draw_ui(),
                      ocg_draw_rf(t.left + pad * 0.5f, t.top + OCG_UIS(7), t.right, t.bottom),
                      g_dtab == i ? OCG_COL_TEXT : OCG_COL_MUTED);
            if (g_dtab == i) {
                float ul = t.left + pad * 0.5f - OCG_UIS(4), ur = t.right - OCG_UIS(4);
                if (ur > ul) ocg_draw_fill(rt, ocg_draw_rf(ul, t.bottom - OCG_UIS(2), ur, t.bottom), OCG_COL_ACCENT);
            }
            g_dtab_hit[i] = t;
            tx = t.right;
        }
        /* Under the strip, not through it: this was a raw 34/35 while the tab
         * boxes were OCG_UIS(34), so at any scale above 1 the rule was drawn across
         * the labels. */
        ocg_draw_fill(rt, ocg_draw_rf(body.left, ty + OCG_UIS(34), body.right, ty + OCG_UIS(34) + 1), OCG_COL_BORDER);
        body.top = ty + OCG_UIS(44);
    }

    float rowh = OCG_UIS(62.0f);
    if (g_dtab == OCG_DTAB_DRAFTS) {
        if (m->n_drafts == 0) {
            ocg_msgtext_draw_empty(rt, body, OCP_ICON_SQUARE_PEN,
                             "Draft messages to send when you\u2019re ready",
                             "Start typing a message anywhere, then find it here. "
                             "Re-read, revise, and send whenever you\u2019d like.",
                             "New Message", &g_dnew_btn);
            return;
        }
        ocg_draw_ovl_use(OCG_OVL_LATER);
        float y = ocg_draw_ovl_begin(rt, body, (float)m->n_drafts * rowh + 16);
        for (size_t i = 0; i < m->n_drafts; i++) {
            const oca_draft_view *dv = &m->drafts[i];
            if (y + rowh < body.top) { y += rowh; continue; }
            if (y > body.bottom) break;
            ocg_rectf row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + rowh - 6);
            if (ocg_activity_listrow_hover() == dv->channel_id ||
                (ocg_menu_about(OCG_MENU_DRAFT, dv->channel_id) && ocg_menu_target2() == dv->thread_root))
                ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
            /* When it was last touched, right-aligned as Slack's drafts list has
             * it: a list of drafts with no times cannot be triaged, and the row
             * already had the field. */
            char dwhen[24] = "";
            if (dv->updated_ms) ocg_ui_rel_time(dv->updated_ms, dwhen, sizeof dwhen);
            /* Delete on the row, as Cancel is on a scheduled one: a list you can
             * only add to is one that only grows. The time moves left of it. */
            float dw = ocg_draw_text_width("Delete", ocg_draw_meta()) + OCG_UIS(24);
            ocg_rectf del = ocg_draw_rf(row.right - dw - OCG_UIS(12), row.top + OCG_UIS(8), row.right - OCG_UIS(12), row.top + OCG_UIS(32));
            ocg_rectf trow = ocg_draw_rf(row.left, row.top, del.left - OCG_UIS(6), row.bottom);
            /* A named draft (REQ-223) says its name under the text. */
            char dnote[OCW_DRAFT_NAME_MAX + 24] = "";
            if (dv->name) snprintf(dnote, sizeof dnote, "Named draft: %s", dv->name);
            ocg_msgtext_draw_msgish_row(rt, m, trow, dv->channel_id, dv->body, dwhen[0] ? dwhen : NULL,
                            OCP_ICON_SQUARE_PEN, OCG_COL_MUTED, dnote[0] ? dnote : NULL);
            {
                int hot = ocg_draw_in_rect(del, (float)ocg_draw_mouse_x(), (float)ocg_draw_mouse_y()) && !ocg_ui_pointer_blocked();
                if (hot) ocg_draw_fill_round(rt, del, OCG_R_CONTROL, OCG_COL_HOVER);
                ocg_draw_stroke_round(rt, del, OCG_R_CONTROL, hot ? OCG_COL_DANGER : OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "Delete", ocg_draw_meta(), ocg_draw_rf(del.left, del.top + 4, del.right, del.bottom),
                          hot ? OCG_COL_DANGER : OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            if (ocg_activity_n_listrows() < OCG_ACTIVITY_LISTROWS_MAX) {
                ocg_activity_listrows()[ocg_activity_n_listrows()].row = row;
                ocg_activity_listrows()[ocg_activity_n_listrows()].act = del;
                ocg_activity_listrows()[ocg_activity_n_listrows()].root = dv->thread_root;
                /* The hover machine keys on .mid, and the painter above compares
                 * ocg_activity_listrow_hover() to the channel id — a draft has no message id,
                 * and storing 0 here meant a draft row could never read as
                 * hoverable. Key both sides on the channel id. */
                ocg_activity_listrows()[ocg_activity_n_listrows()].mid = dv->channel_id;
                ocg_activity_listrows()[ocg_activity_n_listrows()].cid = dv->channel_id;
                ocg_activity_listrows()[ocg_activity_n_listrows()].did = dv->name ? dv->id : 0;
                ocg_activity_n_listrows_set(ocg_activity_n_listrows() + 1);
            }
            y += rowh;
        }
        ocg_draw_ovl_end(rt, body);
        return;
    }

    if (g_dtab == OCG_DTAB_SCHEDULED) {
        if (m->n_scheds == 0) {
            ocg_msgtext_draw_empty(rt, body, OCP_ICON_BELL, "Write now, send later",
                             "Schedule messages to be sent at a later time, or another "
                             "day altogether. They\u2019ll wait here until they\u2019re delivered.",
                             "New Message", &g_dnew_btn);
            return;
        }
        ocg_draw_ovl_use(OCG_OVL_LATER);
        float y = ocg_draw_ovl_begin(rt, body, (float)m->n_scheds * rowh + 16);
        for (size_t i = 0; i < m->n_scheds; i++) {
            const oca_sched_view *sv = &m->scheds[i];
            if (y + rowh < body.top) { y += rowh; continue; }
            if (y > body.bottom) break;
            ocg_rectf row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + rowh - 6);
            if (ocg_activity_listrow_hover() == sv->id) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
            char when[48] = "";
            {   /* When it goes — or went wrong. */
                time_t t = (time_t)(sv->send_at_ms / 1000);
                struct tm tv;
                if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, "%d %b %H:%M", &tv);
            }
            /* The time is drawn to the LEFT of Cancel: ocg_msgtext_draw_msgish_row puts it
             * hard right, where the button already is, and the two printed on
             * top of each other. */
            ocg_rectf trow = ocg_draw_rf(row.left, row.top, row.right - 92, row.bottom);
            ocg_msgtext_draw_msgish_row(rt, m, trow, sv->channel_id, sv->body, when,
                            sv->state == OCW_SCHED_FAILED ? OCP_ICON_BELL : OCP_ICON_SEND,
                            sv->state == OCW_SCHED_FAILED ? OCG_COL_AWAY : OCG_COL_MUTED,
                            sv->state == OCW_SCHED_FAILED ? sv->fail : NULL);
            if (ocg_activity_n_listrows() < OCG_ACTIVITY_LISTROWS_MAX) {
                ocg_activity_listrows()[ocg_activity_n_listrows()].row = row;
                ocg_activity_listrows()[ocg_activity_n_listrows()].act = ocg_draw_rf(row.right - 90, row.top + 8,
                                                  row.right - 12, row.top + 32);
                ocg_activity_listrows()[ocg_activity_n_listrows()].mid = sv->id;      /* cancel target */
                ocg_activity_listrows()[ocg_activity_n_listrows()].cid = sv->channel_id;
                ocg_activity_n_listrows_set(ocg_activity_n_listrows() + 1);
            }
            /* Cancel, on the row rather than behind a menu: a message about to
             * be sent by a clock is the one you most need to be able to stop. */
            {
                ocg_rectf cx = ocg_draw_rf(row.right - 90, row.top + 8, row.right - 12, row.top + 32);
                {   /* Cancel, as a control (REQ-290). */
                    char aid[48];
                    snprintf(aid, sizeof aid, "scheduled.%llu.cancel", (unsigned long long)sv->id);
                    ocg_draw_control(aid, "Cancel this scheduled message", cx);
                }
                ocg_draw_stroke_round(rt, cx, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "Cancel", ocg_draw_meta(), ocg_draw_rf(cx.left, cx.top + 4, cx.right, cx.bottom),
                          OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            y += rowh;
        }
        ocg_draw_ovl_end(rt, body);
        return;
    }

    /* SENT. No new server work: REQ-080's search already answers "everything I
     * sent" as a filters-only query, access-scoped, newest first and paged
     * (REQ-228). The results land in the ordinary search model. */
    /* `ocg_search_open` is the model's "a query is in flight or its results are
     * showing"; the Sent tab issues one when it opens (see the click handler),
     * so an empty list with the flag down means there is genuinely nothing. */
    /* Nothing yet, and either no query (it has not gone) or one answered
     * with no hits: there is nothing. Until it is answered: Loading. The
     * answered empty query read "Loading…" for ever. */
    if (m->n_search == 0 && (!m->search_open || m->search_answered)) {
        ocg_msgtext_draw_empty(rt, body, OCP_ICON_SEND, "Nothing sent yet",
                         "Messages you send will be listed here, newest first.", NULL, NULL);
        return;
    }
    if (m->n_search == 0) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    ocg_draw_ovl_use(OCG_OVL_LATER);
    float y = ocg_draw_ovl_begin(rt, body, (float)m->n_search * rowh + 16);
    uint64_t last_day = 0;
    for (size_t i = 0; i < m->n_search; i++) {
        const oca_search_result *sr = &m->search_results[i];
        if (y > body.bottom) break;
        /* Grouped by day, as Slack groups them: "Today", "Yesterday", a date. */
        uint64_t day = sr->server_time / 86400000ULL;
        if (day != last_day) {
            char hdr[48]; ocg_ui_rel_day(sr->server_time, hdr, sizeof hdr);
            if (y + 26 >= body.top)
                ocg_draw_text(rt, hdr, ocg_draw_ui_b(), ocg_draw_rf(body.left + 16, y, body.right - 12, y + 24),
                          OCG_COL_MUTED);
            y += 28; last_day = day;
        }
        if (y + rowh < body.top) { y += rowh; continue; }
        ocg_rectf row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + rowh - 6);
        if (ocg_activity_listrow_hover() == sr->message_id) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
        char when[24] = "";
        {
            time_t t = (time_t)(sr->server_time / 1000);
            struct tm tv;
            if (ocs_localtime_r(&t, &tv))
                strftime(when, sizeof when, ocg_ui_pref_time24() ? "%H:%M" : "%I:%M %p", &tv);
        }
        char said[512];   /* an action reads "<name> <text>" (REQ-058) */
        oca_model_line(m, sr->author_id, NULL, sr->action, sr->snippet ? sr->snippet : "", said, sizeof said);
        ocg_msgtext_draw_msgish_row(rt, m, row, sr->channel_id, said, when,
                        OCP_ICON_SEND, OCG_COL_MUTED, NULL);
        if (ocg_activity_n_listrows() < OCG_ACTIVITY_LISTROWS_MAX) {
            ocg_activity_listrows()[ocg_activity_n_listrows()].row = row;
            ocg_activity_listrows()[ocg_activity_n_listrows()].act = ocg_draw_rf(0, 0, 0, 0);
            ocg_activity_listrows()[ocg_activity_n_listrows()].mid = sr->message_id;
            ocg_activity_listrows()[ocg_activity_n_listrows()].cid = sr->channel_id;
            ocg_activity_n_listrows_set(ocg_activity_n_listrows() + 1);
        }
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

/* ---- To-do (REQ-231): saved messages and my own to-dos, open and done ---- */

static ocg_todo_hit g_todo_hits[128];
static int          g_n_todo_hits;
static ocg_rectf    g_todo_new_btn;

typedef struct { int task; size_t ix; uint64_t sort; } todo_row;

/* Open: what has a due time first, soonest first; then the newest. */
static int open_order(const void *a, const void *b) {
    const todo_row *x = a, *y = b;
    int xd = x->sort >> 63, yd = y->sort >> 63;
    if (xd != yd) return xd ? -1 : 1;
    uint64_t xs = x->sort & ~(1ull << 63), ys = y->sort & ~(1ull << 63);
    if (xd) return xs < ys ? -1 : xs > ys;
    return xs > ys ? -1 : xs < ys;
}
static int done_order(const void *a, const void *b) {
    const todo_row *x = a, *y = b;
    return x->sort > y->sort ? -1 : x->sort < y->sort;
}

static void when_text(uint64_t ms, char *out, size_t cap) {
    time_t t = (time_t)(ms / 1000);
    struct tm tv;
    out[0] = '\0';
    if (ocs_localtime_r(&t, &tv)) strftime(out, cap, "%a %d %b %H:%M", &tv);
}

static void todo_hit_add(ocg_rectf r, int what, int task, uint64_t id, uint64_t cid, int done) {
    if (g_n_todo_hits >= (int)(sizeof g_todo_hits / sizeof g_todo_hits[0])) return;
    g_todo_hits[g_n_todo_hits++] = (ocg_todo_hit){ r, what, task, id, cid, done };
}

static void draw_check(ocg_gfx *rt, ocg_rectf b, int on) {
    if (on) ocg_draw_fill_round(rt, b, OCG_UIS(4.0f), OCG_COL_ACCENT);
    ocg_draw_stroke_round(rt, b, OCG_UIS(4.0f), on ? OCG_COL_ACCENT : OCG_COL_MUTED, 1.4f);
    if (on) {
        ocg_gfx_line(rt, b.left + OCG_UIS(4), b.top + OCG_UIS(9), b.left + OCG_UIS(8), b.top + OCG_UIS(13), 1.8f, OCG_COL_ON_ACCENT, 1.0f);
        ocg_gfx_line(rt, b.left + OCG_UIS(8), b.top + OCG_UIS(13), b.right - OCG_UIS(4), b.top + OCG_UIS(5), 1.8f, OCG_COL_ON_ACCENT, 1.0f);
    }
}

static float row_button(ocg_gfx *rt, float right, float y, const char *label, int lit) {
    float w = ocg_draw_text_width(label, ocg_draw_meta()) + 24;
    ocg_rectf r = ocg_draw_rf(right - w, y + 14, right, y + 38);
    ocg_draw_stroke_round(rt, r, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), r, lit ? OCG_COL_TEXT : OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    return w;
}

void ocg_thread_draw_later(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    char title[96] = "To-do";
    if (g_later_chan) {
        const oca_channel *c = oca_model_channel((oca_model *)m, g_later_chan);
        if (c && c->kind == OCW_CHANNEL_KIND_DM) {
            const char *pn = oca_model_user_name((oca_model *)m, c->peer_id);
            snprintf(title, sizeof title, "Saved in @%s", (pn && pn[0]) ? pn : "dm");
        } else {
            snprintf(title, sizeof title, "Saved in #%s", (c && c->name[0]) ? c->name : "channel");
        }
    }
    ocg_rectf body = ocg_msgtext_view_header(rt, reg, title, "Saved messages and your own to-dos. Only you can see this.");
    ocg_activity_n_listrows_set(0);
    g_n_remhits = 0;
    g_n_todo_hits = 0;
    g_todo_new_btn = ocg_draw_rf(0, 0, 0, 0);
    if (m->saved_loading) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    /* New to-do, above the lists; not in a conversation's saved view. */
    if (!g_later_chan) {
        const char *nl = "New to-do";
        float w = ocg_draw_text_width(nl, ocg_draw_ui()) + 32;
        g_todo_new_btn = ocg_draw_rf(body.left + 24, body.top + 12, body.left + 24 + w, body.top + 42);
        int hot = ocg_draw_in_rect(g_todo_new_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, g_todo_new_btn, OCG_R_CONTROL, hot ? OCG_COL_ACCENT_DIM : OCG_COL_ACCENT);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, nl, ocg_draw_ui(), ocg_draw_rf(g_todo_new_btn.left, g_todo_new_btn.top + 1, g_todo_new_btn.right, g_todo_new_btn.bottom), OCG_COL_ON_ACCENT);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        ocg_draw_control("todo.new", nl, g_todo_new_btn);
        body.top += 52;
    }
    /* My reminders, for me and for others (REQ-283), above the lists. */
    if (!g_later_chan) body.top = ocg_reminders_draw_section(rt, m, body.left, body.right, body.top);
    /* The rows: saved messages (in this conversation, when one is chosen) and,
     * in the whole view, my to-dos; open, then done. */
    static todo_row open_rows[OCW_MAX_SAVED + OCW_TODO_OPEN_MAX + 200], done_rows[OCW_MAX_SAVED + OCW_TODO_OPEN_MAX + 200];
    size_t n_open = 0, n_done = 0;
    for (size_t i = 0; i < m->n_saved; i++) {
        const oca_saved_view *sv = &m->saved[i];
        if (g_later_chan && sv->channel_id != g_later_chan) continue;
        if (sv->done_at) done_rows[n_done++] = (todo_row){ 0, i, sv->done_at };
        else             open_rows[n_open++] = (todo_row){ 0, i, sv->saved_at };
    }
    for (size_t i = 0; !g_later_chan && i < m->n_tasks; i++) {
        const oca_task_view *t = &m->tasks[i];
        if (t->done_at) done_rows[n_done++] = (todo_row){ 1, i, t->done_at };
        else            open_rows[n_open++] = (todo_row){ 1, i, t->due_at ? (t->due_at | (1ull << 63)) : t->created_at };
    }
    qsort(open_rows, n_open, sizeof *open_rows, open_order);
    qsort(done_rows, n_done, sizeof *done_rows, done_order);
    if (!n_open && !n_done) {
        ocg_draw_overlay_empty(rt, body, g_later_chan ? "Nothing saved in this conversation."
                                                      : "Nothing to do. Save a message with \u22EF \u2192 Save for later, or add a to-do.");
        return;
    }
    float rowh = OCG_UIS(56.0f), secth = OCG_UIS(30.0f);
    ocg_draw_ovl_use(OCG_OVL_LATER);
    float y = ocg_draw_ovl_begin(rt, body, (float)(n_open + n_done) * rowh + 2 * secth + 16);
    for (int part = 0; part < 2; part++) {
        todo_row *rows = part ? done_rows : open_rows;
        size_t n = part ? n_done : n_open;
        char sect[32];
        snprintf(sect, sizeof sect, "%s \u00B7 %zu", part ? "DONE" : "OPEN", n);
        if (y + secth >= body.top && y <= body.bottom)
            ocg_draw_text(rt, sect, ocg_draw_meta(), ocg_draw_rf(body.left + 24, y + 8, body.right - 20, y + 26), OCG_COL_FAINT);
        y += secth;
        for (size_t k = 0; k < n; k++) {
            if (y + rowh < body.top) { y += rowh; continue; }
            if (y > body.bottom) break;
            ocg_rectf row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + 52);
            ocg_rectf chk = ocg_draw_rf(row.left + 12, y + 10, row.left + 12 + OCG_UIS(18), y + 10 + OCG_UIS(18));
            char aid[64], an[200];
            if (!rows[k].task) {
                const oca_saved_view *sv = &m->saved[rows[k].ix];
                if (ocg_activity_listrow_hover() == sv->message_id) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);
                draw_check(rt, chk, sv->done_at != 0);
                const char *who = oca_model_user_name((oca_model *)m, sv->author_id);
                const oca_channel *ch = oca_model_channel((oca_model *)m, sv->channel_id);
                char head[220], when[24];
                ocg_ui_rel_time(sv->saved_at, when, sizeof when);
                snprintf(head, sizeof head, "%s%s%s \u00B7 saved %s", (who && who[0]) ? who : "someone",
                         (ch && ch->name && ch->name[0]) ? " in #" : "", (ch && ch->name && ch->name[0]) ? ch->name : "", when);
                ocg_draw_text(rt, head, ocg_draw_ui(), ocg_draw_rf(row.left + 40, y + 4, row.right - 190, y + 24),
                              sv->done_at ? OCG_COL_MUTED : OCG_COL_TEXT);
                char prev[200];
                if (sv->body && sv->body[0]) oca_model_line(m, sv->author_id, NULL, sv->action, sv->body, prev, sizeof prev);
                else if (sv->attach_name[0]) snprintf(prev, sizeof prev, "\U0001F4CE %s", sv->attach_name);
                else prev[0] = '\0';
                ocg_draw_text(rt, prev, ocg_draw_meta(), ocg_draw_rf(row.left + 40, y + 24, row.right - 190, y + 46), OCG_COL_FAINT);
                float rw0 = row_button(rt, row.right - 16, y, "Remove", 0);
                ocg_rectf rm = ocg_draw_rf(row.right - 16 - rw0, y + 14, row.right - 16, y + 38);
                /* Its reminder (REQ-283): when, or the offer of one. */
                char rlbl[48] = "Remind me";
                if (sv->remind_at) when_text(sv->remind_at, rlbl, sizeof rlbl);
                float rw = ocg_draw_text_width(rlbl, ocg_draw_meta()) + 36;
                ocg_rectf rr = ocg_draw_rf(rm.left - 8 - rw, y + 14, rm.left - 8, y + 38);
                ocg_draw_stroke_round(rt, rr, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_lucide(rt, OCP_ICON_BELL, ocg_draw_rf(rr.left + 8, y + 19, rr.left + 22, y + 33), sv->remind_at ? OCG_COL_ACCENT : OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, rlbl, ocg_draw_meta(), ocg_draw_rf(rr.left + 18, rr.top, rr.right, rr.bottom), sv->remind_at ? OCG_COL_TEXT : OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                snprintf(aid, sizeof aid, "later.%llu", (unsigned long long)sv->message_id);
                snprintf(an, sizeof an, "Saved message in %s%s: go to it", ch && ch->kind != OCW_CHANNEL_KIND_DM ? "#" : "",
                         ch && ch->name ? ch->name : "a conversation");
                ocg_draw_control(aid, an, row);
                snprintf(aid, sizeof aid, "later.%llu.check", (unsigned long long)sv->message_id);
                ocg_draw_control(aid, sv->done_at ? "Done: mark not done" : "Mark done", chk);
                snprintf(aid, sizeof aid, "later.%llu.remind", (unsigned long long)sv->message_id);
                snprintf(an, sizeof an, sv->remind_at ? "Reminder %s" : "%s", rlbl);
                ocg_draw_control(aid, an, rr);
                snprintf(aid, sizeof aid, "later.%llu.remove", (unsigned long long)sv->message_id);
                ocg_draw_control(aid, "Remove from Later", rm);
                todo_hit_add(chk, OCG_TODO_HIT_CHECK, 0, sv->message_id, sv->channel_id, sv->done_at != 0);
                if (g_n_remhits < (int)(sizeof g_remhits / sizeof g_remhits[0]))
                    g_remhits[g_n_remhits++] = (ocg_remhits){ rr, sv->message_id, sv->channel_id, sv->remind_at };
                if (ocg_activity_n_listrows() < OCG_ACTIVITY_LISTROWS_MAX) {
                    ocg_activity_listrows()[ocg_activity_n_listrows()].row = row;
                    ocg_activity_listrows()[ocg_activity_n_listrows()].act = rm;
                    ocg_activity_listrows()[ocg_activity_n_listrows()].mid = sv->message_id;
                    ocg_activity_listrows()[ocg_activity_n_listrows()].cid = sv->channel_id;
                    ocg_activity_n_listrows_set(ocg_activity_n_listrows() + 1);
                }
            } else {
                const oca_task_view *t = &m->tasks[rows[k].ix];
                draw_check(rt, chk, t->done_at != 0);
                ocg_draw_text(rt, t->text, ocg_draw_ui(), ocg_draw_rf(row.left + 40, y + 4, row.right - 190, y + 24),
                              t->done_at ? OCG_COL_MUTED : OCG_COL_TEXT);
                char sub[160] = "", dt[40];
                if (t->due_at) { when_text(t->due_at, dt, sizeof dt); snprintf(sub, sizeof sub, "Due %s", dt); }
                if (t->remind_at) {
                    when_text(t->remind_at, dt, sizeof dt);
                    size_t at = strlen(sub);
                    snprintf(sub + at, sizeof sub - at, "%sReminder %s", at ? " \u00B7 " : "", dt);
                }
                if (!sub[0]) snprintf(sub, sizeof sub, "To-do");
                ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(row.left + 40, y + 24, row.right - 190, y + 46),
                              t->due_at && !t->done_at && t->due_at < (uint64_t)ocs_clock_wall_ms() ? OCG_COL_DANGER : OCG_COL_FAINT);
                float dw = row_button(rt, row.right - 16, y, "Delete", 0);
                ocg_rectf del = ocg_draw_rf(row.right - 16 - dw, y + 14, row.right - 16, y + 38);
                float ew = row_button(rt, del.left - 8, y, "Edit", 1);
                ocg_rectf ed = ocg_draw_rf(del.left - 8 - ew, y + 14, del.left - 8, y + 38);
                snprintf(aid, sizeof aid, "todo.%llu", (unsigned long long)t->id);
                snprintf(an, sizeof an, "%s%s", t->text, t->done_at ? ", done" : "");
                ocg_draw_control(aid, an, ocg_draw_rf(row.left + 40, y + 4, ed.left - 8, y + 46));
                snprintf(aid, sizeof aid, "todo.%llu.check", (unsigned long long)t->id);
                ocg_draw_control(aid, t->done_at ? "Done: mark not done" : "Mark done", chk);
                snprintf(aid, sizeof aid, "todo.%llu.edit", (unsigned long long)t->id);
                ocg_draw_control(aid, "Edit", ed);
                snprintf(aid, sizeof aid, "todo.%llu.delete", (unsigned long long)t->id);
                ocg_draw_control(aid, "Delete", del);
                todo_hit_add(chk, OCG_TODO_HIT_CHECK, 1, t->id, 0, t->done_at != 0);
                todo_hit_add(ed, OCG_TODO_HIT_EDIT, 1, t->id, 0, t->done_at != 0);
                todo_hit_add(del, OCG_TODO_HIT_DELETE, 1, t->id, 0, t->done_at != 0);
            }
            y += rowh;
        }
    }
    ocg_draw_ovl_end(rt, body);
}

const ocg_todo_hit *ocg_thread_todo_hits(void) { return g_todo_hits; }
int ocg_thread_n_todo_hits(void) { return g_n_todo_hits; }
ocg_rectf ocg_thread_todo_new_btn(void) { return g_todo_new_btn; }

void ocg_thread_draw_stub_view(ocg_gfx *rt, ocg_rectf reg,
                           const char *title, const char *sub) {
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top, reg.right, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_HEADER);
    ocg_draw_text(rt, title, ocg_draw_display(), ocg_draw_rf(reg.left + 20, reg.top, reg.right - 20, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_TEXT);
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top + OCG_EMOJI_HEADER_H - 1, reg.right, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_BORDER);
    float cy = (reg.top + OCG_EMOJI_HEADER_H + reg.bottom) / 2;
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, sub, ocg_draw_ui(), ocg_draw_rf(reg.left, cy - 12, reg.right, cy + 14), OCG_COL_MUTED);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
}

void ocg_thread_menu_run(ocg_window *hwnd, int cmd) {
    (void)hwnd;
    uint64_t root = ocg_menu_target(), cid = ocg_menu_target2();
    g_menu_root = 0;
    if (!root) return;
    switch (cmd) {
    case 700: oca_client_thread_follow(ocg_ui_client(), cid, root, 0); break;
    case 701: oca_client_mark_thread_read(ocg_ui_client(), root, 0); break;
    default: break;
    }
}

void ocg_thread_poll_voters_open(uint64_t mid) {
    if (!ocg_ui_client() || !mid) return;
    oca_client_list_poll_voters(ocg_ui_client(), ocg_ui_msg_channel_of(mid), mid);
    ocg_ui_rp_push(OCG_RP_VOTERS);
}

void ocg_thread_draw_pinlist(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    /* No overlay header: the tab strip above already says where you are, and
     * two titles stacked read as a bug. */
    ocg_rectf body = reg;
    g_n_pinrows = 0;
    if (m->pinlist_loading) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    if (m->n_pins == 0) {
        ocg_draw_overlay_empty(rt, body,
                      "Nothing pinned yet. Pin a message from its \u22EF menu.");
        return;
    }
    float y = body.top + 8;
    for (size_t i = 0; i < m->n_pins && y < body.bottom; i++) {
        const oca_pinned_row *pr = &m->pins[i];
        float rh = OCG_UIS(58);
        ocg_rectf row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + rh - 6);
        if (g_hover_pinrow == pr->message_id) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);

        const char *who = oca_model_user_name((oca_model *)m, pr->author_id);
        char head[192];
        char when[24] = "";
        if (pr->server_time) {
            time_t t = (time_t)(pr->server_time / 1000);
            struct tm tv;
            if (ocs_localtime_r(&t, &tv))
                strftime(when, sizeof when, ocg_ui_pref_time24() ? "%H:%M" : "%I:%M %p", &tv);
        }
        snprintf(head, sizeof head, "%s  %s", (who && who[0]) ? who : "user", when);
        ocg_draw_text(rt, head, ocg_draw_title(), ocg_draw_rf(row.left + 10, y + 4, row.right - 90, y + 24), OCG_COL_TEXT);
        /* An attachment-only message has no body; naming the file is the only
         * thing that makes such a row mean anything. */
        char prev[256];
        if (pr->body && pr->body[0]) oca_model_line(m, pr->author_id, NULL, pr->action, pr->body, prev, sizeof prev);
        else if (pr->attach_name[0]) snprintf(prev, sizeof prev, "\U0001F4CE %s", pr->attach_name);
        else                         snprintf(prev, sizeof prev, "%s", "");
        ocg_draw_text(rt, prev, ocg_draw_ui(),
                  ocg_draw_rf(row.left + 10, y + 24, row.right - 90, y + 46), OCG_COL_MUTED);

        /* Who pinned it, on the same line as the unpin — the attribution and
         * the action that undoes it belong together. */
        const char *pby = oca_model_user_name((oca_model *)m, pr->pinned_by);
        if (pby && pby[0]) {
            char lbl[96];
            snprintf(lbl, sizeof lbl, "pinned by %s", pby);
            ocg_draw_meta()->align = ST_ALIGN_RIGHT;
            ocg_draw_text(rt, lbl, ocg_draw_meta(),
                      ocg_draw_baseline_align(ocg_draw_rf(row.left + 10, y + 4, row.right - 90, y + 24),
                                     ocg_draw_title(), ocg_draw_meta(), row.left, row.right - 12),
                      OCG_COL_FAINT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        }
        ocg_rectf un = ocg_draw_rf(row.right - 74, y + 24, row.right - 12, y + 46);
        ocg_draw_stroke_round(rt, un, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Unpin", ocg_draw_meta(), un, OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;

        {   /* The pin and its Unpin, as controls (REQ-290). */
            char aid[64];
            snprintf(aid, sizeof aid, "pins.%llu", (unsigned long long)pr->message_id);
            ocg_draw_control(aid, "Pinned message: go to it", row);
            snprintf(aid, sizeof aid, "pins.%llu.unpin", (unsigned long long)pr->message_id);
            ocg_draw_control(aid, "Unpin", un);
        }
        if (g_n_pinrows < (int)(sizeof g_pinrows / sizeof g_pinrows[0])) {
            g_pinrows[g_n_pinrows].row   = row;
            g_pinrows[g_n_pinrows].unpin = un;
            g_pinrows[g_n_pinrows].mid   = pr->message_id;
            g_n_pinrows++;
        }
        y += rh;
    }
}

void ocg_thread_draw_voters_list(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    uint64_t mid = m->voterlist_message;
    const oca_poll_view *p = oca_model_poll(m, ocg_ui_msg_channel_of(mid), mid);
    if (!p) {
        ocg_draw_text(rt, "This poll is no longer here.", ocg_draw_meta(),
                  ocg_draw_rf(reg.left + 16, reg.top + 8, reg.right - 12, reg.top + 30), OCG_COL_FAINT);
        return;
    }
    float y = reg.top + 6;
    for (uint8_t i = 0; i < p->n_options && y < reg.bottom; i++) {
        char head[OCW_POLL_OPTION_MAX + 24];
        snprintf(head, sizeof head, "%s \xC2\xB7 %u", p->labels[i], (unsigned)p->counts[i]);
        ocg_draw_text(rt, head, ocg_draw_ui_b(), ocg_draw_rf(reg.left + 14, y, reg.right - 12, y + OCG_ROW_H), OCG_COL_TEXT);
        y += OCG_ROW_H;
        int any = 0;
        for (size_t k = 0; k < m->n_voters && y < reg.bottom; k++) {
            if (m->voters[k].option != i) continue;
            const char *nm = oca_model_user_name(m, m->voters[k].user_id);
            ocg_draw_text(rt, (nm && nm[0]) ? nm : "user", ocg_draw_ui(),
                      ocg_draw_rf(reg.left + 28, y, reg.right - 12, y + OCG_ROW_H), OCG_COL_TEXT);
            y += OCG_ROW_H;
            any = 1;
        }
        if (!any) {
            ocg_draw_text(rt, "Nobody yet", ocg_draw_meta(), ocg_draw_rf(reg.left + 28, y, reg.right - 12, y + OCG_ROW_H), OCG_COL_FAINT);
            y += OCG_ROW_H;
        }
        y += 6;
    }
}

void ocg_thread_draw_thread(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = ocg_draw_pane_header(rt, reg, "Thread");
    /* Jump to a date in this thread, beside the close: the same choices the
     * conversation's menu offers, asked of the thread's replies. */
    g_thr_date_btn = ocg_draw_rf(reg.right - 72, reg.top + 5, reg.right - 48, reg.top + 29);
    {
        int hot = ocg_draw_in_rect(g_thr_date_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hot) ocg_draw_fill_round(rt, g_thr_date_btn, OCG_R_CONTROL, OCG_COL_HOVER);
        float ic = OCG_UIS(16.0f), cx = (g_thr_date_btn.left + g_thr_date_btn.right) / 2,
              cy = (g_thr_date_btn.top + g_thr_date_btn.bottom) / 2;
        ocg_draw_lucide(rt, OCP_ICON_CALENDAR, ocg_draw_rf(cx - ic / 2, cy - ic / 2, cx + ic / 2, cy + ic / 2),
                    hot ? OCG_COL_TEXT : OCG_COL_MUTED);
    }
    /* A call from this thread, beside it: its card stays here (REQ-304). */
    g_thr_call_btn = ocg_draw_rf(reg.right - 100, reg.top + 5, reg.right - 76, reg.top + 29);
    {
        int hot = ocg_draw_in_rect(g_thr_call_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hot) ocg_draw_fill_round(rt, g_thr_call_btn, OCG_R_CONTROL, OCG_COL_HOVER);
        float ic = OCG_UIS(16.0f), cx = (g_thr_call_btn.left + g_thr_call_btn.right) / 2,
              cy = (g_thr_call_btn.top + g_thr_call_btn.bottom) / 2;
        ocg_draw_lucide(rt, OCP_ICON_PHONE, ocg_draw_rf(cx - ic / 2, cy - ic / 2, cx + ic / 2, cy + ic / 2),
                    hot ? OCG_COL_TEXT : OCG_COL_MUTED);
    }
    const oca_channel *pc = oca_model_channel((oca_model *)m, m->thread_channel);
    /* Summarize this thread (REQ-310): beside the call, only where the
     * daemon summarizes and the conversation is not encrypted. */
    if (oca_model_summarize_available(m) && pc && !pc->e2e && m->n_thread_msgs) {
        g_thr_sum_btn = ocg_draw_rf(g_thr_call_btn.left - 28, reg.top + 5, g_thr_call_btn.left - 4, reg.top + 29);
        int hot = ocg_draw_in_rect(g_thr_sum_btn, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        if (hot) ocg_draw_fill_round(rt, g_thr_sum_btn, OCG_R_CONTROL, OCG_COL_HOVER);
        float ic = OCG_UIS(16.0f), cx = (g_thr_sum_btn.left + g_thr_sum_btn.right) / 2,
              cy = (g_thr_sum_btn.top + g_thr_sum_btn.bottom) / 2;
        ocg_draw_lucide(rt, OCP_ICON_SPARKLES, ocg_draw_rf(cx - ic / 2, cy - ic / 2, cx + ic / 2, cy + ic / 2),
                        hot ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_control("thread.summarize", "Summarize thread", g_thr_sum_btn);
    } else g_thr_sum_btn = ocg_draw_rf(0, 0, 0, 0);
    const oca_msg *parent = ocg_ui_find_msg(pc, m->thread_parent);
    float top = body.top + 6;
    if (parent) {
        float pad = 20.0f, x0 = body.left + pad;
        float cw = (body.right - pad) - (x0 + OCG_AVA + 12); if (cw < 80) cw = 80;
        ocg_mlay_ent *pl = NULL;
        float ph = ocg_msgtext_msg_height(parent, cw, 0, 0, &pl);   /* a thread parent stands alone */
        if (ph > 120) ph = 120;
        ocg_rectf pband = ocg_draw_rf(body.left, top, body.right, top + ph);
        ocg_gfx_clip_push(rt, ocg_draw_gr(pband));
        /* Landed on by Jump to date: lit as a reply landed on is. */
        float lit = ocg_msgtext_thr_root_land(parent->message_id);
        if (lit > 0) ocg_gfx_fill(rt, ocg_draw_gr(pband), OCG_COL_NOTICE, lit * 0.30f);
        ocg_msgtext_tab_clip_set(pband); ocg_msgtext_tab_thr_set(1);
        ocg_msgtext_draw_message(rt, m, parent, pl, x0, top, cw, 0);
        ocg_gfx_clip_pop(rt);
        top += ph + 4;
    }
    char rc[240];
    snprintf(rc, sizeof rc, "%zu %s", m->n_thread_msgs, m->n_thread_msgs == 1 ? "reply" : "replies");
    {   /* Who is typing a reply in THIS thread (REQ-121), beside the count. */
        uint64_t who[4];
        size_t nt = oca_model_typing(m, m->thread_channel, m->thread_parent, m->user_id, who, 4);
        size_t at = strlen(rc);
        if (nt == 1) {
            const char *n1 = oca_model_user_name(m, who[0]);
            snprintf(rc + at, sizeof rc - at, "  ·  %s is typing…", (n1 && n1[0]) ? n1 : "someone");
        } else if (nt == 2) {
            const char *n1 = oca_model_user_name(m, who[0]), *n2 = oca_model_user_name(m, who[1]);
            snprintf(rc + at, sizeof rc - at, "  ·  %s and %s are typing…",
                     (n1 && n1[0]) ? n1 : "someone", (n2 && n2[0]) ? n2 : "someone");
        } else if (nt > 2) {
            snprintf(rc + at, sizeof rc - at, "  ·  several people are typing…");
        }
    }
    ocg_draw_fill(rt, ocg_draw_rf(body.left, top, body.right, top + 1), OCG_COL_BORDER);
    ocg_draw_text(rt, rc, ocg_draw_meta(), ocg_draw_rf(body.left + 20, top + 2, body.right - 16, top + 22), OCG_COL_FAINT);
    ocg_rectf replies = ocg_draw_rf(body.left, top + 24, body.right, body.bottom);
    if (m->n_thread_msgs == 0) {
        ocg_msgtext_thr_scroll_set(0);       /* nothing to scroll: the first reply comes in at the newest */
        ocg_draw_overlay_empty(rt, replies, "No replies yet: reply below.");
    }
    else ocg_msgtext_draw_msglist(rt, m, m->thread_msgs, m->n_thread_msgs, replies, OCG_MSGLIST_THREAD);
}

/* This component's state, as the other components reach it. */
const ocg_rectf *ocg_thread_dtab_hit(void) { return g_dtab_hit; }
ocg_rectf ocg_thread_dnew_btn(void) { return g_dnew_btn; }
uint64_t ocg_thread_later_chan(void) { return g_later_chan; }
void     ocg_thread_later_chan_set(uint64_t cid) { g_later_chan = cid; }
ocg_rectf ocg_thread_thr_sum_btn(void) { return g_thr_sum_btn; }
ocg_rectf ocg_thread_thr_date_btn(void) { return g_thr_date_btn; }
ocg_rectf ocg_thread_thr_call_btn(void) { return g_thr_call_btn; }
const ocg_remhits *ocg_thread_remhits(void) { return g_remhits; }
int ocg_thread_n_remhits(void) { return g_n_remhits; }
int  ocg_thread_threads_unread(void) { return g_threads_unread; }
void ocg_thread_threads_unread_set(int on) { g_threads_unread = on; }
ocg_rectf ocg_thread_threads_unread_btn(void) { return g_threads_unread_btn; }
const ocg_rectf *ocg_thread_follow_hit(void) { return g_follow_hit; }
void ocg_thread_menu_root_set(uint64_t root) { g_menu_root = root; }
int  ocg_thread_dtab(void) { return g_dtab; }
void ocg_thread_dtab_set(int tab) { g_dtab = tab; }
const ocg_pinrows *ocg_thread_pinrows(void) { return g_pinrows; }
int ocg_thread_n_pinrows(void) { return g_n_pinrows; }
uint64_t ocg_thread_hover_pinrow(void) { return g_hover_pinrow; }
void     ocg_thread_hover_pinrow_set(uint64_t mid) { g_hover_pinrow = mid; }
