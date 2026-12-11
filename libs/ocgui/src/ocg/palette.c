/* The command palette: switching, searching and picking a conversation, and
 * forwarding or moving a message to it. */

#include "ocg/palette.h"
#include "ocg/help.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "ocg/workspaces.h"

typedef struct { const char *label; int cmd; } palette_entry;

static uint64_t  g_fwd_mid;

static uint64_t  g_fwd_cid;

static uint64_t  g_move_mid;

static uint64_t  g_move_cid;

static uint64_t  g_move_to;

static int       g_pal_accepting;      /* inside ocg_palette_accept: see ocg_ui_palette_close */

static int       g_help;               /* the palette lists the help articles */

static int   g_pal_sel;

static ocg_rectf g_pal_panel;

static ocg_rectf g_pal_box;

static ocg_pal_rows g_pal_rows[16];

static int   g_n_pal_rows;

static const palette_entry g_palette[] = {
    { "Create a channel",        1  },
    { "New direct message",      6  },
    { "New group message",       83 },
    { "Search messages",         4  },
    { "Upload a file",           7  },
    { "Preferences",             70 },
    { "Notifications",           71 },
    { "Keyboard shortcuts",      72 },
    { "About OpenChime",         89 },
    { "What's new",              OCG_ABOUT_CMD_WHATSNEW },
    { "Help articles",           OCG_HELP_CMD_LIST },
    { "Show the tour",           OCG_HELP_CMD_TOUR },
    { "Mark all as read",        73 },
    { "Edit profile",            53 },
    { "Change password",         31 },
    { "Two-step sign-in",        32 },
    { "Change email address",    33 },
    { "Threads",                 74 },
    { "People",                  75 },
    /* Every rail view, so one hidden from the rail is still a step away. */
    { "Go to DMs",               OCG_GOTO_CMD_DMS },
    { "Go to Activity",          OCG_GOTO_CMD_ACTIVITY },
    { "Go to Files",             OCG_GOTO_CMD_FILES },
    { "Go to Later",             OCG_GOTO_CMD_LATER },
    { "Go to Admin",             OCG_GOTO_CMD_ADMIN },
    { "Notification schedule",   50 },
    { "Pause notifications for 30 minutes", 58 },
    { "Pause notifications for 1 hour",     59 },
    { "Pause notifications for 2 hours",    62 },
    { "Pause notifications until tomorrow", 63 },
    { "Pause notifications until a chosen time", 64 },
    { "Resume notifications",    57 },
    { "Set yourself active",     10 },
    { "Set yourself away",       11 },
    { "Invite people as member", 40 },
    { "Invite people as admin",  41 },
    { "Storage usage",           60 },
    { "Audit log",               61 },
    { "Manage groups",           87 },
    { "Manage custom emoji",     94 },
    { "Summarize this conversation", 88 },
    { "Create a poll",           90 },
    { "Create a snippet",        96 },
    { "Create a to-do list",     97 },
    { "Toggle unreads only in the sidebar", 85 },
    { "Reconnect now",           2  },
    { "Add a workspace",         80 },
    { "Sign out",                3  },
};

/* A move asked for and not yet answered: "Moved to #x." is said when the server
 * says it moved, not before, so a refusal is not preceded by a claim it worked. */
static struct { uint64_t mid; uint32_t moved_seq, error_seq; char note[160]; } g_move_wait;

void ocg_palette_move_send(uint64_t mid, uint64_t to) {
    if (!ocg_ui_client() || !mid || !to) return;
    const oca_model *m = ocg_ui_model();
    const oca_channel *dst = m ? oca_model_channel((oca_model *)m, to) : NULL;
    oca_client_move_message(ocg_ui_client(), mid, to, 0, 1);
    g_move_wait.mid = mid;
    g_move_wait.moved_seq = m ? m->moved_seq : 0;
    g_move_wait.error_seq = m ? m->error_seq : 0;
    snprintf(g_move_wait.note, sizeof g_move_wait.note, "Moved to #%s.", (dst && dst->name && dst->name[0]) ? dst->name : "channel");
    ocg_ui_invalidate();
}

