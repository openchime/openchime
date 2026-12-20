/* Channel properties: one dialog for a channel's details and settings (chprops.h). */

#include "ocg/chprops.h"
#include "ocg/about.h"
#include "ocg/calls.h"
#include "ocg/feedback.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/modal.h"

enum { H_TAB = 1, H_STAR, H_NOTIFY, H_CALL, H_TOPIC, H_DESC, H_RENAME, H_LEAVE, H_ADD, H_REMOVE, H_HOOKS,
       H_VISIBILITY, H_ARCHIVE, H_MAIL, H_MAIL_COPY, H_MAIL_FROM, H_POST };

typedef struct { ocg_rectf r; int kind; uint64_t arg; } hit;

static uint64_t  g_cid;
static int       g_tab;
static hit       g_hits[96];
static int       g_n_hits;
static int       g_kfocus = -1;   /* the control Tab has reached, -1 none */
static ocg_field g_q;              /* the Members tab's search */
static int       g_q_made;
static ocg_rectf g_qbox;
static uint64_t  g_mail_asked;     /* its email address was asked for */
static uint64_t  g_asked;          /* the roster was asked for this channel */
static uint64_t  g_info_asked;     /* its creator and managers were asked for (GET_CHANNEL_INFO) */
static char      g_title[OCW_MAX_CHANNEL_NAME + 8];
static char      g_sub[48];

static const char *const TAB_NAME[OCG_CHP_TABS] = { "About", "Members", "Integrations", "Settings" };
static const char *const TAB_ID[OCG_CHP_TABS]   = { "about", "members", "integrations", "settings" };

static const oca_channel *chan(void) {
    const oca_model *m = ocg_ui_model();
    return m && g_cid ? oca_model_channel((oca_model *)m, g_cid) : NULL;
}

/* A manager of the channel, an admin or an owner, in it: who may rename and
 * archive it. Every change is a member's: the daemon refuses anyone not in it. */
static int may_manage(const oca_model *m, const oca_channel *c) {
    if (!c || !c->joined) return 0;
    if (ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) return 1;
    for (uint16_t i = 0; c && i < c->n_managers; i++) if (c->managers[i] == m->user_id) return 1;
    return 0;
}

static void add_hit(ocg_rectf r, int kind, uint64_t arg, const char *id, const char *name) {
    if (g_n_hits < (int)(sizeof g_hits / sizeof g_hits[0])) g_hits[g_n_hits++] = (hit){ r, kind, arg };
    if (id) ocg_draw_control(id, name ? name : "", r);
}

/* A button sized to its label at (x, y); its rect. */
static ocg_rectf button(ocg_gfx *rt, float x, float y, const char *label, uint32_t col, int primary) {
    float bw = ocg_draw_text_width(label, ocg_draw_meta()) + OCG_UIS(32.0f);
    ocg_rectf b = ocg_draw_rf(x, y, x + bw, y + OCG_UIS(28.0f));
    int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    if (primary) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_ACCENT_DIM : OCG_COL_ACCENT);
    else {
        if (hot) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    }
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), ocg_draw_rf(b.left, b.top + OCG_UIS(5.0f), b.right, b.bottom),
                  primary ? OCG_COL_ON_ACCENT : col);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    return b;
}

/* A label in faint capitals, then `text` wrapped; the y after them. */
static float section(ocg_gfx *rt, float x, float y, float w, const char *label, const char *text, int faint) {
    ocg_draw_text(rt, label, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(20.0f)), OCG_COL_FAINT);
    y += OCG_UIS(22.0f);
    float th = ocg_draw_text_height(text, ocg_draw_ui_w(), w);
    if (th < OCG_UIS(22.0f)) th = OCG_UIS(22.0f);
    ocg_draw_text(rt, text, ocg_draw_ui_w(), ocg_draw_rf(x, y, x + w, y + th), faint ? OCG_COL_FAINT : OCG_COL_TEXT);
    return y + th + OCG_UIS(8.0f);
}

