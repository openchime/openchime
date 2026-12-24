/* The message menu: copy, edit, delete, reminders, download and export, and
 * the keyboard's route to it. */

#include "ocg/summary.h"
#include "ocg/files.h"
#include "ocg/messagemenu.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/palette.h"
#include "ocg/reactions.h"
#include "ocg/reminders.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"
#include "ocg/transcript.h"
#include "ocg/ui.h"

#define mi_emojirow()          ocg_menu_mi_add(OCG_MK_EMOJIROW, 0, NULL, 0)

/* The pointer's shape last set (cursor_want), so it is set only on change.
 * -1 before any. */
static int g_cursor_kind = -1;

static ocg_undo_delete g_undo_delete;

/* Which table the open message menu's Copy table copies: the one it was
 * opened on, else the first. */
static int g_menu_tab;

static uint64_t g_mention_add[9];

static int      g_n_mention_add;

static uint64_t g_mention_cid;

void ocg_messagemenu_msg_open_cut(uint64_t mid, int kind) {
    if (kind == 1 && ocg_ui_client()) oca_client_set_collapsed(ocg_ui_client(), mid, 0);
    ocg_msgtext_msg_expand(mid, 1);
    ocg_ui_invalidate();
}

/* The tables in a message's body (offsets past its lead), up to `max`. */
static int msg_tables(const oca_msg *msg, oct_rt_table *out, int max) {
    if (!msg || msg->deleted || !msg->body) return 0;
    const char *b = ocg_msgtext_body_text(msg);
    size_t blen = strlen(b), lead = ocg_msgtext_body_lead(msg);
    if (lead > blen) lead = blen;
    if (!memchr(b + lead, '|', blen - lead)) return 0;
    size_t n = oct_rt_tables(b + lead, blen - lead, out, out ? (size_t)max : 0);
    int nt = (int)(n > (size_t)max && out ? (size_t)max : n);
    /* The same tables the transcript draws, numbered as it numbers them. */
    size_t ns = out ? oct_rt_spoilers(b + lead, blen - lead, NULL, 0) : 0;
    oct_rt_spoiler *sv = ns ? malloc(ns * sizeof *sv) : NULL;
    if (ns && !sv) return 0;                 /* no table is known not to be under a cover */
    if (sv) {
        ns = oct_rt_spoilers(b + lead, blen - lead, sv, ns);
        nt = ocg_msgtext_tables_uncovered(msg->message_id, sv, ns, out, nt);
        free(sv);
    }
    return nt;
}

/* Table `idx` of `msg` as TSV, rows on CRLF as a Windows paste target expects;
 * heap, NULL when there is no such table. Every row, not only the rows the
 * transcript lays out. */
static char *table_tsv(const oca_msg *msg, int idx) {
    oct_rt_table rts[32];
    int nt = msg_tables(msg, rts, 32);
    if (idx < 0 || idx >= nt) return NULL;
    const char *b = ocg_msgtext_body_text(msg);
    size_t blen = strlen(b), lead = ocg_msgtext_body_lead(msg);
    if (lead > blen) lead = blen;
    const oct_rt_table *t = &rts[idx];
    size_t cap = 2 * t->len + 4 * ((size_t)t->rows + 1) * t->cols + 16, o = 0;
    char *out = malloc(cap), *cell = malloc(t->len + 1);
    if (!out || !cell) { free(out); free(cell); return NULL; }
    /* What the table covers stays covered in what is copied. */
    size_t nsv = oct_rt_spoilers(b + lead, blen - lead, NULL, 0), svi = 0;
    oct_rt_spoiler *sv = nsv ? malloc(nsv * sizeof *sv) : NULL;
    ocg_mcspl *cov = nsv ? malloc(nsv * sizeof *cov) : NULL;
    if (nsv && (!sv || !cov)) { free(sv); free(cov); free(out); free(cell); return NULL; }
    if (nsv) nsv = oct_rt_spoilers(b + lead, blen - lead, sv, nsv);
    oct_rt_rowit it;
    oct_rt_cell cells[OCT_RT_TABLE_MAX_COLS];
    uint32_t row;
    int first = 1;
    oct_rt_rows_begin(&it, b + lead, blen - lead, t);
    while (oct_rt_row_next(&it, cells, &row)) {
        if (row == 0 && !t->header) continue;      /* an empty header is no row */
        if (!first) { out[o++] = '\r'; out[o++] = '\n'; }
        first = 0;
        for (uint8_t c = 0; c < t->cols; c++) {
            int ncov = 0;
            while (svi < nsv && sv[svi].start < cells[c].start) svi++;
            for (; svi < nsv && sv[svi].start < cells[c].start + cells[c].len; svi++, ncov++) {
                memset(&cov[ncov], 0, sizeof cov[ncov]);
                cov[ncov].shown = ocg_msgtext_spoiler_shown(msg->message_id, (int)svi);
                cov[ncov].start = sv[svi].start - cells[c].start;
                cov[ncov].len = sv[svi].len;
            }
            size_t n = ocg_msgtext_tcell_plain(b + lead, cells[c].start, cells[c].len, cov, ncov, cell, t->len + 1);
            int quote = strpbrk(cell, "\t\r\n\"") != NULL;
            if (c) out[o++] = '\t';
            if (quote) out[o++] = '"';
            for (size_t k = 0; k < n; k++) {
                if (cell[k] == '"') out[o++] = '"';
                out[o++] = cell[k];
            }
            if (quote) out[o++] = '"';
        }
    }
    out[o] = '\0';
    free(cell);
    free(sv);
    free(cov);
    return out;
}