void ocg_palette_move_tick(const oca_model *m) {
    if (!m || !g_move_wait.mid) return;
    if (m->moved_seq != g_move_wait.moved_seq && m->moved_mid == g_move_wait.mid) {
        ocg_feedback_confirm(g_move_wait.note);
        g_move_wait.mid = 0;
        ocg_ui_invalidate();
    } else if (m->error_seq != g_move_wait.error_seq && strstr(m->last_error, "move")) {
        g_move_wait.mid = 0;   /* refused: the refusal says so, and nothing claims it moved */
    } else if (!m->connected) {
        g_move_wait.mid = 0;
    }
}

static void move_pick(ocg_window *hwnd, uint64_t to_cid) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client() || !g_move_mid || !to_cid) return;
    const oca_channel *src = oca_model_channel((oca_model *)m, g_move_cid);
    const oca_channel *dst = oca_model_channel((oca_model *)m, to_cid);
    uint64_t mid = g_move_mid;
    g_move_mid = g_move_cid = 0;   /* the palette's next opening is a plain one */
    if (!dst) return;
    g_move_to = to_cid;
    if (!dst->is_public) {
        const oca_msg *msg = ocg_ui_find_msg(src, mid);
        char body[400];
        snprintf(body, sizeof body,
                 "#%s is private. Only its members will be able to read this %s, "
                 "and people in #%s who are not members of #%s will no longer see it.",
                 dst->name ? dst->name : "", (msg && msg->reply_count) ? "thread" : "message",
                 (src && src->name) ? src->name : "", dst->name ? dst->name : "");
        ocg_modal_confirm_open(hwnd, OCG_CONF_MESSAGE_MOVE, mid, "Move to a private channel?", body, "Move");
        return;
    }
    ocg_palette_move_send(mid, to_cid);
}

/* Send `mid` on to another conversation as a structured reference (REQ-057,
 * ARCH-117) — the ids only; see the note in the body below. */
static void forward_send(ocg_window *hwnd, uint64_t to_cid) {
    (void)hwnd;
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client() || !g_fwd_mid || !to_cid) return;
    const oca_channel *src = oca_model_channel((oca_model *)m, g_fwd_cid);
    const oca_msg *msg = ocg_ui_find_msg(src, g_fwd_mid);
    if (!msg) { ocg_feedback_failed("That message is no longer loaded."); g_fwd_mid = 0; return; }

    /* The attribution is NOT prose in the body (REQ-057). The two source ids
     * travel with the send and the daemon resolves the author, the excerpt and
     * the attachment count from the row it holds — so the recipient's client
     * renders a card it can recognise, rather than string-matching a sentence
     * anyone could equally have typed by hand, and this client cannot claim
     * someone said something they did not.
     *
     * The body carries no forwarder's note today: the transcript has no place
     * to type one at the moment the menu item is chosen. An empty body with a
     * reference is a bare forward, which is what the action means. */
    oca_client_forward(ocg_ui_client(), to_cid, "", g_fwd_cid, g_fwd_mid);

    const oca_channel *dst = oca_model_channel((oca_model *)m, to_cid);
    char note[160];
    if (dst && dst->kind == OCW_CHANNEL_KIND_DM) {
        const char *pn = oca_model_user_name((oca_model *)m, dst->peer_id);
        snprintf(note, sizeof note, "Forwarded to @%s.", (pn && pn[0]) ? pn : "them");
    } else {
        snprintf(note, sizeof note, "Forwarded to #%s.", (dst && dst->name[0]) ? dst->name : "channel");
    }
    ocg_feedback_confirm(note);
    g_fwd_mid = g_fwd_cid = 0;
    ocg_ui_invalidate();
}

void ocg_palette_open_help(ocg_window *hwnd) {
    ocg_palette_open(hwnd);
    g_help = 1;
}

void ocg_palette_open(ocg_window *hwnd) {
    (void)hwnd;
    g_help = 0;
    ocg_ui_pal_open_set(1); g_pal_sel = 0;
    if (ocg_field_pal_edit()) {
        ocg_field_set(ocg_field_pal_edit(), "");
        ocg_field_show(ocg_field_pal_edit(), 1);
        ocg_field_focus_set(ocg_field_pal_edit());
    }
    ocg_ui_invalidate();
}