static void who_list(const oca_model *m, const uint64_t *ids, int n, char *out, size_t cap) {
    out[0] = '\0';
    size_t at = 0;
    for (int i = 0; i < n && at + 4 < cap; i++) {
        const char *nm = oca_model_user_name((oca_model *)m, ids[i]);
        int k = snprintf(out + at, cap - at, "%s%s", i ? ", " : "", nm && nm[0] ? nm : "someone");
        if (k < 0) break;
        at += (size_t)k < cap - at ? (size_t)k : cap - at - 1;
    }
}

static void draw_about(ocg_gfx *rt, const oca_model *m, const oca_channel *c, float x, float y, float w) {
    char line[600];
    int mine = may_manage(m, c);
    /* The name, and Rename for whoever may. */
    snprintf(line, sizeof line, "%s%s", c->is_public ? "#" : "\U0001F512 ", c->name ? c->name : "");
    y = section(rt, x, y, w, "NAME", line, 0);
    if (mine) { ocg_rectf b = button(rt, x, y, "Rename", OCG_COL_MUTED, 0); add_hit(b, H_RENAME, 0, "chprops.rename", "Rename channel"); y = b.bottom + OCG_UIS(14.0f); }
    y = section(rt, x, y, w, "TOPIC", c->topic && c->topic[0] ? c->topic : "No topic set.", !(c->topic && c->topic[0]));
    if (c->joined) { ocg_rectf b = button(rt, x, y, "Edit topic", OCG_COL_MUTED, 0); add_hit(b, H_TOPIC, 0, "chprops.topic", "Edit topic"); y = b.bottom + OCG_UIS(14.0f); }
    if (!c->description_known && ocg_ui_client()) oca_client_get_channel_description(ocg_ui_client(), c->channel_id);
    y = section(rt, x, y, w, "DESCRIPTION", c->description ? c->description : c->description_known ? "No description yet." : "Loading…",
                !c->description);
    if (c->joined) { ocg_rectf b = button(rt, x, y, c->description ? "Edit description" : "Add a description", OCG_COL_MUTED, 0);
      add_hit(b, H_DESC, 0, "chprops.description", c->description ? "Edit description" : "Add a description"); y = b.bottom + OCG_UIS(14.0f); }
    /* Who made it and who runs it, as CHANNEL_INFO said: asked for here, once,
     * when not yet known. */
    if (!c->managers_known && g_info_asked != c->channel_id && ocg_ui_client()) {
        oca_client_get_channel_info(ocg_ui_client(), c->channel_id);
        g_info_asked = c->channel_id;
    }
    if (c->creator_id) {
        const char *cn = oca_model_user_name((oca_model *)m, c->creator_id);
        char when[40] = "";
        if (c->created_at) {
            time_t t = (time_t)(c->created_at / 1000); struct tm tv;
            if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, " on %d %b %Y", &tv);
        }
        snprintf(line, sizeof line, "%s%s", cn && cn[0] ? cn : "someone", when);
    } else snprintf(line, sizeof line, "Not known");
    y = section(rt, x, y, w, "CREATED BY", line, !c->creator_id);
    ocg_draw_control("chprops.created", line, ocg_draw_rf(x, y - OCG_UIS(30.0f), x + w, y - OCG_UIS(8.0f)));
    if (c->managers_known && c->n_managers) who_list(m, c->managers, c->n_managers, line, sizeof line);
    else snprintf(line, sizeof line, c->managers_known ? "No one: admins and owners run it." : "Not known yet");
    y = section(rt, x, y, w, "MANAGED BY", line, !(c->managers_known && c->n_managers));
    ocg_draw_control("chprops.managers", line, ocg_draw_rf(x, y - OCG_UIS(30.0f), x + w, y - OCG_UIS(8.0f)));
    if (c->joined) { ocg_rectf b = button(rt, x, y + OCG_UIS(4.0f), "Leave channel", OCG_COL_DANGER, 0); add_hit(b, H_LEAVE, 0, "chprops.leave", "Leave channel"); }
}