/* Does "Show spoilers" change anything on the screen for `msg`? Not for a spoiler
 * in a cell past a grid's columns, which the grid never draws. */
static int msg_spoilers_to_show(const oca_msg *msg) {
    const char *b = ocg_msgtext_body_text(msg);
    size_t blen = strlen(b), lead = ocg_msgtext_body_lead(msg);
    if (lead > blen) lead = blen;
    size_t n = oct_rt_spoilers(b + lead, blen - lead, NULL, 0);
    if (!n) return 0;
    oct_rt_spoiler *sv = malloc(n * sizeof *sv);
    if (!sv) return 1;
    oct_rt_spoilers(b + lead, blen - lead, sv, n);
    oct_rt_table rts[OCG_MTAB_MAX];
    int nt = msg_tables(msg, rts, OCG_MTAB_MAX), any = 0;
    for (size_t k = 0; k < n && !any; k++)
        any = !sv[k].extra || !ocg_msgtext_in_tables(rts, nt, sv[k].start);
    free(sv);
    return any;
}

/* Copy table `idx` of `msg`. Returns 1 when something was copied. */
static int copy_table(ocg_window *hwnd, const oca_msg *msg, int idx) {
    char *tsv = table_tsv(msg, idx);
    if (!tsv) return 0;
    ocg_ui_copy_to_clipboard(hwnd, tsv);
    free(tsv);
    ocg_feedback_confirm("Table copied.");
    return 1;
}

void ocg_messagemenu_downloads_tick(const oca_model *m) {
    if (!m) return;
    for (int i = 0; i < 8; i++) {
        if (!ocg_draw_dl()[i].tag) continue;
        for (int k = 0; k < OCA_MODEL_XFERS; k++)
            if (m->xfers[k].tag == ocg_draw_dl()[i].tag && m->xfers[k].phase) {
                if (m->xfers[k].phase == 1) ocg_plat_file_saved(ocg_draw_dl()[i].path);
                /* An export the daemon refused or could not make says why. */
                else if (ocg_draw_dl()[i].tag & (1ull << 63))
                    ocg_feedback_failed(m->status[0] ? m->status : OCA_EXPORT_UNAVAILABLE_TEXT);
                ocg_draw_dl()[i].tag = 0;
                break;
            }
    }
}

