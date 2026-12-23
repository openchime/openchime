/* The accessibility tree of the whole window, published to the platform after
 * every frame (ARCH-99, REQ-269): each surface's items, their names, roles and
 * actions, and the focus. */

#include "ocg/apps.h"
#include "ocg/split.h"
#include "ocg/access.h"
#include "ocg/activity.h"
#include "ocg/admin.h"
#include "ocg/bars.h"
#include "ocg/platform.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/header.h"
#include "ocg/history.h"
#include "ocg/jumpcal.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "oca/complete.h"
#include "ocg/notify.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/search.h"
#include "ocg/shortcuts.h"
#include "ocg/sidebar.h"
#include "ocg/status.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"
#include "ocg/transcript.h"
#include "ocg/ui.h"
#include "ocg/workspaces.h"
#include "ocg/wsmgr.h"

/* The layer acc_push stamps on what it publishes (oc_acc_item.layer). Raised
 * around a popup's rows and put back, so no call site has to carry it. */
static int g_acc_layer;

/* The SURFACE a published element sits on, when that surface scrolls under
 * other chrome. Empty means the window, which clips nothing.
 *
 * A scrolling list's rows are laid out in the list's own coordinates, so the
 * topmost row routinely starts above the list and the last one ends below it.
 * Publishing that rect says the row occupies space it is clipped away from: the
 * fit check read the first transcript row as overlapping the header's buttons
 * (nothing was drawn there), and a screen reader would have been told the same.
 * The tree is meant to be what is REACHABLE, so a row is published as the part
 * of it that lands on its surface, and a row scrolled entirely out is not
 * published at all. */
static ocg_rectf g_acc_surface;

static ocg_acc_item g_acc_last[OCG_ACC_MAX];

static int         g_acc_last_n;

/* The published scene, kept at file scope: the app's own account of every
 * element it drew and where. */
static ocg_acc_item g_acc_items[OCG_ACC_MAX];

static const char *const g_sf_aid[OCG_SF_N] = { "from", "in", "has.file", "has.link", "has.image", "has.video",
                                          "after", "before", "on" };

static void acc_keep(const ocg_acc_item *items, int n) {
    if (!ocg_notify_harness()) return;
    if (n > OCG_ACC_MAX) n = OCG_ACC_MAX;
    memcpy(g_acc_last, items, (size_t)n * sizeof *items);
    g_acc_last_n = n;
}

static int acc_on_surface(ocg_rectf *r) {
    if (g_acc_surface.right <= g_acc_surface.left) return 1;   /* no surface set */
    if (r->top    < g_acc_surface.top)    r->top    = g_acc_surface.top;
    if (r->bottom > g_acc_surface.bottom) r->bottom = g_acc_surface.bottom;
    if (r->left   < g_acc_surface.left)   r->left   = g_acc_surface.left;
    if (r->right  > g_acc_surface.right)  r->right  = g_acc_surface.right;
    return r->right > r->left && r->bottom > r->top;
}

static void acc_push(ocg_acc_item *items, int *n, ocg_acc_kind kind, const char *aid,
                     const char *name, ocg_rectf r, uint64_t invoke) {
    if (*n >= OCG_ACC_MAX) return;
    if (r.right <= r.left || r.bottom <= r.top) return;   /* nothing drawn, nothing to say */
    if (!acc_on_surface(&r)) return;                      /* scrolled off its surface */
    ocg_acc_item *it = &items[(*n)++];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    it->l = OCG_PX(r.left); it->r = OCG_PX(r.right);
    it->t = OCG_PXY(r.top);  it->b = OCG_PXY(r.bottom);
    snprintf(it->aid, sizeof it->aid, "%s", aid ? aid : "");
    snprintf(it->name, sizeof it->name, "%s", name ? name : "");
    it->invoke = invoke;
    it->layer = g_acc_layer;
}

/* The upload tray, the conversation's or New message's. */
static int acc_tray(ocg_acc_item *items, int n) {
    /* Each chip in the upload tray, as the button its × is, named for the
     * file and for what pressing it would do — and, while it moves, how far
     * it has got, which is the part a screen reader cannot otherwise see. */
    for (int i = 0; i < ocg_composer_n_ftray(); i++) {
        const ocg_ftray_chip *c = &ocg_composer_ftray()[i];
        if (!ocg_composer_ftray_here(c) || c->x.right <= c->x.left) continue;
        char aid[32], nm[200];
        snprintf(aid, sizeof aid, "composer.file.%d", i);
        float frac = 0;
        int st = c->tag ? ocg_composer_ftray_state(ocg_ui_model(), c, &frac) : -1;
        if (!c->tag)       snprintf(nm, sizeof nm, "Remove %s%s", c->name, c->failed ? " (not sent)" : "");
        else if (st == 1)  snprintf(nm, sizeof nm, "Cancel sending %s, %d%%", c->name, (int)(frac * 100.0f + 0.5f));
        else               snprintf(nm, sizeof nm, "Cancel sending %s, waiting", c->name);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, c->x, OCG_ATOK(OCG_AT_FTRAY, i));
        /* An image waiting for Send: its description, added or edited. */
        if (c->a.right > c->a.left) {
            snprintf(aid, sizeof aid, "tray.%d.alt", i);
            snprintf(nm, sizeof nm, "%s %s", c->alt[0] ? "Edit the description of" : "Add a description to", c->name);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, c->a, OCG_ATOK(OCG_AT_FTRAY_ALT, i));
        }
    }
    {
        const char *note = ocg_composer_ftray_reminder();
        if (note) acc_push(items, &n, OCG_ACC_TEXT, "tray.reminder", note, ocg_composer_ftray_reminder_rect(), 0);
    }
    return n;
}

/* The stable name for a rail destination. Derived from the view rather than from
 * the label, because the label is prose and prose gets rewritten. */
static const char *view_aid(int act) {
    switch (act) {
    /* The rail's non-destination rows are still rows, and REQ-290 says an id is
     * UNIQUE: three of them answering "more" made two of the three unaddressable
     * and the third ambiguous. */
    case OCG_NAV_SWITCHER:   return "switcher";
    case OCG_NAV_NEW:        return "new";
    case OCG_NAV_PROFILE:    return "you";
    case OCG_NAV_MORE:       return "more";
    case OCG_VIEW_HOME:      return "home";
    case OCG_VIEW_DMS:       return "dms";
    case OCG_VIEW_ACTIVITY:  return "activity";
    case OCG_VIEW_FILES:     return "files";
    case OCG_VIEW_LATER:     return "later";
    case OCG_VIEW_ADMIN:     return "admin";
    case OCG_VIEW_THREADS:   return "threads";
    case OCG_VIEW_DIRECTORY: return "people";
    case OCG_VIEW_CALL:      return "call";
    case OCG_VIEW_CALLS:     return "calls";
    case OCG_VIEW_CALLPAGE:  return "callpage";
    case OCG_VIEW_DRAFTS:    return "drafts";
    case OCG_VIEW_NEWMSG:    return "newmsg";
    default:             return "";
    }
}