static void draw_members(ocg_gfx *rt, const oca_model *m, const oca_channel *c, float x, float y, float w, float bottom) {
    if (m->chanmem_channel != c->channel_id && g_asked != c->channel_id && ocg_ui_client()) {
        oca_client_list_members(ocg_ui_client(), c->channel_id);
        g_asked = c->channel_id;
    }
    /* The search box, and Add people beside it. */
    float aw = ocg_draw_text_width("Add people", ocg_draw_meta()) + OCG_UIS(32.0f);
    g_qbox = ocg_draw_rf(x, y, x + w - aw - OCG_UIS(10.0f), y + OCG_SEARCH_BOX_H);
    ocg_field_search_box_draw(rt, g_qbox, OCG_COL_INPUT);
    ocg_field_draw(rt, &g_q, ocg_field_search_text_box(g_qbox), OCG_COL_TEXT);
    ocg_draw_control("chprops.members.search", "Search members", g_qbox);
    { ocg_rectf b = button(rt, g_qbox.right + OCG_UIS(10.0f), y + (OCG_SEARCH_BOX_H - OCG_UIS(28.0f)) / 2, "Add people", OCG_COL_MUTED, 1);
      add_hit(b, H_ADD, 0, "chprops.members.add", "Add people"); }
    y = g_qbox.bottom + OCG_UIS(10.0f);
    if (m->chanmem_channel != c->channel_id || m->chanmem_loading) {
        ocg_draw_text(rt, "Loading…", ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(24.0f)), OCG_COL_FAINT);
        return;
    }
    const char *q = g_q.buf;
    ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(x, y, x + w, bottom)));
    int shown = 0;
    for (size_t i = 0; i < m->n_chanmem && y < bottom; i++) {
        const oca_chan_member *cm = &m->chanmem[i];
        const char *nm = oca_model_user_name((oca_model *)m, cm->user_id);
        if (q[0] && !(nm && SDL_strcasestr(nm, q))) continue;
        int mgr = 0;
        for (uint16_t k = 0; k < c->n_managers; k++) if (c->managers[k] == cm->user_id) mgr = 1;
        char label[200];
        snprintf(label, sizeof label, "%s%s%s", nm && nm[0] ? nm : "someone",
                 cm->role == OCW_ROLE_OWNER ? ", owner" : cm->role == OCW_ROLE_ADMIN ? ", admin" : "",
                 mgr ? ", manager" : "");
        ocg_rectf row = ocg_draw_rf(x, y, x + w, y + OCG_ROW_H);
        ocg_draw_text(rt, label, ocg_draw_ui(), ocg_draw_rf(x + OCG_UIS(4.0f), y, x + w - OCG_UIS(90.0f), y + OCG_ROW_H), OCG_COL_TEXT);
        char aid[64];
        snprintf(aid, sizeof aid, "chprops.members.%llu", (unsigned long long)cm->user_id);
        ocg_draw_control(aid, label, row);
        if (cm->user_id != m->user_id) {
            ocg_rectf rm = ocg_draw_rf(x + w - OCG_UIS(80.0f), y + 4, x + w, y + OCG_ROW_H - 4);
            ocg_draw_mem_button(rt, rm, "Remove", 1, 0);
            char rid[72], rn[220];
            snprintf(rid, sizeof rid, "chprops.members.%llu.remove", (unsigned long long)cm->user_id);
            snprintf(rn, sizeof rn, "Remove %s from the channel", nm && nm[0] ? nm : "someone");
            add_hit(rm, H_REMOVE, cm->user_id, rid, rn);
        }
        y += OCG_ROW_H;
        shown++;
    }
    if (!shown)
        ocg_draw_text(rt, q[0] ? "No one in it matches." : "No members.", ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(24.0f)), OCG_COL_FAINT);
    ocg_gfx_clip_pop(rt);
}