void ocg_messagemenu_show_msg_menu(ocg_window *hwnd, const oca_model *m, uint64_t mid, float cx, float cy) {
    (void)hwnd;
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    const oca_msg *msg = ocg_ui_find_msg(c, mid);
    /* A thread reply is not in the channel's message list, so look there too —
     * otherwise the menu simply never appeared for replies. */
    int is_reply = 0;
    uint64_t chan = ocg_ui_sel();
    if (!msg && m->thread_open) {
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == mid) {
                msg = &m->thread_msgs[i]; is_reply = 1; chan = m->thread_channel; break;
            }
    }
    if (!msg) return;

    ocg_menu_n_mi_set(0);
    int locked = ocg_ui_conv_e2e_locked();   /* an ended encrypted DM stands as it is */
    if (ocg_menu_n_quick() > 0 && !locked) { mi_emojirow(); OCG_MI_ITEM(7, "More reactions"); OCG_MI_SEP(); }
    for (int i = 0; i < msg->n_attach; i++) {
        char lbl[200];
        snprintf(lbl, sizeof lbl, "Download %s", msg->attach[i].filename);
        /* A reclaimed blob cannot be downloaded (REQ-215), and a dead entry is worse
         * than none — the native menu greyed it; we omit it and say why. */
        if (msg->attach[i].reclaimed) snprintf(lbl, sizeof lbl, "%s (no longer stored)",
                                               msg->attach[i].filename);
        OCG_MI_ITEM(msg->attach[i].reclaimed ? 0 : 30 + i, lbl);
        /* A video message's playable copy (ARCH-135), when the daemon makes one. */
        if (msg->attach[i].media_kind == OCW_MEDIA_VIDEO_MESSAGE && !msg->attach[i].reclaimed &&
            oca_model_export_available(m)) {
            snprintf(lbl, sizeof lbl, "Save compatible copy of %s", msg->attach[i].filename);
            OCG_MI_ITEM(50 + i, lbl);
        }
        /* A text file's summary (REQ-310), where summaries are on. */
        if (!msg->attach[i].reclaimed && oca_model_summarize_available(m) && !locked &&
            (msg->attach[i].media_kind == OCW_MEDIA_SNIPPET || !strncmp(msg->attach[i].mime, "text/", 5)) &&
            msg->attach[i].size <= OCW_SUM_FILE_MAX) {
            snprintf(lbl, sizeof lbl, "Summarize %s", msg->attach[i].filename);
            OCG_MI_ITEM(70 + i, lbl);
        }
    }
    if (msg->n_attach) OCG_MI_SEP();
    /* No nested threads (REQ-060), so a reply offers no thread item. */
    if (!msg->deleted && !is_reply && !(locked && !msg->reply_count))
        OCG_MI_ITEM(100, (msg->reply_count || msg->parent_id) ? "Open thread" : "Reply in thread");
    if (msg->n_reactions) OCG_MI_ITEM(102, "Who reacted");
    /* A pin belongs to the channel, so this reads the same for everyone — anyone
     * may unpin, including someone else's pin (ARCH-90). */
    /* An encrypted DM's text is for its two devices: it is not pinned, saved or
     * forwarded through the server, nor linked to (PRIVATE-DM.md). */
    int e2e = c && c->e2e;
    if (!msg->deleted && !e2e) OCG_MI_ITEM(103, msg->pinned ? "Unpin from channel" : "Pin to channel");
    /* "Unread from here" rather than "mark unread": it names what actually happens —
     * the read cursor moves to just BEFORE this message, so this one and everything
     * after it are unread (REQ-235). */
    OCG_MI_ITEM(107, "Unread from here");
    if (!e2e) {
        OCG_MI_ITEM(106, "Forward");
        OCG_MI_ITEM(105, "Copy link");
        OCG_MI_ITEM(104, "Save for later");
        /* Reminders (REQ-283): on a saved message, which this saves. */
        if (!msg->deleted) OCG_MI_ITEM(114, (msg->saved && msg->remind_at) ? "Reminder\xE2\x80\xA6" : "Remind me\xE2\x80\xA6");
        if (!msg->deleted) OCG_MI_ITEM(124, "Remind someone\xE2\x80\xA6");   /* another person or a channel (REQ-283) */
    }
    OCG_MI_ITEM(20,  "Copy text");
    /* The body as stored, unrendered: anyone's message, not a deleted one. */
    if (!msg->deleted) OCG_MI_ITEM(123, "View source");
    /* Spoilers (MARKDOWN.md §1d), from the keyboard: Ctrl+Up to the message,
     * Shift+F10, and Enter on this reveals them all, or covers them again. */
    if (!msg->deleted && msg->body) {
        if (msg_spoilers_to_show(msg)) OCG_MI_ITEM(110, ocg_msgtext_spoiler_shown(mid, 0) ? "Hide spoilers" : "Show spoilers");
    }
    /* Folding (CLIENT.md "Long messages"): Collapse puts it away on every
     * device; Expand opens a folded or a long one. */
    if (!msg->deleted && ocg_msgtext_msg_has_body(msg)) {
        int cut_long = 0;
        for (int i = 0; i < ocg_msgtext_n_morehits(); i++)
            if (ocg_msgtext_morehits()[i].mid == mid && ocg_msgtext_morehits()[i].kind != OCG_MORE_EDITED) cut_long = 1;
        if (msg->collapsed || cut_long) OCG_MI_ITEM(111, "Expand");
        else                            OCG_MI_ITEM(112, "Collapse");
    }
    if (msg_tables(msg, NULL, 0) > 0) {
        g_menu_tab = 0;
        for (int i = 0; i < ocg_msgtext_n_tabhits(); i++)
            if (ocg_msgtext_tabhits()[i].mid == mid && ocg_draw_in_rect(ocg_msgtext_tabhits()[i].vis, (int)cx, (int)cy))
                g_menu_tab = ocg_msgtext_tabhits()[i].idx;
        OCG_MI_ITEM(109, "Copy table");
    }
    int own = (msg->author_id == m->user_id);
    /* Mute the author, for me alone: someone else, never the workspace itself. */
    if (!own && msg->author_id && !oca_model_is_workspace_sender(m, msg->author_id)) {
        char lbl[120];
        const char *an = oca_model_user_name((oca_model *)m, msg->author_id);
        snprintf(lbl, sizeof lbl, "%s %s", oca_model_is_muted_user(m, msg->author_id) ? "Unmute" : "Mute",
                 an && an[0] ? an : "this person");
        OCG_MI_ITEM(121, lbl);
    }
    /* Block the author, for me alone: someone else, never the workspace itself. */
    if (!own && msg->author_id && !oca_model_is_workspace_sender(m, msg->author_id)) {
        char lbl[120];
        const char *an = oca_model_user_name((oca_model *)m, msg->author_id);
        snprintf(lbl, sizeof lbl, "%s %s", oca_model_is_blocked(m, msg->author_id) ? "Unblock" : "Block",
                 an && an[0] ? an : "this person");
        OCG_MI_ITEM(122, lbl);
    }
    int canmod = own || ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
    /* The workspace's windows (REQ-051/052): an author's own message stops
     * offering Edit or Delete once the daemon would refuse it; a moderator's
     * delete of someone else's is never limited. */
    int may_edit = own && oca_model_may_change_own(m, msg->server_time, 1, ocg_ui_wall_ms());
    int may_del = own ? oca_model_may_change_own(m, msg->server_time, 0, ocg_ui_wall_ms()) : canmod;
    if ((may_edit || may_del || (own && msg->poll)) && !msg->deleted && !locked) OCG_MI_SEP();
    if (ocg_ui_msg_may_edit(m, msg)) OCG_MI_ITEM(21, "Edit");
    if (own && msg->poll && !msg->deleted && !locked) OCG_MI_ITEM(108, "Edit poll");   /* REQ-225 */
    if (may_del && !msg->deleted && !locked) OCG_MI_ITEM_D(22, "Delete");
    /* Move (REQ-053): an author's own, or anything for an admin or owner, out
     * of a channel -- a direct conversation's messages stay where they were said. */
    if (canmod && !msg->deleted && !e2e && !locked && c && c->kind != OCW_CHANNEL_KIND_DM && !c->archived)
        OCG_MI_ITEM(113, "Move…");
    /* Apps' message shortcuts (APPS.md §6), as told for this conversation;
     * asked for when it has not been, for the next time. */
    if (!msg->deleted && !e2e && !locked) {
        if (!(m->app_cmds_have && m->app_cmds_channel == chan)) oca_client_app_commands(ocg_ui_client(), chan);
        int sep = 0;
        for (size_t i = 0; m->app_cmds_have && m->app_cmds_channel == chan && i < m->n_app_cmds && i < OCW_APP_COMMANDS_MAX; i++) {
            const oca_app_cmd *a = &m->app_cmds[i];
            if (a->kind != OCW_APP_RUN_MESSAGE) continue;
            if (!sep++) OCG_MI_SEP();
            char lbl[72];
            snprintf(lbl, sizeof lbl, "%.40s (%.24s)", a->name, a->app_name);
            OCG_MI_ITEM(200 + (int)i, lbl);
        }
    }

    ocg_ui_menu_set(OCG_MENU_MSG); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(248);
    ocg_menu_target_set(mid); ocg_menu_target2_set(chan);
    ocg_menu_x_set(cx); ocg_menu_y_set(cy);
    /* Keep it on screen: a menu opened near the bottom used to run off it. */
    {
        float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
        if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
        if (ocg_menu_y() < 8) ocg_menu_y_set(8);
        if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
    }
}