void ocg_palette_accept(ocg_window *hwnd) {
    g_pal_accepting = 1;
    /* A pasted permalink is accepted here rather than in the composer, and that is
     * the deliberate half of the paste rule: pasting a link into the message box must keep
     * INSERTING it, because sharing a link is the common case. The palette is the
     * "jump to" surface, so following one there surprises nobody. */
    {
        char q[512] = "";
        if (ocg_field_pal_edit()) snprintf(q, sizeof q, "%s", ocg_field_pal_edit()->buf);
        if (q[0] && !strncmp(q, "openchime://", 12)) {
            g_pal_accepting = 0;
            ocg_ui_palette_close(hwnd);
            ocg_ui_permalink_follow(hwnd, q);
            return;
        }
    }
    if (g_pal_sel < 0 || g_pal_sel >= g_n_pal_rows) { g_pal_accepting = 0; ocg_ui_palette_close(hwnd); return; }
    int cmd = g_pal_rows[g_pal_sel].cmd;
    uint64_t cid = g_pal_rows[g_pal_sel].cid;
    ocg_ui_palette_close(hwnd);
    /* A pending forward makes the next conversation choice a destination rather
     * than a navigation. Command rows are ignored while forwarding — a
     * half-finished forward should not run "Upload a file…". */
    if (g_fwd_mid) {
        if (cid) forward_send(hwnd, cid);
        else     { g_fwd_mid = g_fwd_cid = 0; ocg_feedback_confirm("Forward cancelled."); }
        g_pal_accepting = 0;
        return;
    }
    if (g_move_mid) {
        if (cid) move_pick(hwnd, cid);
        else     { g_move_mid = g_move_cid = 0; ocg_feedback_confirm("Move cancelled."); }
        g_pal_accepting = 0;
        return;
    }
    if (cid) { ocg_ui_view_set(OCG_VIEW_HOME); ocg_ui_close_overlays(); ocg_ui_select_channel(cid); }
    else if (cmd) ocg_ui_command(hwnd, cmd);
    g_pal_accepting = 0;
}

/* Toasts, bottom-right of the window, newest nearest the composer. Drawn last so
 * nothing can hide them, and clipped to nothing else — they are the surface of
 * last resort for telling the user something failed. */
/* One action catalogue, shared by the palette. The `cmd` values are the same
 * ocg_dispatch_menu_dispatch codes the menus use, so the palette can never offer an action
 * the menus do not have or dispatch it differently. */

/* A help article matches when the words typed are in its title or its text,
 * any case. */