static void draw_integrations(ocg_gfx *rt, const oca_model *m, const oca_channel *c, float x, float y, float w) {
    char line[300];
    snprintf(line, sizeof line, "Webhooks let other services post into #%s.", c->name ? c->name : "");
    y = section(rt, x, y, w, "WEBHOOKS", line, 0);
    if (ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) {
        ocg_rectf b = button(rt, x, y, "Manage webhooks", OCG_COL_MUTED, 0);
        add_hit(b, H_HOOKS, 0, "chprops.webhooks", "Manage webhooks");
    } else {
        ocg_draw_text(rt, "Admins and owners manage this channel's webhooks.", ocg_draw_meta(),
                      ocg_draw_rf(x, y, x + w, y + OCG_UIS(22.0f)), OCG_COL_FAINT);
    }
    y += OCG_UIS(48.0f);
    /* Its email address (REQ-177): a manager's to see, for whoever has it can post. */
    if (!may_manage(m, c) || c->archived) return;
    const struct oca_mail_address *a = &m->mail_channel;
    if (g_mail_asked != c->channel_id) { g_mail_asked = c->channel_id; oca_client_mail_address(ocg_ui_client(), OCW_MAIL_SHOW, c->channel_id, 0, NULL); }
    if (!a->known || a->channel_id != c->channel_id) return;
    if (!a->sources) { section(rt, x, y, w, "EMAIL", "This workspace doesn't receive email.", 1); return; }
    if (!a->on) {
        y = section(rt, x, y, w, "EMAIL", "An address for this channel: email sent to it is posted here, with its attachments.", 0);
        add_hit(button(rt, x, y, "Turn on", OCG_COL_NOTICE, 0), H_MAIL, OCW_MAIL_ON, "chprops.email.on", "Turn on this channel's email address");
        return;
    }
    y = section(rt, x, y, w, "EMAIL", a->address, 0);
    ocg_draw_control("chprops.email.address", a->address, ocg_draw_rf(x, y - OCG_UIS(30.0f), x + w, y - OCG_UIS(8.0f)));
    ocg_rectf b = button(rt, x, y, "Copy", OCG_COL_TEXT, 0);
    add_hit(b, H_MAIL_COPY, 0, "chprops.email.copy", "Copy the address");
    b = button(rt, b.right + OCG_UIS(6.0f), y, "Make a new address", OCG_COL_MUTED, 0);
    add_hit(b, H_MAIL, OCW_MAIL_RENEW, "chprops.email.renew", "Make a new address; this one is good for a day more");
    b = button(rt, b.right + OCG_UIS(6.0f), y, "Turn off", OCG_COL_DANGER, 0);
    add_hit(b, H_MAIL, OCW_MAIL_OFF, "chprops.email.off", "Turn off the address");
    y += OCG_UIS(38.0f);
    ocg_draw_text(rt, "Who may write", ocg_draw_meta(), ocg_draw_rf(x, y + OCG_UIS(6.0f), x + w, y + OCG_UIS(26.0f)), OCG_COL_MUTED);
    float bx = x + ocg_draw_text_width("Who may write", ocg_draw_meta()) + OCG_UIS(10.0f);
    static const char *const FL[3] = { "Anyone", "Members", "A list" }, *const FI[3] = { "chprops.email.from.anyone", "chprops.email.from.members", "chprops.email.from.list" };
    for (int k = 0; k < 3; k++) {
        char nm[64];
        snprintf(nm, sizeof nm, "%s%s", FL[k], a->policy == k ? ", chosen" : "");
        b = button(rt, bx, y, FL[k], OCG_COL_TEXT, a->policy == k);
        add_hit(b, H_MAIL_FROM, (uint64_t)k, FI[k], nm);
        bx = b.right + OCG_UIS(6.0f);
    }
    if (a->policy == OCW_MAIL_LIST && a->allow)
        ocg_draw_text(rt, a->allow, ocg_draw_meta(), ocg_draw_rf(x, y + OCG_UIS(34.0f), x + w, y + OCG_UIS(54.0f)), OCG_COL_FAINT);
}