void ocg_messagemenu_thumb_menu_run(ocg_window *hwnd, int cmd) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_menu_target()) return;
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    const oca_attachment *at = NULL;
    if (c) for (size_t i = 0; i < c->n_msgs && !at; i++)
        for (int k = 0; k < c->msgs[i].n_attach; k++)
            if (c->msgs[i].attach[k].id == ocg_menu_target()) { at = &c->msgs[i].attach[k]; break; }
    if (!at) return;
    if (cmd == 1)      { ocg_ui_lightbox_set(at->id); oca_client_file_opened(ocg_ui_client(), at->id); }
    else if (cmd == 5) ocg_files_star_toggle(at->id);
    else if (cmd == 2) ocg_draw_download_attachment(hwnd, (oca_attachment *)at);
    else if (cmd == 3) ocg_ui_copy_to_clipboard(hwnd, at->filename);
    else if (cmd == 4) {
        /* Its uploader's: the change goes to the daemon, and comes back to
         * everyone reading it, this window included, as ALT_TEXT. */
        ocg_text_field f[1];
        memset(f, 0, sizeof f);
        f[0].kind = OCG_FF_MULTILINE;
        f[0].label = "Description";
        f[0].hint = "What someone who cannot see the image needs to know. Up to 1,000 characters.";
        snprintf(f[0].value, sizeof f[0].value, "%s", at->alt);
        uint64_t aid = at->id;
        if (!ocg_modal_form_dialog(hwnd, "Describe this image", f, 1)) return;
        size_t n = strlen(f[0].value);
        if (n > OCW_ALT_TEXT_MAX) {
            n = OCW_ALT_TEXT_MAX;
            while (n && ((unsigned char)f[0].value[n] & 0xC0) == 0x80) n--;
            f[0].value[n] = '\0';
        }
        oca_client_set_alt_text(ocg_ui_client(), aid, f[0].value);
    }
}