void ocg_access_a11y_publish_scene(const oca_model *m) {
    ocg_acc_item *items = g_acc_items;
    int n = 0;
    const ocg_wch *ctext = NULL;
    int caret = 0, anchor = 0;
    g_acc_layer = 0;
    g_acc_surface = ocg_draw_rf(0, 0, 0, 0);

    /* A MODAL OWNS THE TREE. While a card covers the window, the shell's rows
     * and buttons are unreachable by pointer and must be unreachable by AT
     * too — publishing them invited a screen reader to invoke a message the
     * user cannot see. Skip straight to the modal block.
     * Signed out, there is no model and no shell: render_scene drew the sign-in
     * card and whatever it asks over itself, so only that block has anything
     * true to say, and nothing above it may read `m`. */
    if (ocg_ui_modal_open() || !m) goto modal_items;
    /* An open MENU owns it for the same reason: the click handler consumes
     * every click while one is up. Menus were invisible to AT entirely — now
     * their rows (and the pause flyout's) are the tree while they are open. */
    if (ocg_ui_menu()) {
        for (int i = 0; i < ocg_menu_n_mirows() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            if (ocg_menu_mirows()[i].kind == OCG_MK_SUB) {
                /* The row that opens a flyout, as a button that opens it: left
                 * out, the flyout opened only under a mouse, and pausing
                 * notifications was out of reach of a screen reader. */
                snprintf(aid, sizeof aid, "menu.sub.%d", -ocg_menu_mirows()[i].cmd);
                acc_push(items, &n, OCG_ACC_BUTTON, aid,
                         ocg_menu_mirows()[i].label ? ocg_menu_mirows()[i].label : "More",
                         ocg_draw_rf(ocg_menu_x(), ocg_menu_mirows()[i].top, ocg_menu_x() + ocg_menu_w(), ocg_menu_mirows()[i].bot),
                         OCG_ATOK(OCG_AT_MENUSUB, (uint64_t)(-ocg_menu_mirows()[i].cmd)));
                continue;
            }
            snprintf(aid, sizeof aid, "menu.%d", ocg_menu_mirows()[i].cmd);
            acc_push(items, &n, OCG_ACC_BUTTON, aid,
                     (ocg_menu_mirows()[i].label && ocg_menu_mirows()[i].label[0])
                         ? ocg_menu_mirows()[i].label : "Update your status",
                     ocg_draw_rf(ocg_menu_x(), ocg_menu_mirows()[i].top, ocg_menu_x() + ocg_menu_w(), ocg_menu_mirows()[i].bot),
                     OCG_ATOK(OCG_AT_MENU, ocg_menu_mirows()[i].cmd));
        }
        for (int i = 0; i < ocg_menu_n_subrows() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "menu.%d", ocg_menu_subrows()[i].cmd);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_menu_subrows()[i].label,
                     ocg_draw_rf(ocg_menu_sub_panel().left, ocg_menu_subrows()[i].top,
                        ocg_menu_sub_panel().right, ocg_menu_subrows()[i].bot),
                     OCG_ATOK(OCG_AT_MENU, ocg_menu_subrows()[i].cmd));
        }
        /* And what the menu says besides its rows -- the workspace menu's name,
         * address and mode -- drawn over the rest: it was left out. */
        goto drawn_words;
    }

    /* Conversations. Headers are skipped: "Channels" is a label, not a place you
     * can go, and a screen reader offering it as a list item invites the user to
     * activate something that does nothing. */
    for (int i = 0; i < ocg_shortcuts_n_rows() && n < OCG_ACC_MAX; i++) {
        if (ocg_shortcuts_rows()[i].header || !ocg_shortcuts_rows()[i].cid) continue;
        ocg_acc_item *it = &items[n++];
        memset(it, 0, sizeof *it);
        it->kind = OCG_ACC_CONVERSATION;
        it->id   = ocg_shortcuts_rows()[i].cid;
        snprintf(it->aid, sizeof it->aid, "conv.%llu", (unsigned long long)ocg_shortcuts_rows()[i].cid);
        it->invoke = OCG_ATOK(OCG_AT_CONV, ocg_shortcuts_rows()[i].cid);
        it->l = OCG_PX(OCG_RAIL_W); it->r = OCG_PX(OCG_RAIL_W + OCG_SIDEBAR_W);
        it->t = OCG_PXY(ocg_shortcuts_rows()[i].top); it->b = OCG_PXY(ocg_shortcuts_rows()[i].bot);
        const oca_channel *c = m ? oca_model_channel((oca_model *)m, ocg_shortcuts_rows()[i].cid) : NULL;
        /* Unread belongs in the NAME, not only in a property: it is the reason a
         * person is scanning this list, and a count nobody reads aloud is a
         * count that does not exist. */
        int an = 0, adot = 0;
        oca_model_badge(m, c, &an, &adot);
        if (an > 0)
            snprintf(it->name, sizeof it->name, "%s, %d for you", ocg_shortcuts_rows()[i].label, an);
        else if (adot)
            snprintf(it->name, sizeof it->name, "%s, unread", ocg_shortcuts_rows()[i].label);
        else
            snprintf(it->name, sizeof it->name, "%s", ocg_shortcuts_rows()[i].label);
        if (ocg_sidebar_sel_has(ocg_shortcuts_rows()[i].cid)) {   /* one of several chosen */
            size_t at = strlen(it->name);
            snprintf(it->name + at, sizeof it->name - at, ", selected");
        }
    }

    /* Messages, in the order they are drawn. The name is what a person would say
     * reading the transcript aloud — who, when, what — because that is what a
     * screen reader will say. */
    for (int i = 0; ocg_history_msglist_drawn() && i < ocg_history_n_msgrows() && n < OCG_ACC_MAX; i++) {
        const oca_channel *c = (m && ocg_ui_sel()) ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
        const oca_msg *msg = c ? ocg_ui_find_msg(c, ocg_history_msgrows()[i].mid) : NULL;
        if (!msg) continue;
        /* The part of the row that is ON the transcript. A row scrolled under the
         * header or below the composer is published as what is left of it, and
         * one scrolled out entirely is not published. */
        ocg_rectf rr = ocg_draw_rf(ocg_history_msgrows()[i].left, ocg_history_msgrows()[i].top,
                      ocg_history_msgrows()[i].right, ocg_history_msgrows()[i].bot);
        g_acc_surface = ocg_history_msglist_reg();
        int on = acc_on_surface(&rr);
        g_acc_surface = ocg_draw_rf(0, 0, 0, 0);
        if (!on) continue;
        ocg_acc_item *it = &items[n++];
        memset(it, 0, sizeof *it);
        it->kind = OCG_ACC_MESSAGE;
        it->id   = ocg_history_msgrows()[i].mid;
        snprintf(it->aid, sizeof it->aid, "message.%llu", (unsigned long long)ocg_history_msgrows()[i].mid);
        it->l = OCG_PX(rr.left);  it->r = OCG_PX(rr.right);
        it->t = OCG_PXY(rr.top);   it->b = OCG_PXY(rr.bottom);
        const char *who = msg->author_name[0] ? msg->author_name
                                              : oca_model_user_name(m, msg->author_id);
        char when[24]; ocg_ui_rel_time(msg->server_time, when, sizeof when);
        /* Read the way the person chose (Preferences > Accessibility). */
        char said[1024] = "";   /* an action is read as "<name> <text>" (REQ-058) */
        if (!msg->deleted) oca_model_msg_preview(m, msg, said, sizeof said);
        if (!msg->deleted && ocg_msgtext_pref_emoji_text()) {   /* as it is shown: emoji by their names */
            char named[sizeof said];
            oca_emoji_text(said, strlen(said), named, sizeof named);
            memcpy(said, named, sizeof said);
        }
        if (ocg_msgtext_muted_fold(m, msg)) snprintf(said, sizeof said, "Message from a muted person");
        oca_spoken_msg(ocg_prefs_pref_spoken(), who, when, said, msg->reactions, msg->n_reactions,
                      msg->reply_count, msg->deleted, it->name, sizeof it->name);
    }

    /* The thread pane's messages, its root and replies, read the same way. The
     * pointer had them (right-click, the menu); the tree did not, so a screen
     * reader heard the names over the replies and none of what they said. */
    for (int i = 0; m && m->thread_open && i < ocg_msgtext_n_thrrows() && n < OCG_ACC_MAX; i++) {
        const ocg_msgrow *row = &ocg_msgtext_thrrows()[i];
        const oca_msg *msg = NULL;
        for (size_t k = 0; k < m->n_thread_msgs && !msg; k++) if (m->thread_msgs[k].message_id == row->mid) msg = &m->thread_msgs[k];
        if (!msg || row->bot <= row->top) continue;
        ocg_acc_item *it = &items[n++];
        memset(it, 0, sizeof *it);
        it->kind = OCG_ACC_MESSAGE;
        it->id   = row->mid;
        snprintf(it->aid, sizeof it->aid, "reply.%llu", (unsigned long long)row->mid);
        it->l = OCG_PX(row->left); it->r = OCG_PX(row->right);
        it->t = OCG_PXY(row->top);  it->b = OCG_PXY(row->bot);
        const char *who = msg->author_name[0] ? msg->author_name : oca_model_user_name(m, msg->author_id);
        char when[24]; ocg_ui_rel_time(msg->server_time, when, sizeof when);
        char said[1024] = "";
        if (!msg->deleted) oca_model_msg_preview(m, msg, said, sizeof said);
        if (!msg->deleted && ocg_msgtext_pref_emoji_text()) {   /* as it is shown: emoji by their names */
            char named[sizeof said];
            oca_emoji_text(said, strlen(said), named, sizeof named);
            memcpy(said, named, sizeof said);
        }
        if (ocg_msgtext_muted_fold(m, msg)) snprintf(said, sizeof said, "Message from a muted person");
        oca_spoken_msg(ocg_prefs_pref_spoken(), who, when, said, msg->reactions, msg->n_reactions,
                      msg->reply_count, msg->deleted, it->name, sizeof it->name);
    }

    /* The split pane's messages (split.h), read the same way: it draws them in
     * the thread pane's list, which a split and a thread never share. */
    const oca_channel *spc = m && !m->thread_open && ocg_split_channel() ? oca_model_channel((oca_model *)m, ocg_split_channel()) : NULL;
    for (int i = 0; spc && i < ocg_msgtext_n_thrrows() && n < OCG_ACC_MAX; i++) {
        const ocg_msgrow *row = &ocg_msgtext_thrrows()[i];
        const oca_msg *msg = ocg_ui_find_msg(spc, row->mid);
        if (!msg || row->bot <= row->top) continue;
        ocg_acc_item *it = &items[n++];
        memset(it, 0, sizeof *it);
        it->kind = OCG_ACC_MESSAGE;
        it->id   = row->mid;
        snprintf(it->aid, sizeof it->aid, "split.message.%llu", (unsigned long long)row->mid);
        it->l = OCG_PX(row->left); it->r = OCG_PX(row->right);
        it->t = OCG_PXY(row->top);  it->b = OCG_PXY(row->bot);
        const char *who = msg->author_name[0] ? msg->author_name : oca_model_user_name(m, msg->author_id);
        char when[24]; ocg_ui_rel_time(msg->server_time, when, sizeof when);
        char said[1024] = "";
        if (!msg->deleted) oca_model_msg_preview(m, msg, said, sizeof said);
        if (!msg->deleted && ocg_msgtext_pref_emoji_text()) {   /* as it is shown: emoji by their names */
            char named[sizeof said];
            oca_emoji_text(said, strlen(said), named, sizeof named);
            memcpy(said, named, sizeof said);
        }
        if (ocg_msgtext_muted_fold(m, msg)) snprintf(said, sizeof said, "Message from a muted person");
        oca_spoken_msg(ocg_prefs_pref_spoken(), who, when, said, msg->reactions, msg->n_reactions,
                      msg->reply_count, msg->deleted, it->name, sizeof it->name);
    }

    /* The tables in those messages (MARKDOWN.md §1a): the grid, named for its
     * size as the excerpt names it, then a row at a time -- each cell after its
     * column's header, which is how a table is read aloud -- for the rows on
     * the transcript. */
    for (int h = 0; ocg_history_msglist_drawn() && h < ocg_msgtext_n_tabhits() && n < OCG_ACC_MAX; h++) {
        const ocg_tabhit *th = &ocg_msgtext_tabhits()[h];
        const oca_channel *c = (m && ocg_ui_sel()) ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
        const oca_msg *msg = c && !th->thr ? ocg_ui_find_msg(c, th->mid) : NULL;
        ocg_mlay_ent *l = msg ? ocg_msgtext_body_layout(msg, th->cw) : NULL;
        if (!l || th->idx >= l->ntab) continue;
        const ocg_mtab *t = &l->tab[th->idx];
        const char *b = ocg_msgtext_body_text(msg);
        char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
        g_acc_surface = ocg_history_msglist_reg();
        snprintf(aid, sizeof aid, "message.%llu.table.%d", (unsigned long long)th->mid, th->idx);
        snprintf(nm, sizeof nm, "Table, %u row%s by %u column%s", (unsigned)t->rt.rows,
                 t->rt.rows == 1 ? "" : "s", (unsigned)t->rt.cols, t->rt.cols == 1 ? "" : "s");
        acc_push(items, &n, OCG_ACC_LISTITEM, aid, nm, th->frame, 0);
        uint8_t hdr = t->rt.header ? 1 : 0;
        for (uint32_t r = 0; t->rowy && r < t->nrows && n < OCG_ACC_MAX; r++) {
            ocg_rectf rr = ocg_draw_rf(th->frame.left, th->frame.top + t->rowy[r],
                          th->frame.right, th->frame.top + t->rowy[r + 1]);
            if (rr.bottom <= ocg_history_msglist_reg().top || rr.top >= ocg_history_msglist_reg().bottom) continue;
            uint32_t row = r + (hdr ? 0 : 1);
            size_t o = (size_t)snprintf(nm, sizeof nm, row == 0 ? "Header: " : "Row %u: ", (unsigned)row);
            for (uint8_t c2 = 0; c2 < t->rt.cols && o + 4 < sizeof nm; c2++) {
                const ocg_mcell *cl = &t->cell[r * t->rt.cols + c2];
                char v[160], hd[96] = "";
                ocg_msgtext_tcell_plain(b, cl->start, cl->len, cl->spl, cl->nspl, v, sizeof v);
                if (hdr && row) ocg_msgtext_tcell_plain(b, t->cell[c2].start, t->cell[c2].len, t->cell[c2].spl, t->cell[c2].nspl, hd, sizeof hd);
                for (char *q = v; *q; q++) if (*q == '\n') *q = ' ';
                for (char *q = hd; *q; q++) if (*q == '\n') *q = ' ';
                int w = snprintf(nm + o, sizeof nm - o, "%s%s%s%s", c2 ? ", " : "", hd,
                                 hd[0] ? ": " : "", v[0] ? v : "empty");
                if (w > 0) o += (size_t)w < sizeof nm - o ? (size_t)w : sizeof nm - o - 1;
            }
            snprintf(aid, sizeof aid, "message.%llu.table.%d.row.%u", (unsigned long long)th->mid,
                     th->idx, (unsigned)row);
            acc_push(items, &n, OCG_ACC_LISTITEM, aid, nm, rr, 0);
        }
        g_acc_surface = ocg_draw_rf(0, 0, 0, 0);
    }

    /* The composer, and its text, so it can be read back rather than only typed
     * into. Published even when the box is empty — an Edit element that vanishes
     * when you clear it is worse than one that says it is empty. */
    /* declared before the modal short-circuit above may jump the block */
    if (ocg_ui_main_is_conversation() && ocg_composer_ed_box().right > ocg_composer_ed_box().left && n < OCG_ACC_MAX) {
        ocg_acc_item *it = &items[n++];
        memset(it, 0, sizeof *it);
        it->kind = OCG_ACC_COMPOSER;
        it->id   = ocg_ui_sel();
        snprintf(it->aid, sizeof it->aid, "composer");
        it->l = OCG_PX(ocg_composer_ed_box().left);  it->r = OCG_PX(ocg_composer_ed_box().right);
        it->t = OCG_PXY(ocg_composer_ed_box().top);   it->b = OCG_PXY(ocg_composer_ed_box().bottom);
        char cue[128]; ocg_composer_cue(m, cue, sizeof cue);
        snprintf(it->name, sizeof it->name, "%s", cue[0] ? cue : "Message");
        ctext  = ocg_composer_ed();
        caret  = ocg_composer_ed_caret();
        anchor = ocg_composer_ed_anchor();
    }
    /* The rail. Ids from the destination, not the label — "Home" is prose. */
    for (int i = 0; i < ocg_sidebar_n_navrows() && n < OCG_ACC_MAX; i++) {
        const char *a = view_aid(ocg_sidebar_navrows()[i].act);
        char aid[OCG_ACC_AID_MAX], nm[64];
        snprintf(aid, sizeof aid, "rail.%s", a[0] ? a : "more");
        snprintf(nm, sizeof nm, "%s", a[0] ? a : "more");
        /* The alert badge is a glyph: its meaning goes in the name (REQ-263). */
        if (ocg_sidebar_navrows()[i].act == OCG_VIEW_ADMIN && m->srvalerts_have && m->srvalerts_unacked)
            snprintf(nm, sizeof nm, "admin, %u alert%s not acknowledged", m->srvalerts_unacked,
                     m->srvalerts_unacked == 1 ? "" : "s");
        else if (ocg_sidebar_navrows()[i].act == OCG_VIEW_ADMIN && m->srvalerts_have && m->srvalerts_current)
            snprintf(nm, sizeof nm, "admin, %u alert%s still failing", m->srvalerts_current,
                     m->srvalerts_current == 1 ? "" : "s");
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm,
                 ocg_draw_rf(0, ocg_sidebar_navrows()[i].top, OCG_RAIL_W, ocg_sidebar_navrows()[i].bot),
                 OCG_ATOK(OCG_AT_VIEW, (uint64_t)(ocg_sidebar_navrows()[i].act + 1000)));
    }

    /* Admin's tabs, and Alerts' Acknowledge buttons, named for what they act on. */
    if (ocg_ui_view() == OCG_VIEW_ADMIN) {
        static const char *const TABAID[OCG_ADM_COUNT] = { "storage", "audit", "invites", "groups", "alerts", "emoji", "usage", "blocks",
                                                       "profile-fields", "agents", "connections", "webhooks", "members", "linkifiers", "email", "apps" };
        /* Named by their labels, as drawn. */
        static const char *const TABNM[OCG_ADM_COUNT] = { "Storage", "Audit log", "Invites", "Groups", "Alerts", "Custom emoji", "Usage",
                                                      "Blocks", "Profile fields", "Agents", "AI clients", "Webhooks", "Members", "Linkifiers", "Email", "Apps" };
        int admin = ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
        for (int t = 0; t < OCG_ADM_COUNT && n < OCG_ACC_MAX; t++) {
            if (!admin && t != OCG_ADM_EMOJI && !(t == OCG_ADM_GROUPS && ocg_ui_groups_may_create(m))) continue;
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "admin.tab.%s", TABAID[t]);
            char tnm[48];
            snprintf(tnm, sizeof tnm, "%s%s", TABNM[t], ocg_emoji_adm_tab() == t ? ", selected" : "");
            acc_push(items, &n, OCG_ACC_BUTTON, aid, tnm, ocg_admin_adm_tabs()[t], OCG_ATOK(OCG_AT_ADMTAB, (uint64_t)t));
        }
        if (ocg_emoji_adm_tab() == OCG_ADM_ALERTS)
            for (int i = 0; i < ocg_admin_n_alertrows() && n < OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX], nm[OCW_MAX_ALERT_KEY + 32];
                if (ocg_admin_alertrows()[i].id) {
                    snprintf(aid, sizeof aid, "admin.alert.%llu.ack", (unsigned long long)ocg_admin_alertrows()[i].id);
                    snprintf(nm, sizeof nm, "Acknowledge %s", ocg_admin_alertrows()[i].key);
                } else {
                    snprintf(aid, sizeof aid, "admin.alerts.ackall");
                    snprintf(nm, sizeof nm, "Acknowledge all");
                }
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_admin_alertrows()[i].r, OCG_ATOK(OCG_AT_ALERTACK, (uint64_t)i));
            }
        if (ocg_emoji_adm_tab() == OCG_ADM_AGENTS || ocg_emoji_adm_tab() == OCG_ADM_CONNECTIONS)
            for (int i = 0; i < ocg_draw_n_agtbtns() && n < OCG_ACC_MAX; i++)
                acc_push(items, &n, OCG_ACC_BUTTON, ocg_draw_agtbtns()[i].aid, ocg_draw_agtbtns()[i].name, ocg_draw_agtbtns()[i].r,
                         OCG_ATOK(OCG_AT_AGENTBTN, (uint64_t)i));
        if (ocg_emoji_adm_tab() == OCG_ADM_APPS)
            for (int i = 0; i < ocg_apps_n_btns() && n < OCG_ACC_MAX; i++)
                acc_push(items, &n, OCG_ACC_BUTTON, ocg_apps_btns()[i].aid, ocg_apps_btns()[i].name, ocg_apps_btns()[i].r,
                         OCG_ATOK(OCG_AT_APPBTN, (uint64_t)i));
        if (ocg_emoji_adm_tab() == OCG_ADM_WEBHOOKS)
            for (int i = 0; i < ocg_admin_n_whbtns() && n < OCG_ACC_MAX; i++)
                acc_push(items, &n, OCG_ACC_BUTTON, ocg_admin_whbtns()[i].aid, ocg_admin_whbtns()[i].name, ocg_admin_whbtns()[i].r,
                         OCG_ATOK(OCG_AT_WEBHOOKBTN, (uint64_t)i));
        if (ocg_emoji_adm_tab() == OCG_ADM_MEMBERS && ocg_field_efind() && ocg_field_efind()->visible && n < OCG_ACC_MAX)
            acc_push(items, &n, OCG_ACC_BUTTON, "admin.members.search", "Find members by name or email",
                     ocg_emoji_search_box(), OCG_ATOK(OCG_AT_EMOJIFIND, 0));
        if (ocg_emoji_adm_tab() == OCG_ADM_EMOJI) {
            if (ocg_field_efind() && ocg_field_efind()->visible && n < OCG_ACC_MAX)
                acc_push(items, &n, OCG_ACC_BUTTON, "admin.emoji.search", "Search custom emoji",
                         ocg_emoji_search_box(), OCG_ATOK(OCG_AT_EMOJIFIND, 0));
            for (int i = 0; i < ocg_admin_n_emojirows() && n < OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX], nm[64];
                snprintf(aid, sizeof aid, "admin.emoji.%s.delete", ocg_admin_emojirows()[i].name);
                snprintf(nm, sizeof nm, "Delete :%s:", ocg_admin_emojirows()[i].name);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_admin_emojirows()[i].r, OCG_ATOK(OCG_AT_EMOJIDEL, (uint64_t)i));
            }
            for (int i = 0; i < ocg_admin_n_emojiren() && n < OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX], nm[64];
                snprintf(aid, sizeof aid, "admin.emoji.%s.rename", ocg_admin_emojiren()[i].name);
                snprintf(nm, sizeof nm, "Rename :%s:", ocg_admin_emojiren()[i].name);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_admin_emojiren()[i].r, OCG_ATOK(OCG_AT_EMOJIREN, (uint64_t)i));
            }
        }
    }

    if (ocg_ui_pick_open() && ocg_emoji_pick_manage().right > ocg_emoji_pick_manage().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "picker.manage", "Manage custom emoji",
                 ocg_emoji_pick_manage(), OCG_ATOK(OCG_AT_PICKMANAGE, 0));
    /* Spoilers: each one a button that reveals or covers it (MARKDOWN.md §1d). */
    for (int i = 0; i < ocg_msgtext_n_splhits() && n < OCG_ACC_MAX; i++) {
        char aid[OCG_ACC_AID_MAX];
        snprintf(aid, sizeof aid, "message.%llu.spoiler.%d", (unsigned long long)ocg_msgtext_splhits()[i].mid, ocg_msgtext_splhits()[i].k);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_msgtext_splhits()[i].shown ? "Hide spoiler" : "Show spoiler",
                 ocg_msgtext_splhits()[i].r, OCG_ATOK(OCG_AT_SPOILER, (uint64_t)i));
    }

    /* A cut message's "Show more" or "Show message" (CLIENT.md "Long messages"). */
    for (int i = 0; i < ocg_msgtext_n_morehits() && n < OCG_ACC_MAX; i++) {
        char aid[OCG_ACC_AID_MAX];
        int ed = ocg_msgtext_morehits()[i].kind == OCG_MORE_EDITED;
        snprintf(aid, sizeof aid, ed ? "message.%llu.versions" : "message.%llu.expand", (unsigned long long)ocg_msgtext_morehits()[i].mid);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, ed ? "Edited: earlier versions" : ocg_msgtext_morehits()[i].kind == 2 ? "Show more" : "Show message",
                 ocg_msgtext_morehits()[i].r, OCG_ATOK(OCG_AT_MORE, (uint64_t)i));
    }
    /* The thread pane's Jump to date, while that pane is up. */
    {
        const oca_model *tm = ocg_ui_model();
        if (tm && tm->thread_open && !ocg_ui_modal_open() && ocg_thread_thr_date_btn().right > ocg_thread_thr_date_btn().left && n < OCG_ACC_MAX)
            acc_push(items, &n, OCG_ACC_BUTTON, "thread.jumpdate", "Jump to date in this thread",
                     ocg_thread_thr_date_btn(), OCG_ATOK(OCG_AT_THRDATE, 0));
        if (tm && tm->thread_open && !ocg_ui_modal_open() && ocg_thread_thr_call_btn().right > ocg_thread_thr_call_btn().left && n < OCG_ACC_MAX)
            acc_push(items, &n, OCG_ACC_BUTTON, "thread.call", "Start a call from this thread",
                     ocg_thread_thr_call_btn(), OCG_ATOK(OCG_AT_MENU, OCG_CC_THREAD));
    }

    /* The banner's button (Retry now): a control, as the toasts' are, so a
     * screen reader reaches what the pointer does. It was drawn text alone. */
    if (ocg_header_banner_on() && ocg_header_retry_btn().right > ocg_header_retry_btn().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "banner.action", ocg_header_banner_label(), ocg_header_retry_btn(),
                 OCG_ATOK(OCG_AT_BANNER, 0));
    /* The notices: each toast's action and close, named by what they act on, so
     * a screen reader and the keyboard reach what the pointer does (REQ-290). */
    for (int i = 0; i < ocg_toasts_n_toast_hit() && n < OCG_ACC_MAX; i++) {
        const ocp_fb_toast *t = ocp_fb_find(ocg_feedback_fb(), ocg_toasts_toast_hit()[i].id);
        if (!t) continue;
        char aid[OCG_ACC_AID_MAX], nm[OCP_FB_TEXT + 24];
        if (t->action[0] && ocg_toasts_toast_hit()[i].action.right > ocg_toasts_toast_hit()[i].action.left) {
            snprintf(aid, sizeof aid, "toast.%u.action", (unsigned)t->id);
            snprintf(nm, sizeof nm, "%s: %s", t->action, t->text);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_toasts_toast_hit()[i].action, OCG_ATOK(OCG_AT_TOAST, (uint64_t)t->id * 2));
        }
        snprintf(aid, sizeof aid, "toast.%u.close", (unsigned)t->id);
        snprintf(nm, sizeof nm, "Dismiss: %s", t->text);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_toasts_toast_hit()[i].close, OCG_ATOK(OCG_AT_TOAST, (uint64_t)t->id * 2 + 1));
    }

    /* Talking mode's toggle, with its state in the name: a button that reads
     * "Read aloud" whether it is on or off tells a listener nothing. */
    if (ocg_header_sum_hdr_btn().right > ocg_header_sum_hdr_btn().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "header.summarize", "Summarize", ocg_header_sum_hdr_btn(), OCG_ATOK(OCG_AT_MENU, 88));
    if (ocg_header_listen_btn().right > ocg_header_listen_btn().left && n < OCG_ACC_MAX) {
        int on = oca_model_listening_channel(m) == ocg_ui_sel();
        acc_push(items, &n, OCG_ACC_BUTTON, "header.listen",
                 on ? "Reading aloud: on" : "Reading aloud: off",
                 ocg_header_listen_btn(), OCG_ATOK(OCG_AT_MENU, 86));
    }
    /* Calls (REQ-290): the header's button, the Calls section, the in-call strip
     * and the call view's controls, each with its state in its name. */
    if (ocg_calls_call_hdr_btn().right > ocg_calls_call_hdr_btn().left && n < OCG_ACC_MAX) {
        const oca_call_view *cv = oca_model_call_from(m, ocg_ui_sel());
        char cn[64];
        if (cv) snprintf(cn, sizeof cn, "Call going on: %u in it", (unsigned)cv->n_parts);
        else    snprintf(cn, sizeof cn, "Start a call");
        acc_push(items, &n, OCG_ACC_BUTTON, "header.call", cn, ocg_calls_call_hdr_btn(), OCG_ATOK(OCG_AT_MENU, OCG_CC_HDR));
    }
    /* The two icon-only membership buttons, named as their tooltips are. */
    if (ocg_header_addppl_btn().right > ocg_header_addppl_btn().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "header.addpeople", "Add people", ocg_header_addppl_btn(), OCG_ATOK(OCG_AT_ADDPPL, 0));
    /* The sidebar's edge: dragged, it resizes; pressed, it goes back to 250. */
    {
        ocg_rectf strip = { 0, 0, 0, 0 };
        if (ocg_ui_sidebar_strip(&strip.left, &strip.top, &strip.right, &strip.bottom) && n < OCG_ACC_MAX)
            acc_push(items, &n, OCG_ACC_BUTTON, "sidebar.resize", "Sidebar width, drag to resize; double-click to reset",
                     strip, OCG_ATOK(OCG_AT_MENU, OCG_CMD_SIDEBAR_RESET));
    }
    if (ocg_header_hist_back_btn().right > ocg_header_hist_back_btn().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "header.back", "Back", ocg_header_hist_back_btn(), OCG_ATOK(OCG_AT_HIST, 0));
    if (ocg_header_hist_fwd_btn().right > ocg_header_hist_fwd_btn().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "header.forward", "Forward", ocg_header_hist_fwd_btn(), OCG_ATOK(OCG_AT_HIST, 1));
    if (ocg_header_hist_list_btn().right > ocg_header_hist_list_btn().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "header.history", "Recent places", ocg_header_hist_list_btn(), OCG_ATOK(OCG_AT_HIST, 2));
    /* The search results' filters panel, each control by its operator. */
    {
        const oca_model *am = ocg_ui_model();
        static const char *const SFL[OCG_SF_N] = { "From", "In", "Has files", "Has links", "Has images",
                                               "Has videos", "After", "Before", "On" };
        for (int k = 0; am && am->search_open && k < OCG_SF_N && n < OCG_ACC_MAX; k++) {
            if (ocg_search_sf_r()[k].right <= ocg_search_sf_r()[k].left) continue;
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "search.filter.%s", g_sf_aid[k]);
            acc_push(items, &n, k >= OCG_SF_AFTER ? OCG_ACC_COMPOSER : OCG_ACC_BUTTON, aid, SFL[k], ocg_search_sf_r()[k],
                     OCG_ATOK(OCG_AT_SFILTER, (uint64_t)k));
        }
    }
    /* The top bar's one search field, named for what it searches now. */
    if (ocg_field_srch() && ocg_field_srch()->visible && ocg_search_top_box().right > ocg_search_top_box().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_COMPOSER, "topbar.search", ocg_header_top_ph(), ocg_search_top_box(), OCG_ATOK(OCG_AT_TOPSEARCH, 0));
    if (ocg_header_top_clear().right > ocg_header_top_clear().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "topbar.clear", "Clear search", ocg_header_top_clear(), OCG_ATOK(OCG_AT_TOPCLEAR, 0));
    if (ocg_ui_scene_dy() > 0 && ocg_header_top_help().right > ocg_header_top_help().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "topbar.help", "Help", ocg_header_top_help(), OCG_ATOK(OCG_AT_TOPHELP, 0));
    if (ocg_members_mem_addppl().right > ocg_members_mem_addppl().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "members.addperson", "Add person", ocg_members_mem_addppl(), OCG_ATOK(OCG_AT_MEMADDPPL, 0));
    if (ocg_members_grp_plus().right > ocg_members_grp_plus().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_BUTTON, "members.addgroup", "Add a group", ocg_members_grp_plus(), OCG_ATOK(OCG_AT_GRPPLUS, 0));
    for (int i = 0; i < ocg_calls_n_call_rows() && n < OCG_ACC_MAX; i++) {
        const oca_call_view *cv = oca_model_call_from(m, ocg_calls_call_rows()[i].ch);
        char aid[OCG_ACC_AID_MAX], nm[160], lbl[96];
        ocg_calls_call_conv_label(m, ocg_calls_call_rows()[i].ch, lbl, sizeof lbl);
        snprintf(aid, sizeof aid, "sidebar.calls.%llu", (unsigned long long)ocg_calls_call_rows()[i].ch);
        snprintf(nm, sizeof nm, "Call in %s: %u in it%s", lbl, cv ? (unsigned)cv->n_parts : 0u,
                 cv && oca_model_call_invited(cv, m->user_id) ? ", you are invited" : "");
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_calls_call_rows()[i].r, OCG_ATOK(OCG_AT_MENU, OCG_CC_ROW0 + i));
    }
    if (ocg_calls_cstrip().right > ocg_calls_cstrip().left && n + 3 <= OCG_ACC_MAX) {
        int mu = ocg_calls_call_engine() && occ_call_engine_muted(ocg_calls_call_engine());
        acc_push(items, &n, OCG_ACC_BUTTON, "strip.call", "Back to the call", ocg_calls_cstrip(), OCG_ATOK(OCG_AT_MENU, OCG_CC_OPEN));
        acc_push(items, &n, OCG_ACC_BUTTON, "strip.mute", mu ? "Microphone: muted" : "Microphone: on",
                 ocg_calls_cstrip_mute(), OCG_ATOK(OCG_AT_MENU, OCG_CC_MUTE));
        acc_push(items, &n, OCG_ACC_BUTTON, "strip.leave", "Leave the call", ocg_calls_cstrip_leave(), OCG_ATOK(OCG_AT_MENU, OCG_CC_LEAVE));
    }
    for (int i = 0; i < ocg_msgtext_n_call_btns() && n < OCG_ACC_MAX; i++)
        acc_push(items, &n, OCG_ACC_BUTTON, ocg_msgtext_call_btns()[i].aid, ocg_msgtext_call_btns()[i].name, ocg_msgtext_call_btns()[i].r,
                 OCG_ATOK(OCG_AT_MENU, (uint64_t)ocg_msgtext_call_btns()[i].cmd));
    /* The shared picture itself, by whose it is; invoking it goes full screen. */
    if (ocg_calls_share_stage().right > ocg_calls_share_stage().left && n < OCG_ACC_MAX) {
        const char *sn = oca_model_user_name(m, m->call.sharer);
        char nm[160];
        snprintf(nm, sizeof nm, "%s's shared screen", (sn && sn[0]) ? sn : "Someone");
        acc_push(items, &n, OCG_ACC_LISTITEM, "call.share.stage", nm, ocg_calls_share_stage(), OCG_ATOK(OCG_AT_MENU, OCG_CC_SHARE_FULL));
    }
    if (ocg_sidebar_sb_unread_chip().right > ocg_sidebar_sb_unread_chip().left && n < OCG_ACC_MAX)
        acc_push(items, &n, OCG_ACC_TAB, "sidebar.unreads",
                 ocg_menu_sb()->unreads_only ? "Unreads only: on" : "Unreads only: off",
                 ocg_sidebar_sb_unread_chip(), OCG_ATOK(OCG_AT_MENU, 85));
    /* The Home sidebar's destinations shelf. */
    for (int i = 0; i < ocg_sidebar_n_shelf() && n < OCG_ACC_MAX; i++) {
        const char *a = view_aid(ocg_sidebar_shelf_rows()[i].view);
        char aid[OCG_ACC_AID_MAX];
        snprintf(aid, sizeof aid, "shelf.%s", a);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, a,
                 ocg_draw_rf(OCG_RAIL_W, ocg_sidebar_shelf_rows()[i].top, OCG_RAIL_W + OCG_SIDEBAR_W, ocg_sidebar_shelf_rows()[i].bot),
                 OCG_ATOK(OCG_AT_VIEW, (uint64_t)(ocg_sidebar_shelf_rows()[i].view + 1000)));
    }

    /* The composer's controls. Send carries the state a test needs to assert on
     * in its NAME, since an element that is present but refuses is the case a
     * locator alone cannot distinguish. */
    /* The recording and sharing bars are windows of their own, published to
     * the system on their own (a11y.*.c); the harness reads only this tree, so
     * there they are listed here too: their buttons by their invoke, their line. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (ocg_plat_harness_active())
        for (int b = 0; b < 2; b++) {
            const ocg_acc_item *bi = NULL; const char *bl = NULL;
            int nb = ocg_bars_published(b, &bi, &bl);
            for (int k = 0; k < nb && n < OCG_ACC_MAX; k++) {
                items[n] = bi[k];
                items[n].l = 1; items[n].t = 1; items[n].r = 2; items[n].b = 2;   /* another window's: pressed by its invoke */
                n++;
            }
            if (nb && bl && bl[0]) acc_push(items, &n, OCG_ACC_LISTITEM, b ? "sharebar.line" : "recbar.line", bl, ocg_draw_rf(1, 1, 2, 2), 0);
        }
    if (ocg_plat_harness_active() && ocg_bars_shareover_strokes() >= 0) {
        char ov[32];                         /* what viewers draw, over the share: a window of its own too */
        snprintf(ov, sizeof ov, "%d drawn", ocg_bars_shareover_strokes());
        acc_push(items, &n, OCG_ACC_LISTITEM, "shareover", ov, ocg_draw_rf(1, 1, 2, 2), 0);
    }