static void draw_settings(ocg_gfx *rt, const oca_model *m, const oca_channel *c, float x, float y, float w) {
    /* Visibility: an admin's or an owner's to change. */
    y = section(rt, x, y, w, "VISIBILITY", c->is_public ? "Public: anyone in the workspace can find and read it."
                                                        : "Private: only its members can read it.", 0);
    if (c->joined && ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) {
        const char *l = c->is_public ? "Make private" : "Make public";
        ocg_rectf b = button(rt, x, y, l, c->is_public ? OCG_COL_MUTED : OCG_COL_NOTICE, 0);
        add_hit(b, H_VISIBILITY, 0, "chprops.visibility", l);
        y = b.bottom + OCG_UIS(16.0f);
    }
    /* Archive: a manager's, an admin's or an owner's. */
    y = section(rt, x, y, w, "ARCHIVE", c->archived ? "Archived: read-only, and hidden from people not in it."
                                                    : "Archiving makes it read-only and hides it from people who are not in it. "
                                                      "History stays searchable, and it can be undone.", !c->archived);
    if (may_manage(m, c)) {
        const char *l = c->archived ? "Unarchive" : "Archive channel";
        ocg_rectf b = button(rt, x, y, l, c->archived ? OCG_COL_NOTICE : OCG_COL_DANGER, 0);
        add_hit(b, H_ARCHIVE, 0, "chprops.archive", l);
        y = b.bottom + OCG_UIS(16.0f);
    }
    /* Who may post: a manager's, an admin's or an owner's (REQ-398). */
    int kept = c->post_policy == OCW_POST_MANAGERS;
    const char *pl = kept ? "Only its managers and admins can post here." : "Everyone in it can post here.";
    y = section(rt, x, y, w, "POSTING", pl, 0);
    ocg_draw_control("chprops.post_policy.state", pl, ocg_draw_rf(x, y - OCG_UIS(30.0f), x + w, y - OCG_UIS(8.0f)));
    if (may_manage(m, c)) {
        const char *l = kept ? "Let everyone post" : "Let only managers and admins post";
        ocg_rectf b = button(rt, x, y, l, OCG_COL_MUTED, 0);
        add_hit(b, H_POST, 0, "chprops.post_policy", l);
    }
}