void ocg_messagemenu_msg_menu_run(ocg_window *hwnd, int cmd) {
    const oca_model *m = ocg_ui_model();
    if (!m || !cmd) return;
    /* The reminder menu's choices need only the message's id: it may be a
     * saved one that is not loaded. */
    if (cmd >= 115 && cmd <= 120) {
        uint64_t rid = ocg_menu_target();
        uint64_t now = (uint64_t)ocg_ui_app_time() * 1000u;
        if (cmd == 115) ocg_reminders_set(rid, now + 20u * 60u * 1000u);
        else if (cmd == 116) ocg_reminders_set(rid, now + 60u * 60u * 1000u);
        else if (cmd == 117) ocg_reminders_set(rid, ocg_ui_local_at(1, 9, 0));
        else if (cmd == 118) {
            time_t tn = ocg_ui_app_time(); struct tm tv;
            int wd = ocs_localtime_r(&tn, &tv) ? tv.tm_wday : 1;
            int ahead = (8 - wd) % 7; if (ahead == 0) ahead = 7;   /* Monday is 1 */
            ocg_reminders_set(rid, ocg_ui_local_at(ahead, 9, 0));
        } else if (cmd == 119) {
            ocg_text_field f[1] = { { OCG_FF_TEXT, "When",
                                "As 14:30 (today, or tomorrow once it has passed), or 2026-05-03 14:30.", "" } };
            if (ocg_modal_form_dialog(hwnd, "Remind me", f, 1) && f[0].value[0]) {
                uint64_t at = ocg_ui_parse_when(f[0].value);
                if (at > now) ocg_reminders_set(rid, at);
                else ocg_feedback_failed("That is not a time to come. Try 14:30 or 2026-05-03 14:30.");
            }
        } else if (cmd == 120 && ocg_ui_client()) {
            oca_client_set_reminder(ocg_ui_client(), rid, 0);
            ocg_feedback_confirm("Reminder cleared. The message stays saved.");
        }
        return;
    }
    uint64_t mid = ocg_menu_target(), chan = ocg_menu_target2();
    const oca_channel *c = oca_model_channel((oca_model *)m, chan);
    const oca_msg *msg = ocg_ui_find_msg(c, mid);
    if (!msg && m->thread_open)
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == mid) { msg = &m->thread_msgs[i]; break; }
    if (!msg) return;

    if (cmd == 7) {
        ocg_ui_picker_open(hwnd, mid);
    } else if (cmd == 20) {
        /* What a covered spoiler hides stays covered (MARKDOWN.md §1d), in a
         * message and in a /me action alike. */
        const char *t = msg->body ? msg->body : "";
        char *cv = ocg_msgtext_copy_covered(mid, t, 0, 0, strlen(t));
        if (cv) { ocg_ui_copy_to_clipboard(hwnd, cv); free(cv); }
    } else if (cmd == 123) {
        if (!msg->deleted) ocg_transcript_source_view_open(hwnd, msg->body);
    } else if (cmd == 109) {
        copy_table(hwnd, msg, g_menu_tab);
    } else if (cmd == 110) {
        /* All of the message's spoilers, to the state the first is not in. */
        int n = (int)ocg_msgtext_msg_spoilers(msg), want = !ocg_msgtext_spoiler_shown(mid, 0);
        for (int k = 0; k < n; k++)
            if (ocg_msgtext_spoiler_shown(mid, k) != want) ocg_msgtext_spoiler_toggle(mid, k);
        ocg_ui_invalidate();
    } else if (cmd == 111) {
        ocg_messagemenu_msg_open_cut(mid, msg->collapsed ? 1 : 2);
    } else if (cmd == 112) {
        ocg_msgtext_msg_expand(mid, 0);
        if (ocg_ui_client()) oca_client_set_collapsed(ocg_ui_client(), mid, 1);
    } else if (cmd == 121) {
        int on = !oca_model_is_muted_user(m, msg->author_id);
        if (ocg_ui_client()) oca_client_set_user_mute(ocg_ui_client(), msg->author_id, on);
        ocg_feedback_confirm(on ? "Muted. Their messages stay folded away and no longer notify you."
                      : "Unmuted.");
    } else if (cmd == 122) {
        int on = !oca_model_is_blocked(m, msg->author_id);
        if (ocg_ui_client()) oca_client_set_block(ocg_ui_client(), msg->author_id, on);
        ocg_feedback_confirm(on ? "Blocked. They can't start a conversation with you, and you won't get their direct messages."
                      : "Unblocked.");
    } else if (cmd == 21) {
        ocg_composer_begin_edit(msg);
        /* The keyboard goes where the typing goes: off the message, so the
         * letters of the edit are not taken as its single keys (kb_msg_key). */
        ocg_msgtext_kb_mid_set(0);
    } else if (cmd == 108) {
        ocg_composer_poll_compose_open(hwnd, chan, mid);
    } else if (cmd == 22) {
        ocg_messagemenu_delete(chan, mid);
    } else if (cmd == 100) {
        /* A reply also posted to the main scroll opens its own thread (REQ-062). */
        ocg_history_scroll_set(0); oca_client_open_thread(ocg_ui_client(), ocg_ui_sel(), msg->parent_id ? msg->parent_id : mid);
        ocg_msgtext_kb_mid_set(0);                    /* ...and the keyboard to the reply, as for Edit */
    } else if (cmd == 102) {
        oca_client_list_reactions(ocg_ui_client(), chan, mid); ocg_ui_rp_push(OCG_RP_REACTORS);
    } else if (cmd == 105) {
        /* Ids, not names: a channel can be renamed (REQ-036) and a link built from
         * a name would rot the moment it was (ARCH-96). The port belongs in it when
         * it is not the default — host holds the host alone. */
        char linkhost[288], link[360];
        /* An IPv6 host goes in brackets, with or without a port, or its own
         * colons would read as one (resolve.h). */
        const char *lh = ocg_ui_host()[0] ? ocg_ui_host() : "workspace";
        if (ocg_menu_port() && ocg_menu_port() != OCW_DEFAULT_PORT)
            oca_hostport(lh, ocg_menu_port(), linkhost, sizeof linkhost);
        else
            snprintf(linkhost, sizeof linkhost, strchr(lh, ':') ? "[%s]" : "%s", lh);
        snprintf(link, sizeof link, "openchime://%s/c/%llu/m/%llu", linkhost,
                 (unsigned long long)chan, (unsigned long long)mid);
        ocg_ui_copy_to_clipboard(hwnd, link);
        ocg_feedback_confirm("Link copied.");
    } else if (cmd == 107) {
        /* The cursor is exclusive — it names the last message READ — so marking this
         * message unread means setting it to the id before it. Not mid - 1: ids are
         * not dense, so we walk to the actual previous message and use 0 when this is
         * the first, which marks the whole conversation unread. */
        uint64_t prev = 0;
        if (c) for (size_t i = 0; i < c->n_msgs; i++) {
            if (c->msgs[i].message_id == mid) break;
            prev = c->msgs[i].message_id;
        }
        /* The core moves the position and recounts the badge at once, by the one
         * notify rule the daemon counts with too (oct_notify_decide); the daemon then
         * repeats it to this user's other devices. */
        oca_client_set_read_cursor(ocg_ui_client(), chan, prev);
        /* The conversation is on screen, so the "New" line and the jump pill show
         * where reading resumes now, rather than after it is next opened. */
        if (chan == ocg_ui_sel()) {
            const oca_model *um = ocg_ui_model();
            const oca_channel *uc = um ? oca_model_channel((oca_model *)um, chan) : NULL;
            ocg_msgtext_unread_chan_set(chan);
            ocg_msgtext_unread_from_set(prev);
            ocg_composer_unread_count_set(uc ? uc->unread : 0);
            /* And it stays unread while you are in it: being on screen at the
             * end marks a conversation read on the next tick, which undid this
             * at once and put the server's position back. */
            ocg_msgtext_unread_hold_set(chan);
        }
        ocg_feedback_confirm("Marked unread.");
    } else if (cmd == 106) {
        /* The palette picks the destination: it already lists every conversation
         * with a filter, so a forward needs no picker of its own. */
        ocg_palette_fwd_mid_set(mid); ocg_palette_fwd_cid_set(chan);
        ocg_palette_open(hwnd);
    } else if (cmd == 113) {
        /* The palette picks where it goes, as for a forward (REQ-053). */
        ocg_palette_fwd_mid_set(0); ocg_palette_fwd_cid_set(0);
        ocg_palette_move_mid_set(mid); ocg_palette_move_cid_set(chan);
        ocg_palette_open(hwnd);
    } else if (cmd == 104) {
        /* Private, so there is no "unsave" state to reflect here — the Later view
         * is where you remove one. */
        oca_client_save_item(ocg_ui_client(), mid, OCW_SAVE_ADD);
        ocg_feedback_confirm("Saved to Later.");
    } else if (cmd >= 200 && cmd < 200 + OCW_APP_COMMANDS_MAX) {
        /* A message shortcut: the app hears of it with the message. */
        size_t i = (size_t)(cmd - 200);
        if (m->app_cmds_have && m->app_cmds_channel == chan && i < m->n_app_cmds && m->app_cmds[i].kind == OCW_APP_RUN_MESSAGE)
            oca_client_app_shortcut(ocg_ui_client(), chan, mid, m->app_cmds[i].install_id, m->app_cmds[i].callback_id);
    } else if (cmd == 124) {
        ocg_reminders_form(hwnd, NULL, mid, msg->body ? msg->body : "");
    } else if (cmd == 114) {
        ocg_reminders_menu_open(hwnd, mid, chan, ocg_menu_x(), ocg_menu_y(), msg->saved ? msg->remind_at : 0);
    } else if (cmd == 103) {
        oca_client_pin(ocg_ui_client(), chan, mid, msg->pinned ? OCW_PIN_REMOVE : OCW_PIN_ADD);
    } else if (cmd >= 30 && cmd - 30 < msg->n_attach) {
        ocg_draw_download_attachment(hwnd, &msg->attach[cmd - 30]);
    } else if (cmd >= 50 && cmd < 70 && cmd - 50 < msg->n_attach) {
        ocg_composer_export_video(hwnd, msg->attach[cmd - 50].id, msg->attach[cmd - 50].filename);
    } else if (cmd >= 70 && cmd - 70 < msg->n_attach) {
        ocg_summary_summarize_file(hwnd, chan, msg->attach[cmd - 70].id, msg->attach[cmd - 70].filename);
    }
}