#endif
    /* The video overlay's buttons, named for what they do (REQ-290). */
    if (OCG_VM_UP()) {
        /* In OCG_VMC_* order, one for each: a command added there is added here. */
        static const char *VMID[] = { "", "composer.video", "rec.record", "rec.stop", "rec.discard",
                                      "rec.retake", "rec.send", "rec.privacy", "player.play",
                                      "player.mute", "player.download", "player.export", "vm.close", "rec.camera", "rec.mic",
                                      "rec.quality", "rec.source", "rec.corner", "rec.computersound", "composer.audio", "player.captions" };
        for (int i = 0; i < ocg_composer_n_vm_btns(); i++) {
            int cmd = ocg_composer_vm_btns()[i].cmd;
            const char *aid = (cmd > 0 && cmd < (int)(sizeof VMID / sizeof VMID[0])) ? VMID[cmd] : "vm.button";
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_composer_vm_btns()[i].label, ocg_composer_vm_btns()[i].r, OCG_ATOK(OCG_AT_VIDEO, cmd));
        }
        acc_push(items, &n, OCG_ACC_BUTTON, "vm.dismiss", "Close", ocg_composer_vm_close_rect(), OCG_ATOK(OCG_AT_VIDEO, OCG_VMC_CLOSE));
    }
    /* The tables in the field, each its card's Edit and Remove (MARKDOWN.md
     * §6), named for the table's size; the conversation's composer and the
     * New message pane's are the one field. */
    for (int i = 0; i < ocg_composer_n_ed_chit() && n < OCG_ACC_MAX; i++) {
        const ocg_ed_cardhit *h = &ocg_composer_ed_chit()[i];
        const oca_table *t = ocg_composer_ed_tab_at(h->ch);
        if (!t) continue;
        char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
        int slot = h->ch - OCG_ED_TAB_BASE;
        snprintf(aid, sizeof aid, "composer.table.%d", slot);
        snprintf(nm, sizeof nm, "Table: %u row%s \xC3\x97 %u column%s", (unsigned)t->rows, t->rows == 1 ? "" : "s",
                 (unsigned)t->cols, t->cols == 1 ? "" : "s");
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, h->vis, OCG_ATOK(OCG_AT_CTABLE, (uint64_t)slot * 2));
        snprintf(aid, sizeof aid, "composer.table.%d.edit", slot);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, "Edit table", h->edit, OCG_ATOK(OCG_AT_CTABLE, (uint64_t)slot * 2));
        snprintf(aid, sizeof aid, "composer.table.%d.remove", slot);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, "Remove table", h->rm, OCG_ATOK(OCG_AT_CTABLE, (uint64_t)slot * 2 + 1));
    }
    /* The paste chooser's choices. */
    if (ocg_composer_pch_open()) {
        static const char *const PID[OCG_PCH_N] = { "paste.table", "paste.image", "paste.text" };
        static const char *const PNM[OCG_PCH_N] = { "Paste as a table", "Paste as an image", "Paste as text" };
        for (int k = 0; k < OCG_PCH_N && n < OCG_ACC_MAX; k++)
            if (ocg_composer_pastechoice_offered(k))
                acc_push(items, &n, OCG_ACC_BUTTON, PID[k], PNM[k], ocg_composer_pch_btn()[k], OCG_ATOK(OCG_AT_PASTECHOICE, (uint64_t)k));
    }
    if (ocg_ui_main_is_conversation()) {
        n = acc_tray(items, n);
        acc_push(items, &n, OCG_ACC_BUTTON, "composer.attach", "Attach a file",
                 ocg_composer_attach_btn(), OCG_ATOK(OCG_AT_MENU, 7));
        acc_push(items, &n, OCG_ACC_BUTTON, "composer.video", "Record a video message",
                 ocg_composer_video_btn(), OCG_ATOK(OCG_AT_VIDEO, OCG_VMC_OPEN));
        acc_push(items, &n, OCG_ACC_BUTTON, "composer.audio", "Record an audio clip",
                 ocg_composer_audio_btn(), OCG_ATOK(OCG_AT_VIDEO, OCG_VMC_OPEN_AUDIO));

        acc_push(items, &n, OCG_ACC_BUTTON, "composer.emoji", "Emoji", ocg_composer_emoji_btn(),
                 OCG_ATOK(OCG_AT_EMOJI, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "composer.mention", "Mention someone", ocg_composer_at_btn(),
                 OCG_ATOK(OCG_AT_MENTION, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "composer.time", "Insert a time", ocg_composer_time_btn(),
                 OCG_ATOK(OCG_AT_TIMEINS, 0));
        /* Invoke cannot be held, so the microphone toggles for assistive
         * technology: invoke to talk, invoke again to stop. The state is in the
         * name, as the toggle's is. */
        {
            uint8_t dm = ocg_composer_dict() ? ocvo_dictate_mode(ocg_composer_dict()) : 0xFF;
            acc_push(items, &n, OCG_ACC_BUTTON, "composer.mic",
                     dm == OCW_STT_MODE_PTT ? "Talk, listening" : "Talk", ocg_composer_mic_btn(), OCG_ATOK(OCG_AT_VOICE, 0));
            acc_push(items, &n, OCG_ACC_BUTTON, "composer.freetalk",
                     dm == OCW_STT_MODE_FREE ? "Free talk, on" : "Free talk, off", ocg_composer_freetalk_btn(),
                     OCG_ATOK(OCG_AT_VOICE, 1));
        }
        if (ocg_composer_also_btn().right > ocg_composer_also_btn().left) {
            const oca_model *am = ocg_ui_model();
            char al[180];
            if (am) ocg_composer_also_label(am, al, sizeof al); else snprintf(al, sizeof al, "Also send");
            size_t k = strlen(al);
            snprintf(al + k, sizeof al - k, ocg_composer_also_chan() ? ", on" : ", off");
            acc_push(items, &n, OCG_ACC_BUTTON, "composer.also_channel", al, ocg_composer_also_btn(), OCG_ATOK(OCG_AT_ALSO, 0));
        }
        acc_push(items, &n, OCG_ACC_BUTTON, "composer.send",
                 ocg_composer_ed_len() ? "Send" : "Send, nothing to send", ocg_composer_send_btn(), OCG_ATOK(OCG_AT_SEND, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "composer.schedule",
                 ocg_composer_ready() ? "Send later" : ocg_composer_named_here() ? "Send later, named drafts" : "Send later, nothing to schedule",
                 ocg_composer_sched_btn(), OCG_ATOK(OCG_AT_SCHEDMENU, 0));
        static const char *FMT_AID[OCG_FMT_COUNT] = {
            "bold", "italic", "strike", "code", "quote", "bullets", "numbers", "table"
        };
        for (int i = 0; i < OCG_FMT_COUNT && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "composer.format.%s", FMT_AID[i]);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_composer_fmt_name[i], ocg_composer_fmt_btn()[i],
                     OCG_ATOK(OCG_AT_FMT, i));
        }
        if (ocg_composer_preview_btn().right > ocg_composer_preview_btn().left && n < OCG_ACC_MAX)
            acc_push(items, &n, OCG_ACC_BUTTON, "composer.preview",
                     ocg_draw_preview() ? "Back to editing" : "Preview the message",
                     ocg_composer_preview_btn(), OCG_ATOK(OCG_AT_PREVIEW, 0));
    }

    /* Admin > Groups' Add people: the same control as New message's To field,
     * named for what it does here. */
    if (ocg_ui_view() == OCG_VIEW_ADMIN && ocg_emoji_adm_tab() == OCG_ADM_GROUPS && ocg_composer_grp_sel() && ocg_composer_tgt_host() == OCG_TGT_HOST_GROUP) {
        const oca_model *am = ocg_ui_model();
        const oca_group_view *gv = am ? oca_model_group(am, ocg_composer_grp_sel()) : NULL;
        char nm[OCG_ACC_NAME_MAX];
        size_t used = (size_t)snprintf(nm, sizeof nm, "Add people to @%s:", gv ? gv->handle : "");
        for (int i = 0; i < ocg_composer_n_tgt_chip() && used + 24 < sizeof nm; i++)
            used += (size_t)snprintf(nm + used, sizeof nm - used, " @%s", ocg_composer_tgt_chip()[i].name);
        if (!ocg_composer_n_tgt_chip()) snprintf(nm + used, sizeof nm - used, " nobody chosen yet");
        for (int i = 0; i < ocg_composer_n_tgt_chip() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX], label[OCG_ACC_NAME_MAX];
            snprintf(aid, sizeof aid, "groups.add.chosen.%d", i);
            snprintf(label, sizeof label, "Remove %s", ocg_composer_tgt_chip()[i].name);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, label, ocg_composer_tgt_chip_x()[i], OCG_ATOK(OCG_AT_GRPCHIP, i));
        }
        acc_push(items, &n, OCG_ACC_COMPOSER, "groups.add.people", nm, ocg_composer_tgt_box(), OCG_ATOK(OCG_AT_GRPTO, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "groups.add.commit",
                 ocg_composer_n_tgt_chip() ? "Add" : "Add, nobody chosen yet", ocg_composer_grp_add_btn(), OCG_ATOK(OCG_AT_GRPADD, 0));
        g_acc_layer = 1;
        for (int i = 0; i < ocg_composer_n_tgt() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "groups.add.match.%d", i);
            if (ocg_composer_tgt_rows()[i].right <= ocg_composer_tgt_rows()[i].left) continue;
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_composer_tgt()[i].name, ocg_composer_tgt_rows()[i], OCG_ATOK(OCG_AT_GRPPICK, i));
        }
        g_acc_layer = 0;
    }

    /* The members pane's Add people: the same control, named for the channel. */
    if (ocg_composer_chan_pick_live()) {
        const oca_model *cm = ocg_ui_model();
        const oca_channel *cc = cm ? oca_model_channel((oca_model *)cm, ocg_ui_sel()) : NULL;
        char where[96] = "";
        if (cc) ocg_ui_channel_label(cm, cc, where, sizeof where);
        char nm[OCG_ACC_NAME_MAX];
        size_t used = (size_t)snprintf(nm, sizeof nm, "Add people to %s:", where);
        for (int i = 0; i < ocg_composer_n_tgt_chip() && used + 24 < sizeof nm; i++)
            used += (size_t)snprintf(nm + used, sizeof nm - used, " @%s", ocg_composer_tgt_chip()[i].name);
        if (!ocg_composer_n_tgt_chip()) snprintf(nm + used, sizeof nm - used, " nobody chosen yet");
        for (int i = 0; i < ocg_composer_n_tgt_chip() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX], label[OCG_ACC_NAME_MAX];
            snprintf(aid, sizeof aid, "members.add.chosen.%d", i);
            snprintf(label, sizeof label, "Remove %s", ocg_composer_tgt_chip()[i].name);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, label, ocg_composer_tgt_chip_x()[i], OCG_ATOK(OCG_AT_GRPCHIP, i));
        }
        acc_push(items, &n, OCG_ACC_COMPOSER, "members.add.people", nm, ocg_composer_tgt_box(), OCG_ATOK(OCG_AT_GRPTO, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "members.add.commit",
                 ocg_composer_n_tgt_chip() ? "Add" : "Add, nobody chosen yet", ocg_composer_mem_pick_add(), OCG_ATOK(OCG_AT_GRPADD, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "members.add.cancel", ocg_members_add_skips() ? "Skip" : "Cancel",
                 ocg_composer_mem_pick_cancel(), 0);
        g_acc_layer = 1;
        for (int i = 0; i < ocg_composer_n_tgt() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "members.add.match.%d", i);
            if (ocg_composer_tgt_rows()[i].right <= ocg_composer_tgt_rows()[i].left) continue;
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_composer_tgt()[i].name, ocg_composer_tgt_rows()[i], OCG_ATOK(OCG_AT_GRPPICK, i));
        }
        g_acc_layer = 0;
    }

    if (ocg_ui_view() == OCG_VIEW_NEWMSG) {
        char nm[OCG_ACC_NAME_MAX];
        nm[0] = 0;
        {
            size_t used = (size_t)snprintf(nm, sizeof nm, "To:");
            for (int i = 0; i < ocg_composer_n_tgt_chip() && used + 24 < sizeof nm; i++)
                used += (size_t)snprintf(nm + used, sizeof nm - used, " %s%s",
                                         ocg_composer_tgt_chip()[i].is_channel ? "#" : "@", ocg_composer_tgt_chip()[i].name);
            if (!ocg_composer_n_tgt_chip()) snprintf(nm + used, sizeof nm - used, " nobody chosen yet");
        }
        for (int i = 0; i < ocg_composer_n_tgt_chip() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX], label[OCG_ACC_NAME_MAX];
            snprintf(aid, sizeof aid, "newmsg.recipient.%d", i);
            snprintf(label, sizeof label, "Remove %s%s",
                     ocg_composer_tgt_chip()[i].is_channel ? "#" : "", ocg_composer_tgt_chip()[i].name);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, label, ocg_composer_tgt_chip_x()[i],
                     OCG_ATOK(OCG_AT_NMCHIP, i));
        }
        acc_push(items, &n, OCG_ACC_COMPOSER, "newmsg.to", nm, ocg_composer_tgt_box(), OCG_ATOK(OCG_AT_NMTO, 0));
        /* The matches are a dropdown: drawn last, over the message box below. */
        g_acc_layer = 1;
        for (int i = 0; i < ocg_composer_n_tgt() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "newmsg.match.%d", i);
            if (ocg_composer_tgt_rows()[i].right <= ocg_composer_tgt_rows()[i].left) continue;
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_composer_tgt()[i].name, ocg_composer_tgt_rows()[i],
                     OCG_ATOK(OCG_AT_NMPICK, i));
        }
        g_acc_layer = 0;
        acc_push(items, &n, OCG_ACC_COMPOSER, "newmsg.message", "Message", ocg_composer_nm_ed(),
                 OCG_ATOK(OCG_AT_NMBODY, 0));
        n = acc_tray(items, n);
        acc_push(items, &n, OCG_ACC_BUTTON, "newmsg.send",
                 ocg_composer_nm_ready() ? "Send" :
                 !ocg_composer_n_tgt_chip() ? "Send, nobody chosen yet" : "Send, nothing to send",
                 ocg_composer_nm_send(), OCG_ATOK(OCG_AT_SEND, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "newmsg.schedule",
                 (ocg_composer_n_tgt_chip() && ocg_composer_ed_len()) ? "Send later" : "Send later, nothing to schedule",
                 ocg_composer_nm_sched(), OCG_ATOK(OCG_AT_SCHEDMENU, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "newmsg.emoji", "Emoji", ocg_composer_nm_emoji(), OCG_ATOK(OCG_AT_EMOJI, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "newmsg.mention", "Mention someone", ocg_composer_nm_at(),
                 OCG_ATOK(OCG_AT_MENTION, 0));
        static const char *NFMT_AID[OCG_FMT_COUNT] = {
            "bold", "italic", "strike", "code", "quote", "bullets", "numbers", "table"
        };
        for (int i = 0; i < OCG_FMT_COUNT && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "newmsg.format.%s", NFMT_AID[i]);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, NFMT_AID[i], ocg_composer_fmt_btn()[i], OCG_ATOK(OCG_AT_FMT, i));
        }
    }

    /* Activity's filters, the Drafts tabs, and the two panes that are lists of
     * things rather than of messages. */
    if (ocg_ui_view() == OCG_VIEW_ACTIVITY) {
        static const char *AF_AID[OCG_AF_COUNT] = {
            "all", "mentions", "reactions", "threads", "unreads", "dms", "channels"
        };
        for (int i = 0; i < OCG_AF_COUNT && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "activity.filter.%s", AF_AID[i]);
            acc_push(items, &n, OCG_ACC_TAB, aid, AF_AID[i], ocg_activity_act_filters()[i],
                     OCG_ATOK(OCG_AT_ACTFILTER, i));
        }
        static const char *FROM_AID[OCA_ACT_FROM_COUNT] = { "anyone", "people", "agents" };
        for (int i = 0; i < OCA_ACT_FROM_COUNT && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX], nm[48];
            snprintf(aid, sizeof aid, "activity.from.%s", FROM_AID[i]);
            snprintf(nm, sizeof nm, "From: %s%s", FROM_AID[i], ocg_activity_act_from() == i ? ", selected" : "");
            acc_push(items, &n, OCG_ACC_TAB, aid, nm, ocg_activity_act_from_r()[i],
                     OCG_ATOK(OCG_AT_ACTFILTER, OCG_ACTIVITY_FROM_TOKEN + i));
        }
    }
    /* The hovered message's quick reactions, while the strip is up. A POPUP over
     * the row it belongs to -- covering it is what a hover strip does -- so it is
     * published on its own layer, like the new-message matches. Without that, six
     * chips paired with the row beneath them and the fit check reported twelve
     * collisions for a pointer resting on a message, which is as ordinary as a
     * state gets. */
    g_acc_layer = 1;
    for (int i = 0; i < ocg_msgtext_n_hrx() && n < OCG_ACC_MAX; i++) {
        char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
        snprintf(aid, sizeof aid, "msg.react.%d", i);
        snprintf(nm, sizeof nm, "%s, %s", ocg_msgtext_hrx()[i].emoji,
                 ocg_msgtext_hrx()[i].mine ? "yours: press to take it back" : "press to react");
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_msgtext_hrx()[i].r, OCG_ATOK(OCG_AT_HOVERREACT, (uint64_t)i));
    }
    g_acc_layer = 0;
    /* The who-reacted pane's chips: pressable, and each says what pressing does. */
    for (int i = 0; i < ocg_reactions_n_rxn_chip() && n < OCG_ACC_MAX; i++) {
        char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
        snprintf(aid, sizeof aid, "reactors.chip.%d", i);
        snprintf(nm, sizeof nm, "%s %d, %s", ocg_reactions_rxn_chip()[i].emoji, ocg_reactions_rxn_chip()[i].count,
                 ocg_reactions_rxn_chip()[i].mine ? "yours: press to take it back" : "press to react");
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_reactions_rxn_chip()[i].r, OCG_ATOK(OCG_AT_REACTCHIP, (uint64_t)i));
    }
    /* A muted person's folded reactions there, each its own Show (SET_USER_MUTE). */
    const oca_model *rxa = ocg_ui_model();
    for (int i = 0; rxa && rxa->reactlist_open && i < ocg_reactions_n_rx_show_hits() && n < OCG_ACC_MAX; i++) {
        char aid[OCG_ACC_AID_MAX];
        snprintf(aid, sizeof aid, "reactors.show.%d", i);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, "Show this reaction from a muted person",
                 ocg_reactions_rx_show_hits()[i].r, OCG_ATOK(OCG_AT_RXSHOW, (uint64_t)i));
    }
    /* Each poll's options (REQ-225), named by what they say, how many chose
     * them and whether you did; and its "See who voted". By identity -- the
     * message and the option -- never by where the row happens to be. */
    for (int i = 0; i < ocg_msgtext_n_pollhits() && n < OCG_ACC_MAX; i++) {
        const oca_model *pm = ocg_ui_model();
        const oca_poll_view *pv = pm ? oca_model_poll(pm, ocg_ui_msg_channel_of(ocg_msgtext_pollhits()[i].mid), ocg_msgtext_pollhits()[i].mid) : NULL;
        if (!pv || ocg_msgtext_pollhits()[i].idx >= pv->n_options) continue;
        char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
        uint8_t k = ocg_msgtext_pollhits()[i].idx;
        snprintf(aid, sizeof aid, "poll.%llu.%u", (unsigned long long)ocg_msgtext_pollhits()[i].mid, (unsigned)k);
        snprintf(nm, sizeof nm, "%s, %u vote%s%s", pv->labels[k], (unsigned)pv->counts[k],
                 pv->counts[k] == 1 ? "" : "s", ((pv->mine >> k) & 1) ? ", your choice" : "");
        acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_msgtext_pollhits()[i].r, OCG_ATOK(OCG_AT_POLLOPT, (uint64_t)i));
    }
    for (int i = 0; i < ocg_msgtext_n_pollwho() && n < OCG_ACC_MAX; i++) {
        char aid[OCG_ACC_AID_MAX];
        snprintf(aid, sizeof aid, "poll.%llu.voters", (unsigned long long)ocg_msgtext_pollwho()[i].mid);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, "See who voted", ocg_msgtext_pollwho()[i].r, OCG_ATOK(OCG_AT_POLLWHO, (uint64_t)i));
    }
    for (int i = 0; i < ocg_msgtext_n_polledit() && n < OCG_ACC_MAX; i++) {
        char aid[OCG_ACC_AID_MAX];
        snprintf(aid, sizeof aid, "poll.%llu.edit", (unsigned long long)ocg_msgtext_polledit()[i].mid);
        acc_push(items, &n, OCG_ACC_BUTTON, aid, "Edit poll", ocg_msgtext_polledit()[i].r, OCG_ATOK(OCG_AT_POLLEDIT, (uint64_t)i));
    }
    /* The summary pane (REQ-310): each topic's chevron, named by its title and
     * whether its details show, and each citation, named by its number and the
     * message it goes to. Ids and invokes both by identity -- topic, citation
     * number -- never by where the row happens to be. */
    if (ocg_ui_show_members() && ocg_ui_rp_mode() == OCG_RP_SUMMARY && m && m->summary_open) {
        for (int i = 0; i < ocg_summary_n_sumhits() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
            if (ocg_summary_sumhits()[i].kind == OCG_SH_NOTIFY || ocg_summary_sumhits()[i].kind == OCG_SH_CANCEL) {
                int notify = ocg_summary_sumhits()[i].kind == OCG_SH_NOTIFY;
                acc_push(items, &n, OCG_ACC_BUTTON, notify ? "summary.notify" : "summary.cancel",
                         notify ? "Notify me when ready" : "Cancel", ocg_summary_sumhits()[i].r,
                         OCG_ATOK(OCG_AT_SUMITEM, notify ? 200001ull : 200002ull));
                continue;
            }
            if (ocg_summary_sumhits()[i].kind == OCG_SH_RETRY) {
                acc_push(items, &n, OCG_ACC_BUTTON, "summary.retry", "Try again", ocg_summary_sumhits()[i].r,
                         OCG_ATOK(OCG_AT_SUMITEM, 200000ull));
                continue;
            }
            if (ocg_summary_sumhits()[i].kind == OCG_SH_TOGGLE) {
                int t = ocg_summary_sumhits()[i].topic;
                if (t < 0 || (size_t)t >= m->summary.n_topics) continue;
                snprintf(aid, sizeof aid, "summary.topic.%d", t);
                snprintf(nm, sizeof nm, "%s, details %s", m->summary.topics[t].title[0] ? m->summary.topics[t].title : "Topic",
                         ocg_summary_sum_closed(m, (size_t)t) ? "hidden" : "shown");
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_summary_sumhits()[i].r, OCG_ATOK(OCG_AT_SUMITEM, 100000ull + (uint64_t)t));
            } else {
                const oca_summary_source *src = oca_summary_source_of(&m->summary, ocg_summary_sumhits()[i].mid);
                snprintf(aid, sizeof aid, "summary.cite.%d", ocg_summary_sumhits()[i].num);
                snprintf(nm, sizeof nm, "Source %d%s%s", ocg_summary_sumhits()[i].num, src ? ": " : "", src ? src->author : "");
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_summary_sumhits()[i].r, OCG_ATOK(OCG_AT_SUMITEM, (uint64_t)ocg_summary_sumhits()[i].num));
            }
        }
    }
    if (ocg_ui_view() == OCG_VIEW_DRAFTS) {
        static const char *DT_AID[OCG_DTAB_COUNT] = { "drafts", "scheduled", "sent" };
        for (int i = 0; i < OCG_DTAB_COUNT && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "drafts.tab.%s", DT_AID[i]);
            acc_push(items, &n, OCG_ACC_TAB, aid, DT_AID[i], ocg_thread_dtab_hit()[i], OCG_ATOK(OCG_AT_DTAB, i));
        }
        /* Each draft, and its Delete: the list and its one destructive action were
         * drawn and clickable and absent from this tree. Delete is invoked through
         * the same menu command the context menu runs, so it asks first too. */
        if (ocg_thread_dtab() == OCG_DTAB_DRAFTS && m)
            for (int i = 0; i < ocg_activity_n_listrows() && n + 2 <= OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX], where[96] = "";
                const oca_channel *c = ocg_activity_listrows()[i].cid ? oca_model_channel((oca_model *)m, ocg_activity_listrows()[i].cid) : NULL;
                if (c) ocg_ui_channel_label(m, c, where, sizeof where);
                snprintf(aid, sizeof aid, "drafts.row.%d", i);
                /* A named draft (REQ-223) is called by its name. */
                const char *dname = NULL;
                for (size_t k = 0; ocg_activity_listrows()[i].did && k < m->n_drafts; k++)
                    if (m->drafts[k].name && m->drafts[k].id == ocg_activity_listrows()[i].did) dname = m->drafts[k].name;
                char kind[OCW_DRAFT_NAME_MAX + 24];
                if (dname) snprintf(kind, sizeof kind, "named draft %s", dname); else snprintf(kind, sizeof kind, "draft");
                snprintf(nm, sizeof nm, "%s%s %s %s", dname ? "Named draft " : "Draft", dname ? dname : "",
                         ocg_activity_listrows()[i].root ? "reply in" : "in", where[0] ? where : "a new message");
                acc_push(items, &n, OCG_ACC_LISTITEM, aid, nm, ocg_activity_listrows()[i].row, OCG_ATOK(OCG_AT_DRAFTROW, (uint64_t)i));
                snprintf(aid, sizeof aid, "drafts.delete.%d", i);
                snprintf(nm, sizeof nm, "Delete %s %s %s", kind, ocg_activity_listrows()[i].root ? "reply in" : "in",
                         where[0] ? where : "a new message");
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_activity_listrows()[i].act, OCG_ATOK(OCG_AT_DRAFTDEL, (uint64_t)i));
            }
    }
    if (ocg_ui_view() == OCG_VIEW_THREADS && m) {
        /* Each card's menu (Turn off replies, Mark as read), where it is drawn. */
        for (int i = 0; i < (int)m->n_threads && i < 32 && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "thread.card.%llu.menu", (unsigned long long)m->threads[i].root_id);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, "More actions for this thread", ocg_thread_follow_hit()[i], 0);
        }
        acc_push(items, &n, OCG_ACC_BUTTON, "threads.unreadonly",
                 ocg_thread_threads_unread() ? "Unreads only" : "All threads", ocg_thread_threads_unread_btn(),
                 OCG_ATOK(OCG_AT_THREADFILTER, 0));
        for (int i = 0; i < ocg_activity_n_listrows() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
            snprintf(aid, sizeof aid, "thread.card.%llu",
                     (unsigned long long)ocg_activity_listrows()[i].mid);
            {   /* Read as the card shows it: where, who began it, what it says, how many
                 * replies and how many new -- not the number it has in the database. */
                const oca_thread_view *tv = NULL;
                for (size_t k = 0; k < m->n_threads && !tv; k++)
                    if (m->threads[k].root_id == ocg_activity_listrows()[i].mid) tv = &m->threads[k];
                if (tv) {
                    const oca_channel *tc = oca_model_channel((oca_model *)m, tv->channel_id);
                    const char *who = oca_model_user_name(m, tv->root_author);
                    char place[96];
                    if (tc && tc->kind != OCW_CHANNEL_KIND_DM && tc->name) snprintf(place, sizeof place, "#%s", tc->name);
                    else snprintf(place, sizeof place, "a direct message");
                    int o2 = snprintf(nm, sizeof nm, "%s, %s: %s, %u %s", place, who && who[0] ? who : "someone",
                                      tv->preview ? tv->preview : "", (unsigned)tv->reply_count, tv->reply_count == 1 ? "reply" : "replies");
                    if (tv->unread && o2 > 0 && (size_t)o2 < sizeof nm) snprintf(nm + o2, sizeof nm - (size_t)o2, ", %u new", (unsigned)tv->unread);
                } else snprintf(nm, sizeof nm, "Thread");
            }
            acc_push(items, &n, OCG_ACC_LISTITEM, aid, nm, ocg_activity_listrows()[i].row,
                     OCG_ATOK(OCG_AT_THREAD, ocg_activity_listrows()[i].mid));
        }
    }
    /* THE FILES VIEW'S OWN CONTROLS. Everything below was drawn, clickable and
     * absent from this tree, so the view offered a screen reader the rail and
     * the shelf and nothing else in it -- and REQ-290 asks the opposite.
     *
     * The second cost is the one that took longest to see. The layout fit check
     * is built from this tree, so a view that publishes nothing is a view the
     * check has no opinion about: the filter chips have been overlapping each
     * other above 100% scale, visibly, with one label buried under the next,
     * and the check called the view clean because as far as it knew the view
     * was empty. An element that is not published is not merely unreachable, it
     * is unwatched. */
    if (ocg_ui_view() == OCG_VIEW_FILES) {
        acc_push(items, &n, OCG_ACC_BUTTON, "files.upload", "Upload",
                 ocg_files_file_up_btn(), OCG_ATOK(OCG_AT_FUPLOAD, 0));
        /* The next page, while the daemon says there is one. */
        if (ocg_files_file_more_btn().right > ocg_files_file_more_btn().left && n < OCG_ACC_MAX)
            acc_push(items, &n, OCG_ACC_BUTTON, "files.loadmore", "Load more files",
                     ocg_files_file_more_btn(), OCG_ATOK(OCG_AT_FMORE, 0));
        for (int i = 0; i < OCG_FS_SCOPES && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "files.scope.%d", i);
            acc_push(items, &n, OCG_ACC_TAB, aid, ocg_files_fs_label[i], ocg_files_file_scopes()[i],
                     OCG_ATOK(OCG_AT_FSCOPE, i));
        }
        acc_push(items, &n, OCG_ACC_BUTTON, "files.type",
                 ocg_files_file_filter() == OCG_FF_ALL ? "Types" : ocg_files_ff_label[ocg_files_file_filter()],
                 ocg_files_file_type_btn(), OCG_ATOK(OCG_AT_FTYPE, 0));
        acc_push(items, &n, OCG_ACC_BUTTON, "files.sort",
                 ocg_files_fsort_label[ocg_files_file_sort()], ocg_files_file_sort_btn(), OCG_ATOK(OCG_AT_FSORT, 0));
        /* The left column's destinations. "All files" is index 0 and carries a
         * channel id of 0, exactly as the click path reads it. */
        for (int i = 0; i < ocg_files_n_fchan_rows() && n < OCG_ACC_MAX; i++) {
            uint64_t cid = (i == 0) ? 0 : ocg_files_fchan()[i - 1].id;
            char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
            snprintf(aid, sizeof aid, "files.channel.%llu", (unsigned long long)cid);
            /* The channel's NAME comes from the model: this column's rows carry
             * an id and a count, not a name. */
            const oca_channel *fc = cid ? oca_model_channel((oca_model *)m, cid) : NULL;
            if (cid) snprintf(nm, sizeof nm, "#%s",
                              (fc && fc->name[0]) ? fc->name : "channel");
            else     snprintf(nm, sizeof nm, "All files");
            acc_push(items, &n, OCG_ACC_LISTITEM, aid, nm, ocg_files_fchan_rows()[i],
                     OCG_ATOK(OCG_AT_FCHAN, cid));
        }
    }
    /* The file rows, in BOTH places they are drawn -- the view and the
     * conversation's Files tab. Named by file id, so a row keeps its name when
     * the sort changes; `file.row.3` would be whichever file happens to be
     * third under today's ordering. */
    if (m && (ocg_ui_view() == OCG_VIEW_FILES || ocg_ui_tab() == OCG_TAB_FILES)) {
        for (int i = 0; i < ocg_files_n_filerows() && n < OCG_ACC_MAX; i++) {
            if ((size_t)ocg_files_filerows()[i].ix >= m->n_files) continue;
            const oca_file_view *f = &m->files[ocg_files_filerows()[i].ix];
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "file.row.%llu", (unsigned long long)f->id);
            acc_push(items, &n, OCG_ACC_LISTITEM, aid,
                     f->filename[0] ? f->filename : "file", ocg_files_filerows()[i].row,
                     OCG_ATOK(OCG_AT_FILEROW, f->id));
        }
    }
    if (ocg_ui_view() == OCG_VIEW_DIRECTORY && m) {
        for (int i = 0; i < ocg_activity_n_listrows() && n < OCG_ACC_MAX; i++) {
            uint64_t uid = ocg_activity_listrows()[i].mid;
            const char *nm = oca_model_user_name((oca_model *)m, uid);
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "people.row.%llu", (unsigned long long)uid);
            acc_push(items, &n, OCG_ACC_LISTITEM, aid, nm && nm[0] ? nm : "user",
                     ocg_activity_listrows()[i].row, OCG_ATOK(OCG_AT_PEOPLE, uid));
        }
    }

    /* A modal's buttons: the one surface where "press the primary" is the whole
     * interaction, and where clicking a measured point is least forgivable. */