void ocg_chprops_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_hits = 0;
    g_qbox = ocg_draw_rf(0, 0, 0, 0);
    const oca_channel *c = chan();
    if (!c || !m) { ocg_draw_text(rt, "This channel is not here any more.", ocg_draw_ui(), body, OCG_COL_FAINT); return; }
    float x = body.left + OCG_UIS(20.0f), w = body.right - body.left - OCG_UIS(40.0f), y = body.top + OCG_UIS(6.0f);
    /* The header: the star, notifications, and Start a call. */
    {
        int starred = oca_sidebar_is_starred(ocg_menu_sb(), c->channel_id);
        const char *sl = starred ? "\xE2\x98\x85 Starred" : "\xE2\x98\x86 Star";
        ocg_rectf sb = button(rt, x, y, sl, starred ? OCG_COL_NOTICE : OCG_COL_MUTED, 0);
        add_hit(sb, H_STAR, 0, "chprops.star", starred ? "Starred, remove from Starred" : "Star");
        x = sb.right + OCG_UIS(14.0f); w -= sb.right + OCG_UIS(14.0f) - (body.left + OCG_UIS(20.0f));
        static const char *const NL[3] = { "All messages", "Mentions", "Nothing" };
        static const char *const NI[3] = { "chprops.notify.all", "chprops.notify.mentions", "chprops.notify.nothing" };
        ocg_draw_text(rt, "Notify me of", ocg_draw_meta(), ocg_draw_rf(x, y + OCG_UIS(6.0f), x + w, y + OCG_UIS(26.0f)), OCG_COL_MUTED);
        float bx = x + ocg_draw_text_width("Notify me of", ocg_draw_meta()) + OCG_UIS(10.0f);
        for (int k = 0; k < 3; k++) {
            ocg_rectf b = button(rt, bx, y, NL[k], OCG_COL_TEXT, c->notify_level == k);
            char nm[64];
            snprintf(nm, sizeof nm, "%s%s", NL[k], c->notify_level == k ? ", chosen" : "");
            add_hit(b, H_NOTIFY, (uint64_t)k, NI[k], nm);
            bx = b.right + OCG_UIS(6.0f);
        }
        if (oca_model_calls_available(m)) {
            float cw = ocg_draw_text_width("Start a call", ocg_draw_meta()) + OCG_UIS(32.0f);
            ocg_rectf b = button(rt, x + w - cw, y, "Start a call", OCG_COL_TEXT, 0);
            add_hit(b, H_CALL, 0, "chprops.call", "Start a call");
        }
        y += OCG_UIS(40.0f);
        x = body.left + OCG_UIS(20.0f); w = body.right - body.left - OCG_UIS(40.0f);
    }
    /* The tabs. */
    {
        float tx = x;
        for (int t = 0; t < OCG_CHP_TABS; t++) {
            float tw = ocg_draw_text_width(TAB_NAME[t], ocg_draw_ui()) + OCG_UIS(24.0f);
            ocg_rectf r = ocg_draw_rf(tx, y, tx + tw, y + OCG_UIS(32.0f));
            if (ocg_draw_in_rect(r, ocg_draw_mouse_x(), ocg_draw_mouse_y()) && t != g_tab) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, TAB_NAME[t], ocg_draw_ui(), ocg_draw_rf(r.left, r.top + OCG_UIS(5.0f), r.right, r.bottom),
                          t == g_tab ? OCG_COL_TEXT : OCG_COL_MUTED);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            if (t == g_tab) ocg_draw_fill(rt, ocg_draw_rf(r.left + OCG_UIS(6.0f), r.bottom - 2, r.right - OCG_UIS(6.0f), r.bottom), OCG_COL_ACCENT);
            char id[40], nm[48];
            snprintf(id, sizeof id, "chprops.tab.%s", TAB_ID[t]);
            snprintf(nm, sizeof nm, "%s%s", TAB_NAME[t], t == g_tab ? ", selected" : "");
            add_hit(r, H_TAB, (uint64_t)t, id, nm);
            tx = r.right + OCG_UIS(4.0f);
        }
        y += OCG_UIS(34.0f);
        ocg_draw_fill(rt, ocg_draw_rf(x, y, x + w, y + 1), OCG_COL_BORDER);
        y += OCG_UIS(16.0f);
    }
    ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(body.left, y - 2, body.right, body.bottom)));
    switch (g_tab) {
    case OCG_CHP_ABOUT:        draw_about(rt, m, c, x, y, w); break;
    case OCG_CHP_MEMBERS:      draw_members(rt, m, c, x, y, w, body.bottom); break;
    case OCG_CHP_INTEGRATIONS: draw_integrations(rt, m, c, x, y, w); break;
    default:                   draw_settings(rt, m, c, x, y, w); break;
    }
    ocg_gfx_clip_pop(rt);
    ocg_field_show(&g_q, g_tab == OCG_CHP_MEMBERS && g_qbox.right > g_qbox.left);
    /* The control Tab has reached, ringed. */
    if (g_kfocus >= g_n_hits) g_kfocus = g_n_hits ? g_n_hits - 1 : -1;
    if (g_kfocus >= 0) ocg_draw_stroke_round(rt, g_hits[g_kfocus].r, OCG_R_CONTROL, OCG_COL_ACCENT, 2.0f);
}

/* The search box takes the keys only once it is clicked: Left and Right keep
 * moving between the tabs. */
static void tab_set(int t) {
    g_tab = (t % OCG_CHP_TABS + OCG_CHP_TABS) % OCG_CHP_TABS;
    if (ocg_field_focus() == &g_q) ocg_field_focus_set(NULL);
    ocg_ui_invalidate();
}