void ocg_messagemenu_msg_menu_react(int idx) {
    const oca_model *m = ocg_ui_model();
    if (!m || idx < 0 || idx >= ocg_menu_n_quick()) return;
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_menu_target2());
    const oca_msg *msg = ocg_ui_find_msg(c, ocg_menu_target());
    if (!msg && m->thread_open)
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == ocg_menu_target()) { msg = &m->thread_msgs[i]; break; }
    if (!msg) return;
    const char *e = ocg_menu_react_emo()[idx];
    oca_client_react(ocg_ui_client(), ocg_menu_target2(), ocg_menu_target(), e,
                    ocg_reactions_reaction_is_mine(msg, e) ? 0 : 1);
}

void ocg_messagemenu_cursor_want(int kind) {
    static SDL_Cursor *cur[4];
    static int have;
    if (!have) {
        cur[0] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
        cur[1] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
        cur[2] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
        cur[3] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);   /* the sidebar's edge */
        have = 1;
    }
    if (kind < 0 || kind > 3 || kind == g_cursor_kind)
        return;
    if (cur[kind])
        SDL_SetCursor(cur[kind]);
    g_cursor_kind = kind;
}

void ocg_messagemenu_unresolved_notice(ocg_window *hwnd, const oca_model *m, int update) {
    char names[256];
    int listed = m->unresolved.n_peers;
    if (m->unresolved.total > listed)
        snprintf(names, sizeof names, "%s and %u more", m->unresolved.names,
                 (unsigned)(m->unresolved.total - listed));
    else
        snprintf(names, sizeof names, "%s", m->unresolved.names);
    const oca_channel *uc = oca_model_channel((oca_model *)m, m->unresolved.channel_id);
    const char *where = (uc && uc->name && uc->name[0]) ? uc->name : "this conversation";
    int several = m->unresolved.n_peers > 1;
    char body[512];
    if (m->unresolved.can_add) {
        g_n_mention_add = m->unresolved.n_peers > 9 ? 9 : m->unresolved.n_peers;
        for (int i = 0; i < g_n_mention_add; i++)
            g_mention_add[i] = m->unresolved.peers[i];
        g_mention_cid = m->unresolved.channel_id;
        /* A private channel is not a louder version of a public one:
         * adding somebody hands them everything ever said here. That
         * is the same disclosure REQ-036a spells out for making a
         * channel public, and it is said before the click, not after. */
        /* "them" reads correctly for one person or several, so the
         * only thing that varies is the verb. */
        if (m->unresolved.is_private)
            snprintf(body, sizeof body,
                     "%s %s not in #%s, so they were not notified.\n\n"
                     "Adding them to this private channel gives them its "
                     "full history: everything already said here.",
                     names, several ? "are" : "is", where);
        else
            /* Public: since REQ-288 they DO get the mention, in their
             * activity feed. Saying "not notified" here would be the
             * same false confirmation this notice exists to fix, just
             * pointing the other way — so it offers membership, which
             * is the thing they still do not have. */
            snprintf(body, sizeof body,
                     "%s %s not in #%s.\n\n"
                     "The mention will reach %s: anyone here can read "
                     "this channel: but %s will not see what comes next "
                     "unless you add %s.",
                     names, several ? "are" : "is", where,
                     "them", "they", "them");
        if (update) {   /* the notice is up: its text grows to the total, in place */
            if (ocg_ui_confirm_open() && ocg_modal_confirm_act() == OCG_CONF_MENTION_ADD)
                snprintf(ocg_modal_confirm_body(), OCG_MODAL_CONFIRM_BODY_CAP, "%s", body);
            return;
        }
        ocg_modal_confirm_open(hwnd, OCG_CONF_MENTION_ADD, 0,
                     "Not in this channel", body, "Add them");
    } else {
        /* Nothing to offer — a DM has nobody to add and an archived
         * channel takes no writes — so say what happened rather than
         * dangling an action that would fail. */
        char t[256];
        snprintf(t, sizeof t, "%s %s not in this conversation.",
                 names, several ? "are" : "is");
        ocg_feedback_failed(t);   /* a toast cannot grow: an update says it again, whole */
    }
}

/* This component's state, as the other components reach it. */
ocg_undo_delete *ocg_messagemenu_undo_delete(void) { return &g_undo_delete; }

void ocg_messagemenu_delete(uint64_t chan, uint64_t mid) {
    if (!ocg_ui_client() || !mid) return;
    oca_client_delete(ocg_ui_client(), chan, mid);
    /* Taken back with Undo: the daemon holds a deleted message a short
     * while for whoever deleted it (REQ-052). */
    g_undo_delete.cid = chan; g_undo_delete.mid = mid;
    ocg_feedback_undo("Message deleted.", OCG_FBA_UNDO_DELETE);
}
const uint64_t *ocg_messagemenu_mention_add(void) { return g_mention_add; }
int      ocg_messagemenu_n_mention_add(void) { return g_n_mention_add; }
uint64_t ocg_messagemenu_mention_cid(void)   { return g_mention_cid; }