modal_items:
    if (ocg_ui_modal_open()) {
        for (int i = 0; i < ocg_modal_n_modal_btns() && n < OCG_ACC_MAX; i++) {
            char aid[OCG_ACC_AID_MAX];
            /* Named for the uint16_t, so `modal.button.save` survives the button
             * moving and `modal.button.1` would not. */
            char low[32]; snprintf(low, sizeof low, "%s", ocg_modal_btns()[i].label);
            for (char *c = low; *c; c++) *c = (char)tolower((unsigned char)*c);
            snprintf(aid, sizeof aid, "modal.button.%s", low);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_modal_btns()[i].label,
                     ocg_modal_btns()[i].r, OCG_ATOK(OCG_AT_MODALBTN, i));
        }
        /* View source's text, read as one message would be (its start, up to
         * the name's limit; Copy has the whole). */
        if (ocg_ui_src_open() && ocg_transcript_src_text())
            acc_push(items, &n, OCG_ACC_MESSAGE, "source.body",
                     ocg_transcript_src_text()[0] ? ocg_transcript_src_text() : "This message has no text.", ocg_transcript_src_rect(), 0);
        /* New Call's own controls: its people, chips, results and devices. */
        for (int i = ocg_calls_nc_btn_from(); (ocg_ui_cpick_open() || ocg_ui_pj_open()) && i < ocg_calls_nc_btn_to() && i < ocg_msgtext_n_call_btns() && n < OCG_ACC_MAX; i++)
            acc_push(items, &n, OCG_ACC_BUTTON, ocg_msgtext_call_btns()[i].aid, ocg_msgtext_call_btns()[i].name, ocg_msgtext_call_btns()[i].r,
                     OCG_ATOK(OCG_AT_MENU, (uint64_t)ocg_msgtext_call_btns()[i].cmd));
        /* The Workspaces dialog's row buttons, named for the workspace rather
         * than the row, and only the part of each the list actually shows: one
         * scrolled under the footer is not on screen and is not published. */
        for (int i = 0; ocg_ui_wsmgr_open() && i < ocg_wsmgr_n_wsmgr_hits() && n < OCG_ACC_MAX; i++) {
            int row = ocg_wsmgr_hits()[i].row, act = ocg_wsmgr_hits()[i].act;
            ocg_rectf b = ocg_wsmgr_hits()[i].r;
            if (row < 0 || row >= ocg_workspaces_n_sw()) continue;
            if (b.top < ocg_wsmgr_list().top)       b.top = ocg_wsmgr_list().top;
            if (b.bottom > ocg_wsmgr_list().bottom) b.bottom = ocg_wsmgr_list().bottom;
            char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
            const char *verb = act == OCG_WSM_FORGET ? "Remove" : act == OCG_WSM_SIGNOUT ? "Sign out of" :
                               act == OCG_WSM_PICK ? "Pick to remove" : "Open";
            snprintf(aid, sizeof aid, "wsmgr.%s.%s",
                     act == OCG_WSM_FORGET ? "remove" : act == OCG_WSM_SIGNOUT ? "signout" : act == OCG_WSM_PICK ? "pick" : "go",
                     ocg_workspaces_sw()[row].ws);
            /* A pick says whether it is picked, and what the check found so far. */
            if (act == OCG_WSM_PICK) {
                int st = ocg_workspaces_wsp_state(ocg_workspaces_sw()[row].ws);
                snprintf(nm, sizeof nm, "%s %s, %s, %s", verb, ocg_workspaces_sw()[row].label,
                         st == OCG_WSP_ANSWERED ? "answered" : st == OCG_WSP_GONE ? "not reachable" : "checking",
                         ocg_workspaces_wsp_picked(ocg_workspaces_sw()[row].ws) ? "picked" : "not picked");
            } else snprintf(nm, sizeof nm, "%s %s", verb, ocg_workspaces_sw()[row].label);
            acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, b, OCG_ATOK(OCG_AT_WSMGR, i));
        }
        /* The status dialog publishes its content. */
        if (ocg_ui_status_open()) {
            acc_push(items, &n, OCG_ACC_BUTTON, "status.emoji", "Status emoji",
                     ocg_status_emoji_btn(), OCG_ATOK(OCG_AT_STATUSEMOJI, 0));
            for (int i = 0; i < ocg_status_n_status_suggs() && n < OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX];
                snprintf(aid, sizeof aid, "status.suggest.%d", i);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_status_suggs()[i].text,
                         ocg_status_suggs()[i].r, OCG_ATOK(OCG_AT_STATUSSUGG, i));
            }
            for (int k = 0; k < 5 && n < OCG_ACC_MAX; k++) {
                char aid[OCG_ACC_AID_MAX];
                snprintf(aid, sizeof aid, "status.clear.%d", k);
                acc_push(items, &n, OCG_ACC_TAB, aid, ocg_status_clears[k],
                         ocg_status_chip_hits()[k], OCG_ATOK(OCG_AT_STATUSCHIP, k));
            }
        }
        /* The summary range card (REQ-310): ids from the date, as the schedule
         * card's are. */
        if (ocg_ui_sr_open()) {
            acc_push(items, &n, OCG_ACC_BUTTON, "sumrange.prev", "Previous month", ocg_summary_sr_prev(), OCG_ATOK(OCG_AT_SUMCAL, 1));
            acc_push(items, &n, OCG_ACC_BUTTON, "sumrange.next", "Next month", ocg_summary_sr_next(), OCG_ATOK(OCG_AT_SUMCAL, 2));
            for (int i = 0; i < ocg_summary_n_sr_days() && n < OCG_ACC_MAX; i++) {
                if (!ocg_summary_sr_days()[i].on) continue;
                char aid[OCG_ACC_AID_MAX], nm[48];
                int ymd = ocg_summary_sr_days()[i].y * 10000 + (ocg_summary_sr_days()[i].m + 1) * 100 + ocg_summary_sr_days()[i].d;
                snprintf(aid, sizeof aid, "sumrange.day.%d", ymd);
                snprintf(nm, sizeof nm, "%s %d", ocg_composer_sch_months[ocg_summary_sr_days()[i].m], ocg_summary_sr_days()[i].d);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_summary_sr_days()[i].r, OCG_ATOK(OCG_AT_SUMCAL, (uint64_t)ymd));
            }
        }
        /* The jump-to-date calendar: ids from the date, as the range card's are. */
        if (ocg_ui_jc_open()) {
            acc_push(items, &n, OCG_ACC_BUTTON, "jumpcal.prev", "Previous month", ocg_jumpcal_jc_prev(), OCG_ATOK(OCG_AT_JUMPCAL, 1));
            if (ocg_jumpcal_jc_next().right > ocg_jumpcal_jc_next().left)
                acc_push(items, &n, OCG_ACC_BUTTON, "jumpcal.next", "Next month", ocg_jumpcal_jc_next(), OCG_ATOK(OCG_AT_JUMPCAL, 2));
            for (int i = 0; i < ocg_jumpcal_n_jc_days() && n < OCG_ACC_MAX; i++) {
                if (!ocg_jumpcal_jc_days()[i].on) continue;
                char aid[OCG_ACC_AID_MAX], nm[48];
                int ymd = ocg_jumpcal_jc_days()[i].y * 10000 + (ocg_jumpcal_jc_days()[i].m + 1) * 100 + ocg_jumpcal_jc_days()[i].d;
                snprintf(aid, sizeof aid, "jumpcal.day.%d", ymd);
                snprintf(nm, sizeof nm, "%s %d", ocg_composer_sch_months[ocg_jumpcal_jc_days()[i].m], ocg_jumpcal_jc_days()[i].d);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_jumpcal_jc_days()[i].r, OCG_ATOK(OCG_AT_JUMPCAL, (uint64_t)ymd));
            }
        }
        /* The table editor (MARKDOWN.md §6): the column count, the header
         * row, each column's alignment and remove, each row's remove, the add
         * buttons and every cell drawn, named by row and column. */
        if (ocg_ui_te_open() && ocg_composer_te_t()) {
            static const char *const ID[OCG_TEA_N] = { "cols.minus", "cols.plus", "header", "addrow", "addcol" };
            static const char *const NM[OCG_TEA_N] = { "Fewer columns", "More columns", "Header row", "Add row", "Add column" };
            for (int c = 0; c < OCG_TEA_N; c++) {
                char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
                snprintf(aid, sizeof aid, "tableed.%s", ID[c]);
                snprintf(nm, sizeof nm, "%s%s", NM[c], c == OCG_TEA_HEADER ? (ocg_composer_te_t()->header ? ": on" : ": off") : "");
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_te_control_rect((uint64_t)c), OCG_ATOK(OCG_AT_TABLEED, (uint64_t)c));
            }
            static const char *const AL[3] = { "left", "center", "right" };
            for (uint8_t k = 0; k < ocg_composer_te_t()->cols && n < OCG_ACC_MAX; k++) {
                char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
                for (int a = 0; a < 3; a++) {
                    snprintf(aid, sizeof aid, "tableed.col.%u.align.%s", (unsigned)k, AL[a]);
                    snprintf(nm, sizeof nm, "Column %u: align %s", (unsigned)k + 1, AL[a]);
                    acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_te_align()[k][a], OCG_ATOK(OCG_AT_TABLEED, (uint64_t)(OCG_TEA_ALIGN + k * 3 + a)));
                }
                snprintf(aid, sizeof aid, "tableed.col.%u.remove", (unsigned)k);
                snprintf(nm, sizeof nm, "Remove column %u", (unsigned)k + 1);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_te_rmcol()[k], OCG_ATOK(OCG_AT_TABLEED, (uint64_t)(OCG_TEA_RMCOL + k)));
            }
            for (int i = 0; i < ocg_composer_n_te_rmrow() && n < OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
                snprintf(aid, sizeof aid, "tableed.row.%u.remove", (unsigned)ocg_composer_te_rmrow()[i].r);
                snprintf(nm, sizeof nm, "Remove row %u", (unsigned)ocg_composer_te_rmrow()[i].r);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_te_rmrow()[i].b, OCG_ATOK(OCG_AT_TABLEED, (uint64_t)(OCG_TEA_RMROW + ocg_composer_te_rmrow()[i].r)));
            }
            for (int i = 0; i < ocg_composer_n_te_cells() && n < OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
                const ocg_te_cellhit *h = &ocg_composer_te_cells()[i];
                snprintf(aid, sizeof aid, "tableed.cell.%u.%u", (unsigned)h->r, (unsigned)h->c);
                snprintf(nm, sizeof nm, "%s %u, column %u: %.60s", h->r ? "Row" : "Header", (unsigned)h->r,
                         (unsigned)h->c + 1, oca_table_cell(ocg_composer_te_t(), h->r, h->c));
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, h->b, OCG_ATOK(OCG_AT_TABLEED, (uint64_t)(OCG_TEA_CELL + h->r * 100u + h->c)));
            }
        }
        /* The poll composer (REQ-225): its fields, each row's remove, Add
         * option, the two checks, the deadline's choice, months and days. Ids
         * by what each is -- the row's number, the day's date. */
        if (ocg_ui_pc_open()) {
            for (int c = 0; c < OCG_PCA_N; c++) {
                char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
                if (ocg_composer_pc_control_name(c, aid, sizeof aid, nm, sizeof nm))
                    acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_pc_control_rect((uint64_t)c), OCG_ATOK(OCG_AT_POLLCOMP, (uint64_t)c));
            }
            for (int i = 0; i < ocg_composer_n_pc_days() && n < OCG_ACC_MAX; i++) {
                if (!ocg_composer_pc_days()[i].on) continue;
                char aid[OCG_ACC_AID_MAX], nm[48];
                int ymd = ocg_composer_pc_days()[i].y * 10000 + (ocg_composer_pc_days()[i].m + 1) * 100 + ocg_composer_pc_days()[i].d;
                snprintf(aid, sizeof aid, "pollc.day.%d", ymd);
                snprintf(nm, sizeof nm, "%s %d", ocg_composer_sch_months[ocg_composer_pc_days()[i].m], ocg_composer_pc_days()[i].d);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_pc_days()[i].r, OCG_ATOK(OCG_AT_POLLCOMP, (uint64_t)ymd));
            }
        }
        /* The schedule card: ids from the DATE and the TIME, never the cell's
         * position, so `sched.day.20260918` survives the month changing layout. */
        if (ocg_ui_sch_open()) {
            if (ocg_composer_sch_prev().right > ocg_composer_sch_prev().left)
                acc_push(items, &n, OCG_ACC_BUTTON, "sched.prev", "Previous month", ocg_composer_sch_prev(), OCG_ATOK(OCG_AT_SCHED, 1));
            acc_push(items, &n, OCG_ACC_BUTTON, "sched.next", "Next month", ocg_composer_sch_next(), OCG_ATOK(OCG_AT_SCHED, 2));
            for (int i = 0; i < ocg_composer_n_sch_days() && n < OCG_ACC_MAX; i++) {
                if (!ocg_composer_sch_days()[i].on) continue;
                char aid[OCG_ACC_AID_MAX], nm[48];
                int ymd = ocg_composer_sch_days()[i].y * 10000 + (ocg_composer_sch_days()[i].m + 1) * 100 + ocg_composer_sch_days()[i].d;
                snprintf(aid, sizeof aid, "sched.day.%d", ymd);
                snprintf(nm, sizeof nm, "%s %d", ocg_composer_sch_months[ocg_composer_sch_days()[i].m], ocg_composer_sch_days()[i].d);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_sch_days()[i].r, OCG_ATOK(OCG_AT_SCHED, (uint64_t)ymd));
            }
            for (int i = 0; i < ocg_composer_n_sch_times() && n < OCG_ACC_MAX; i++) {
                if (!ocg_composer_sch_times()[i].on) continue;
                char aid[OCG_ACC_AID_MAX], nm[16];
                snprintf(aid, sizeof aid, "sched.time.%02d%02d", ocg_composer_sch_times()[i].min / 60, ocg_composer_sch_times()[i].min % 60);
                ocg_ui_sched_time_label((uint16_t)ocg_composer_sch_times()[i].min, nm, sizeof nm);
                acc_push(items, &n, OCG_ACC_BUTTON, aid, nm, ocg_composer_sch_times()[i].r,
                         OCG_ATOK(OCG_AT_SCHED, (uint64_t)(10000 + ocg_composer_sch_times()[i].min)));
            }
        }
        if (ocg_ui_prefs_open()) {
            for (int i = 0; i < OCG_PC_COUNT && n < OCG_ACC_MAX; i++)
                if (ocg_prefs_pref_cats()[i].right > ocg_prefs_pref_cats()[i].left) {
                    static const char *const CATAID[OCG_PC_COUNT] = { "appearance", "messages", "notifications",
                                                                  "system", "aiclients", "accessibility" };
                    char aid[OCG_ACC_AID_MAX];
                    snprintf(aid, sizeof aid, "prefs.cat.%s", CATAID[i]);
                    acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_prefs_pc_name[i], ocg_prefs_pref_cats()[i], OCG_ATOK(OCG_AT_PREFCAT, (uint64_t)i));
                }
            /* The shown category's choices (REQ-269, REQ-290), each where it is
             * drawn: a choice in a row of several is a tab, "<row>: <choice>",
             * with ", selected" on the current one, as the sidebar's unreads chip
             * carries its state; a row with one action is a button named for the
             * row. The id is the row's fixed name and the value the choice
             * stores, so neither wording nor layout moves it. Only what is on
             * screen: the rects were clipped to the scroller (hit_visible), and
             * acc_push drops an empty one. pref_row records a row right to left,
             * so each row's run is published back to front, in drawn order. */
            for (int i = 0; i < ocg_prefs_n_pref_hits() && n < OCG_ACC_MAX; ) {
                int j = i;
                while (j < ocg_prefs_n_pref_hits() && ocg_prefs_pref_hits()[j].row == ocg_prefs_pref_hits()[i].row) j++;
                const char *row_aid = ocg_prefs_pref_row_aid(ocg_prefs_pref_hits()[i].row);
                for (int k = j - 1; k >= i && row_aid && n < OCG_ACC_MAX; k--) {
                    char aid[OCG_ACC_AID_MAX], nm[OCG_ACC_NAME_MAX];
                    snprintf(aid, sizeof aid, "prefs.%s.%d", row_aid, ocg_prefs_pref_hits()[k].val);
                    uint64_t tok = OCG_ATOK(OCG_AT_PREFCHOICE, (uint64_t)ocg_prefs_pref_hits()[k].row * 256u + (uint64_t)ocg_prefs_pref_hits()[k].val);
                    if (j - i == 1) {
                        acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_prefs_pref_hits()[k].label, ocg_prefs_pref_hits()[k].r, tok);
                    } else {
                        snprintf(nm, sizeof nm, "%s: %s%s", ocg_prefs_pref_hits()[k].label, ocg_prefs_pref_hits()[k].text,
                                 ocg_prefs_pref_hits()[k].on ? ", selected" : "");
                        acc_push(items, &n, OCG_ACC_TAB, aid, nm, ocg_prefs_pref_hits()[k].r, tok);
                    }
                }
                i = j;
            }
            if (ocg_prefs_pref_cat() == OCG_PC_AICLIENTS)
                for (int i = 0; i < ocg_draw_n_agtbtns() && n < OCG_ACC_MAX; i++)
                    acc_push(items, &n, OCG_ACC_BUTTON, ocg_draw_agtbtns()[i].aid, ocg_draw_agtbtns()[i].name, ocg_draw_agtbtns()[i].r,
                             OCG_ATOK(OCG_AT_AGENTBTN, (uint64_t)i));
            for (int j = 0; ocg_prefs_pref_cat() == OCG_PC_APPEARANCE && j < ocg_ui_rail()->n && j < OCA_RAIL_MAX; j++) {
                const ocg_rectf *R[3] = { &ocg_prefs_nav_show()[j], &ocg_prefs_nav_up()[j], &ocg_prefs_nav_dn()[j] };
                static const char *const K[3] = { "show", "up", "down" };
                for (int k = 0; k < 3 && n < OCG_ACC_MAX; k++) {
                    if (R[k]->right <= R[k]->left) continue;
                    char aid[OCG_ACC_AID_MAX], label[96];
                    snprintf(aid, sizeof aid, "prefs.nav.%s.%s", ocg_ui_rail()->v[j].name, K[k]);
                    const char *vl = ocg_prefs_nav_label(ocg_ui_rail()->v[j].name);
                    /* A move that cannot happen is listed switched off: no invoke token (a11y.h). */
                    int on = k == 0 || (k == 1 ? ocg_prefs_nav_up_on()[j] : ocg_prefs_nav_dn_on()[j]);
                    if (k == 0) snprintf(label, sizeof label, "Show %s on the rail, %s", vl, ocg_ui_rail()->v[j].shown ? "on" : "off");
                    else        snprintf(label, sizeof label, "Move %s %s%s", vl, k == 1 ? "up" : "down", on ? "" : ", unavailable");
                    acc_push(items, &n, OCG_ACC_BUTTON, aid, label, *R[k], on ? OCG_ATOK(OCG_AT_NAVPREF, (uint64_t)(j * 4 + k)) : 0);
                }
            }
            for (int i = 0; i < OCG_QUICK_SLOTS && n < OCG_ACC_MAX; i++) {
                char aid[OCG_ACC_AID_MAX], nm[40], label[64];
                ocg_reactions_quick_slot_get(i, nm, sizeof nm);
                if (ocg_prefs_quick_tile()[i].right > ocg_prefs_quick_tile()[i].left) {
                    snprintf(aid, sizeof aid, "prefs.quick.%d", i);
                    snprintf(label, sizeof label, "Quick reaction %d: %s", i + 1, nm[0] ? nm : "empty");
                    acc_push(items, &n, OCG_ACC_BUTTON, aid, label, ocg_prefs_quick_tile()[i], OCG_ATOK(OCG_AT_QUICKSLOT, i));
                }
                if (ocg_prefs_quick_clear()[i].right > ocg_prefs_quick_clear()[i].left && n < OCG_ACC_MAX) {
                    snprintf(aid, sizeof aid, "prefs.quick.%d.clear", i);
                    snprintf(label, sizeof label, "Clear quick reaction %d", i + 1);
                    acc_push(items, &n, OCG_ACC_BUTTON, aid, label, ocg_prefs_quick_clear()[i], OCG_ATOK(OCG_AT_QUICKSLOT, 100 + i));
                }
            }
        }
        /* The action drawn inside a field's row (Edit profile's voice Play):
         * its label, or its busy label while it waits. */
        if (ocg_ui_form_open() && ocg_modal_form_has_action() && ocg_modal_form_action_field() >= 0 &&
            ocg_modal_form_action_btn().right > ocg_modal_form_action_btn().left && n < OCG_ACC_MAX) {
            char aid[OCG_ACC_AID_MAX];
            snprintf(aid, sizeof aid, "form.%d.action", ocg_modal_form_action_field());
            acc_push(items, &n, OCG_ACC_BUTTON, aid, ocg_modal_form_action_text(),
                     ocg_modal_form_action_btn(), OCG_ATOK(OCG_AT_FORMSIDE, 2));
        }
        if (ocg_ui_form_open() && ocg_modal_form_side()->on) {
            if (ocg_modal_form_side()->up_btn.right > ocg_modal_form_side()->up_btn.left && n < OCG_ACC_MAX)
                acc_push(items, &n, OCG_ACC_BUTTON, "form.avatar.upload", "Upload photo",
                         ocg_modal_form_side()->up_btn, OCG_ATOK(OCG_AT_FORMSIDE, 0));
            if (ocg_modal_form_side()->rm_btn.right > ocg_modal_form_side()->rm_btn.left && n < OCG_ACC_MAX)
                acc_push(items, &n, OCG_ACC_BUTTON, "form.avatar.remove", "Remove photo",
                         ocg_modal_form_side()->rm_btn, OCG_ATOK(OCG_AT_FORMSIDE, 1));
        }
    }

    /* Controls a painter drew with no item of their own, by their ids; then
     * the words on screen no item names -- a heading, a label, a note, an
     * inline error (draw.h). While a dialog or a menu owns the tree, only what
     * was drawn over the rest; and never a text an item already carries. */