static void act(ocg_window *hwnd, const hit *h) {
    const oca_channel *c = chan();
    if (!c || !ocg_ui_client()) return;
    switch (h->kind) {
    case H_TAB:     tab_set((int)h->arg); break;
    case H_STAR:
        if (oca_sidebar_toggle_star(ocg_menu_sb(), c->channel_id)) ocg_menu_sb_save();
        else ocg_feedback_failed("Starred is full (32).");
        break;
    case H_NOTIFY:  oca_client_set_notify_pref(ocg_ui_client(), c->channel_id, (uint8_t)h->arg); break;
    case H_CALL:    ocg_ui_modal_finish(0); ocg_calls_call_cmd(hwnd, OCG_CC_HDR); break;
    case H_TOPIC:   ocg_about_act(hwnd, c, OCG_ABOUT_ACT_TOPIC); break;
    case H_DESC:    ocg_about_act(hwnd, c, OCG_ABOUT_ACT_DESC); break;
    case H_RENAME:  ocg_about_act(hwnd, c, OCG_ABOUT_ACT_RENAME); break;
    case H_VISIBILITY: ocg_about_act(hwnd, c, OCG_ABOUT_ACT_VISIBILITY); break;
    case H_MAIL: {
        const struct oca_mail_address *a = &ocg_ui_model()->mail_channel;
        oca_client_mail_address(ocg_ui_client(), (uint8_t)h->arg, c->channel_id, a->policy, a->allow);
        if (h->arg == OCW_MAIL_RENEW) ocg_feedback_confirm("A new address. The one before works for a day more.");
        break; }
    case H_MAIL_COPY: ocg_plat_clipboard_set_text(ocg_ui_model()->mail_channel.address); ocg_feedback_confirm("Address copied."); break;
    case H_MAIL_FROM:
        if (h->arg == OCW_MAIL_LIST) {
            /* The list is asked for: the dialog gives way to the question. */
            const struct oca_mail_address *a = &ocg_ui_model()->mail_channel;
            uint64_t cid = c->channel_id;
            char have[OCW_MAIL_ALLOW_MAX + 1];
            snprintf(have, sizeof have, "%s", a->allow ? a->allow : "");
            ocg_ui_modal_finish(0);
            ocg_text_field f[1] = { { OCG_FF_TEXT, "Who may email this channel", "Addresses, or whole domains as @example.com, with commas between.", "" } };
            snprintf(f[0].value, sizeof f[0].value, "%s", have);
            if (ocg_modal_form_dialog(hwnd, "Channel email", f, 1) && f[0].value[0]) oca_client_mail_address(ocg_ui_client(), OCW_MAIL_ON, cid, OCW_MAIL_LIST, f[0].value);
        } else oca_client_mail_address(ocg_ui_client(), OCW_MAIL_ON, c->channel_id, (uint8_t)h->arg, NULL);
        break;
    case H_ARCHIVE: ocg_about_act(hwnd, c, OCG_ABOUT_ACT_ARCHIVE); break;
    case H_POST:    ocg_about_act(hwnd, c, OCG_ABOUT_ACT_POST_POLICY); break;
    case H_HOOKS: { uint64_t cid = c->channel_id; ocg_ui_modal_finish(0);
                    const oca_channel *cc = oca_model_channel((oca_model *)ocg_ui_model(), cid);
                    if (cc) ocg_about_act(hwnd, cc, OCG_ABOUT_ACT_HOOKS); break; }
    case H_ADD:   { uint64_t cid = c->channel_id; ocg_ui_modal_finish(0); ocg_members_open(hwnd, cid, 1); break; }
    case H_REMOVE: {
        const oca_model *m = ocg_ui_model();
        const oca_group_view *vg = oca_model_group(m, oca_model_via_group(m, c->channel_id, h->arg));
        if (vg) {
            char why[200];
            const char *nm = oca_model_user_name((oca_model *)m, h->arg);
            snprintf(why, sizeof why, "%s is in it through @%.40s; remove them from the group, or the group from the channel.",
                     nm && nm[0] ? nm : "They", vg->handle);
            ocg_feedback_failed(why);
        } else {
            oca_client_channel_kick(ocg_ui_client(), c->channel_id, h->arg);
        }
        break; }
    case H_LEAVE:   { uint64_t cid = c->channel_id; ocg_ui_modal_finish(0); oca_client_leave_channel(ocg_ui_client(), cid); break; }
    default: break;
    }
    ocg_ui_invalidate();
}