static int help_match(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return 1;
    size_t n = strlen(needle);
    for (const char *h = hay; *h; h++) {
        size_t k = 0;
        while (k < n && h[k] && tolower((unsigned char)h[k]) == tolower((unsigned char)needle[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}

/* Subsequence match, so "cp" finds "Change password" — the usual palette
 * behaviour, and cheap enough to run over the whole catalogue every frame. */
static int pal_match(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return 1;
    const char *n = needle;
    for (const char *h = hay; *h; h++) {
        if (tolower((unsigned char)*h) == tolower((unsigned char)*n)) { n++; if (!*n) return 1; }
    }
    return 0;
}

void ocg_palette_draw_palette(ocg_gfx *rt, const oca_model *m, float W, float H) {
    g_n_pal_rows = 0;
    if (!ocg_ui_pal_open()) { g_pal_panel = ocg_draw_rf(0, 0, 0, 0); return; }

    /* Dim the app behind it: the palette takes the keyboard, and saying so is
     * cheaper than having the user discover it by typing into nothing. */
    ocg_rectf all = ocg_draw_rf(0, 0, W, H);
    ocg_gfx_fill(rt, ocg_draw_gr(all), 0x000000, 0.35f);

    float pw = 520; if (pw > W - 80) pw = W - 80;
    float px = (W - pw) / 2, py = 96;
    float rowh = OCG_UIS(32), maxrows = g_help ? 16 : 10;

    char q[64] = "";
    if (ocg_field_pal_edit()) {
        snprintf(q, sizeof q, "%s", ocg_field_pal_edit()->buf);
    }

    /* Collect matches first so the panel can be sized to them. */
    struct { const char *label, *kind; int cmd; uint64_t cid; } hit[16];
    int nh = 0;
    /* The help articles, and nothing else, in help mode. */
    for (size_t i = 0; g_help && i < ocg_help_n && nh < 16 && OCG_HELP_CMD_ART0 + (int)i <= OCG_HELP_CMD_ART_LAST; i++)
        if (help_match(ocg_help_articles[i].title, q) || help_match(ocg_help_articles[i].body, q)) {
            hit[nh].label = ocg_help_articles[i].title; hit[nh].kind = "Help";
            hit[nh].cmd = OCG_HELP_CMD_ART0 + (int)i; hit[nh].cid = 0; nh++;
        }
    /* While a forward is pending the palette is a DESTINATION picker, so the action
     * rows are left out entirely. They were listed first, which put "Create
     * a channel" under the selection — and choosing an action mid-forward can only
     * cancel it. A list whose top item undoes the thing you started is worse than a
     * shorter list. */
    int picking = g_fwd_mid || g_move_mid || g_help;
    for (size_t i = 0; !picking && i < sizeof g_palette / sizeof g_palette[0] && nh < 12; i++)
        if (g_palette[i].cmd == 88 && !(m && ocg_ui_sel() && oca_model_summarize_available(m))) continue;   /* REQ-313 */
        else if (g_palette[i].cmd == 90 && !ocg_msgtext_poll_offered(m)) continue;   /* REQ-225 */
        else if (g_palette[i].cmd == OCG_GOTO_CMD_ADMIN && !(m && ocg_ui_self_role(m) >= OCW_ROLE_ADMIN)) continue;
        else if (g_palette[i].cmd == 40 && !(m && ocg_ui_self_role(m) >= OCW_ROLE_ADMIN)) continue;    /* invite: an admin's */
        else if (g_palette[i].cmd == 41 && !(m && ocg_ui_self_role(m) == OCW_ROLE_OWNER)) continue;    /* an admin invited: an owner's */
        else if (pal_match(g_palette[i].label, q)) {
            hit[nh].label = g_palette[i].label; hit[nh].kind = "Action";
            hit[nh].cmd = g_palette[i].cmd; hit[nh].cid = 0; nh++;
        }
    static char names[12][96];
    if (m && !g_help) for (size_t i = 0; i < m->n_channels && nh < 12; i++) {
        /* A move goes to another channel: never a direct conversation, never
         * where it already is, never an archived one (REQ-053). */
        if (g_move_mid && (m->channels[i].kind == OCW_CHANNEL_KIND_DM || m->channels[i].archived ||
                           m->channels[i].channel_id == g_move_cid)) continue;
        ocg_ui_channel_label(m, &m->channels[i], names[nh], sizeof names[nh]);
        if (!pal_match(names[nh], q)) continue;
        hit[nh].label = names[nh];
        hit[nh].kind = g_move_mid ? "Move to" : g_fwd_mid ? "Forward to" : "Go to";
        hit[nh].cmd = 0; hit[nh].cid = m->channels[i].channel_id; nh++;
    }
    if (nh > (int)maxrows) nh = (int)maxrows;
    if (g_pal_sel >= nh) g_pal_sel = nh ? nh - 1 : 0;
    if (g_pal_sel < 0) g_pal_sel = 0;

    /* The mode label needs its own band, or it collides with the first row — which
     * it did. Panel height and row origin both account for it. */
    float hint_h = picking ? 18.0f : 0.0f;
    /* Everything below the search box is measured from its bottom, since the box
     * follows the text scale. */
    float pb = 12 + OCG_SEARCH_BOX_H;
    /* THE PANEL STAYS INSIDE THE WINDOW. Its height was the row count times a
     * scaled row height plus its chrome, with nothing bounding it, so at large
     * text sizes it grew past the bottom of the window and its lower rows were
     * drawn where they could not be seen or clicked -- while the keyboard
     * happily selected them.
     *
     * The rows are what give way, and they scroll rather than being truncated:
     * Up and Down cycle through every match, so a list that only DREW the first
     * few would let Enter accept something never shown. */
    int vis = nh;
    {
        float chrome = pb + 12 + hint_h + 10;
        float room = H - py - 16 - chrome;
        int fits = (int)(room / rowh);
        if (fits < 1) fits = 1;
        if (vis > fits) vis = fits;
    }
    int pfirst = 0;
    if (g_pal_sel >= vis) pfirst = g_pal_sel - vis + 1;
    if (pfirst > nh - vis) pfirst = nh - vis;
    if (pfirst < 0) pfirst = 0;

    float ph = pb + 12 + hint_h + (nh ? vis * rowh : rowh) + 10;
    g_pal_panel = ocg_draw_rf(px, py, px + pw, py + ph);
    ocg_draw_fill_round(rt, ocg_draw_rf(px + 3, py + 5, px + pw + 3, py + ph + 5), OCG_R_OVERLAY, 0x000000);
    ocg_draw_fill_round(rt, g_pal_panel, OCG_R_OVERLAY, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_pal_panel, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);

    g_pal_box = ocg_draw_rf(px + 12, py + 12, px + pw - 12, py + pb);
    ocg_field_search_box_draw(rt, g_pal_box, OCG_COL_BASE);
    if (ocg_field_pal_edit()) ocg_field_draw(rt, ocg_field_pal_edit(), ocg_field_search_text_box(g_pal_box), OCG_COL_TEXT);
    /* Name the mode: the same panel means two things now, and a picker that does
     * not say which is a trap. */
    if (picking)
        ocg_draw_text(rt, g_help ? "Help articles" : g_move_mid ? "Move to" : "Forward to", ocg_draw_meta(),
                  ocg_draw_rf(px + 16, py + pb + 4, px + pw - 12, py + pb + 22), OCG_COL_ACCENT);

    float y = py + pb + 8 + hint_h;
    if (nh == 0) {
        ocg_draw_text(rt, g_help ? "No article mentions that."
                      : g_move_mid ? "No matching channel to move it to."
                      : g_fwd_mid ? "No matching conversation to forward to."
                                  : "No matching action or conversation.", ocg_draw_ui(),
                  ocg_draw_rf(px + 20, y, px + pw - 20, y + rowh), OCG_COL_FAINT);
        return;
    }
    for (int i = pfirst; i < pfirst + vis; i++) {
        ocg_rectf r = ocg_draw_rf(px + 6, y, px + pw - 6, y + rowh);
        if (i == g_pal_sel) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_ACCENT);
        ocg_draw_text(rt, hit[i].label, ocg_draw_ui(), ocg_draw_rf(px + 18, y, px + pw - 90, y + rowh),
                  i == g_pal_sel ? OCG_COL_ON_ACCENT : OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_RIGHT;
        ocg_draw_text(rt, hit[i].kind, ocg_draw_meta(),
                  ocg_draw_baseline_align(ocg_draw_rf(px + 18, y, px + pw - 90, y + rowh),
                                 ocg_draw_ui(), ocg_draw_meta(), px + 18, px + pw - 18),
                  i == g_pal_sel ? OCG_COL_ON_ACCENT : OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        {   /* A row, as a control: "<label>, <kind>", pressed as it is clicked. */
            char aid[32], nm[200];
            snprintf(aid, sizeof aid, "palette.%d", i - pfirst);
            snprintf(nm, sizeof nm, "%s, %s", hit[i].label, hit[i].kind);
            ocg_draw_control(aid, nm, r);
        }
        g_pal_rows[g_n_pal_rows].r = r;
        g_pal_rows[g_n_pal_rows].cmd = hit[i].cmd;
        g_pal_rows[g_n_pal_rows].cid = hit[i].cid;
        g_n_pal_rows++;
        y += rowh;
    }
}

int ocg_palette_pal_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    switch (key) {
    case OCG_KEY_ESCAPE: ocg_ui_palette_close(ocg_bars_main()); return 1;
    case OCG_KEY_RETURN: ocg_palette_accept(ocg_bars_main()); return 1;
    case OCG_KEY_UP:     g_pal_sel--; ocg_ui_invalidate(); return 1;
    case OCG_KEY_DOWN:   g_pal_sel++; ocg_ui_invalidate(); return 1;
    default: return 0;
    }
}

void ocg_palette_pal_changed(ocg_field *f) { (void)f; g_pal_sel = 0; }

/* This component's state, as the other components reach it. */
uint64_t ocg_palette_fwd_mid(void) { return g_fwd_mid; }
void     ocg_palette_fwd_mid_set(uint64_t mid) { g_fwd_mid = mid; }
void     ocg_palette_fwd_cid_set(uint64_t cid) { g_fwd_cid = cid; }
uint64_t ocg_palette_move_mid(void) { return g_move_mid; }
void     ocg_palette_move_mid_set(uint64_t mid) { g_move_mid = mid; }
void     ocg_palette_move_cid_set(uint64_t cid) { g_move_cid = cid; }
uint64_t ocg_palette_move_to(void) { return g_move_to; }
int      ocg_palette_pal_accepting(void) { return g_pal_accepting; }
void ocg_palette_pal_sel_set(int row) { g_pal_sel = row; }
ocg_rectf ocg_palette_pal_panel(void) { return g_pal_panel; }
const ocg_pal_rows *ocg_palette_pal_rows(void) { return g_pal_rows; }
int  ocg_palette_n_pal_rows(void) { return g_n_pal_rows; }