drawn_words:
    g_acc_surface = ocg_draw_rf(0, 0, 0, 0);   /* the whole window */
    {
        int overlay = ocg_ui_modal_open() || ocg_ui_menu();
        for (int i = 0; i < ocg_draw_controls_n() && n < OCG_ACC_MAX; i++) {
            const char *aid = NULL;
            const ocg_draw_drawn *c = ocg_draw_control_at(i, &aid);
            if (overlay && c->layer < 1) continue;
            /* Invoked, pressed where it is drawn, as the pointer presses it:
             * with no token, a screen reader's press did nothing. */
            acc_push(items, &n, OCG_ACC_BUTTON, aid, c->text, c->r, OCG_ATOK(OCG_AT_DRAWN, (uint64_t)i));
        }
        int before = n;
        for (int i = 0; i < ocg_draw_drawn_n() && n < OCG_ACC_MAX; i++) {
            const ocg_draw_drawn *d = ocg_draw_drawn_at(i);
            if (overlay && d->layer < 1) continue;
            int cx = OCG_PX((d->r.left + d->r.right) / 2), cy = OCG_PXY((d->r.top + d->r.bottom) / 2);
            int covered = 0;
            for (int k = 0; k < before && !covered; k++) {
                const ocg_acc_item *it = &items[k];
                /* Carried already: drawn inside an item whose name says it. A
                 * word beside a control (a field's suffix) is its own. */
                covered = cx >= it->l && cx <= it->r && cy >= it->t && cy <= it->b && strstr(it->name, d->text) != NULL;
            }
            if (!covered) acc_push(items, &n, OCG_ACC_TEXT, "", d->text, d->r, 0);
        }
    }
    acc_keep(items, n);
    ocg_a11y_publish(items, n, ctext, caret, anchor);
}

/* This component's state, as the other components reach it. */
ocg_acc_item *ocg_access_acc_last(void) { return g_acc_last; }
int ocg_access_acc_last_n(void) { return g_acc_last_n; }