int ocg_chprops_click(ocg_window *hwnd, float x, float y) {
    if (!ocg_ui_chprops_open()) return 0;
    for (int i = 0; i < g_n_hits; i++)
        if (ocg_draw_in_rect(g_hits[i].r, x, y)) { hit h = g_hits[i]; act(hwnd, &h); return 1; }
    return 0;
}

int ocg_chprops_key(ocg_window *hwnd, int key) {
    if (!ocg_ui_chprops_open()) return 0;
    if (ocg_field_focus() == &g_q) return 0;           /* the search box takes its own keys */
    if (key == OCG_KEY_LEFT)  { tab_set(g_tab - 1); g_kfocus = -1; return 1; }
    if (key == OCG_KEY_RIGHT) { tab_set(g_tab + 1); g_kfocus = -1; return 1; }
    /* Tab and Shift+Tab through its controls; Enter or Space presses the one reached. */
    if (key == OCG_KEY_TAB && g_n_hits) {
        int back = ocg_ui_mod_down(OCG_KEY_SHIFT);
        g_kfocus = g_kfocus < 0 ? (back ? g_n_hits - 1 : 0) : (g_kfocus + (back ? g_n_hits - 1 : 1)) % g_n_hits;
        ocg_ui_invalidate();
        return 1;
    }
    if ((key == OCG_KEY_RETURN || key == OCG_KEY_SPACE) && g_kfocus >= 0 && g_kfocus < g_n_hits) {
        hit h = g_hits[g_kfocus];
        act(hwnd, &h);
        return 1;
    }
    return 0;
}

void ocg_chprops_open(ocg_window *hwnd, uint64_t cid, int tab) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = m ? oca_model_channel((oca_model *)m, cid) : NULL;
    if (!c || c->kind == OCW_CHANNEL_KIND_DM) return;
    if (!g_q_made) { ocg_field_init(&g_q, "Search members", 0, 0); g_q.maxlen = 63; g_q_made = 1; ocg_field_chp_q_set(&g_q); }
    ocg_field_set(&g_q, "");
    g_cid = cid;
    g_tab = tab >= 0 && tab < OCG_CHP_TABS ? tab : OCG_CHP_ABOUT;
    g_asked = 0;
    g_info_asked = 0;
    g_mail_asked = 0;
    g_kfocus = -1;
    snprintf(g_title, sizeof g_title, "%s%s", c->is_public ? "#" : "", c->name ? c->name : "");
    snprintf(g_sub, sizeof g_sub, "Channel ID %llu", (unsigned long long)cid);
    ocg_ui_modal_enter(hwnd, ocg_ui_chprops_open_ref());
    ocg_field_focus_set(NULL);               /* the keys are the dialog's: Left and Right change the tab */
    if (g_tab == OCG_CHP_MEMBERS) tab_set(OCG_CHP_MEMBERS);
}

void ocg_chprops_closed(void) {
    ocg_field_show(&g_q, 0);
    if (ocg_field_focus() == &g_q) ocg_field_focus_set(NULL);
    g_n_hits = 0;
}

uint64_t    ocg_chprops_cid(void) { return g_cid; }
int         ocg_chprops_tab(void) { return g_tab; }
const char *ocg_chprops_title(void) { const oca_channel *c = chan(); if (c) snprintf(g_title, sizeof g_title, "%s%s", c->is_public ? "#" : "", c->name ? c->name : ""); return g_title; }
const char *ocg_chprops_subtitle(void) { return g_sub; }
ocg_field  *ocg_chprops_q(void) { return g_q_made ? &g_q : NULL; }
ocg_rectf   ocg_chprops_qbox(void) { return g_qbox; }
