/* The admin pages: members' invites, groups, custom emoji, profile fields,
 * agents and AI clients, webhooks, alerts, storage, usage, the audit log and
 * blocks. */

#include "ocg/admin.h"
#include "ocg/apps.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/prefs.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"

/* Admin > Groups (REQ-307): the group whose members are open (0 = the list),
 * and the buttons drawn this frame. */
enum { GRP_ACT_MEMBERS = 1, GRP_ACT_RENAME, GRP_ACT_DELETE, GRP_ACT_REMOVE };

typedef struct { ocg_rectf r; uint64_t id; int act; } grpacts;

/* ---- Admin > Webhooks (docs/details/WEBHOOKS.md) ------------------------------
 * The workspace's outgoing webhooks: each with its address, events, channels
 * and whether it is on; New webhook asks for the address, the channels and the
 * events, each event with what it carries. The daemon checks the address
 * answers before saving it, and the signing secret is shown here once, with
 * Copy, until Done. Every button is one entry in whbtns, so a click and the
 * keyboard's invoke press the same thing. */
enum { WHB_NEW = 1, WHB_ON, WHB_OFF, WHB_DELETE, WHB_COPY, WHB_DONE };

typedef struct { const char *name, *desc; } wh_events;

#define WH_N_EVENTS (sizeof g_wh_events / sizeof g_wh_events[0])

/* Admin > Profile fields: the workspace's own fields on everyone's profile
 * (department, location, manager), in order. Add one; rename it, move it up or
 * down, or delete it with every value people gave it. Live: the rows are the
 * model's, which every PROFILE_FIELDS push replaces. */
enum { PFA_RENAME = 1, PFA_UP, PFA_DOWN, PFA_DELETE };

typedef struct { ocg_rectf r; uint64_t id; int act; } pfacts;

/* ---- an audit entry's menu (REQ-251) ----------------------------------------
 *
 * Where the entry leads, and the filters it suggests. Each item is offered only
 * when it can work: the actor is someone this workspace still has, the channel
 * is one the reader can see, a message entry names its message and its channel
 * (entries written before the daemon kept the channel name none), and a filter
 * is not the one already set. */
enum { AUDIT_CMD_MEMBER = 1, AUDIT_CMD_CHANNEL, AUDIT_CMD_MESSAGE,
       AUDIT_CMD_BY_ACTOR, AUDIT_CMD_BY_ACTION };

static int emoji_admin_can_delete(const oca_model *m, const oca_custom_emoji *e);
static int emoji_admin_rows(const oca_model *m, const oca_custom_emoji **out, int max);
static void draw_usage(ocg_gfx *rt, const oca_model *m, ocg_rectf body);
static void draw_blocks_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body);

static ocg_rectf g_adm_tabs[OCG_ADM_COUNT];

static char     g_agt_tok[96];             /* the token just minted, shown until Done */

static char     g_agt_tok_scopes[1024];

static uint64_t g_agt_tok_agent;

static ocg_whbtns g_whbtns[96];

static int      g_n_whbtns;

static char     g_wh_secret[64];          /* a new webhook's secret, shown until Done */

static uint64_t g_wh_secret_id;

static char     g_wh_note[160];           /* why New webhook sent nothing */

static pfacts g_pfacts[OCW_MAX_PROFILE_FIELDS * 4];

static int g_n_pfacts;

static ocg_rectf g_pf_new_btn;

static ocg_sess_rows g_sess_rows[32];   /* each other device's "Sign out" */

static int      g_n_sess_rows;

static uint64_t g_agt_sel;   /* Admin > Agents: the agent whose tokens are open; 0: the list of agents */

static uint64_t g_confirm_cid;      /* OCG_CONF_CHANNEL_GROUP_REMOVE: the channel */

static ocg_invrows g_invrows[64];   /* Revoke buttons */

static ocg_alertrows g_alertrows[OCW_MAX_ALERTS + 1];

static int g_n_alertrows;

static int g_n_invrows;

static ocg_emojirows g_emojirows[128];

static ocg_emojiren g_emojiren[128];   /* each Rename (REQ-072) */

static int g_n_emojiren;

static int g_n_emojirows;

static ocg_rectf g_emoji_list;

static char g_confirm_emoji[OCW_EMOJI_NAME_MAX + 1];   /* OCG_CONF_EMOJI_DELETE: the emoji, by name */

static ocg_rectf    g_grp_new_btn;

static ocg_rectf    g_grp_back_btn;

static grpacts g_grpacts[128];

static int g_n_grpacts;

static ocg_webacts g_webacts[48];

static int g_n_webacts;

static ocg_webrows g_webrows[64];

static int g_n_webrows;

static ocg_rectf g_audit_filters[5];

static int g_n_audit_filters;

static ocg_audit_rowhits g_audit_rowhits[64];

static int   g_audit_focus = -1;

static int   g_audit_reveal;

static oca_audit_view g_audit_menu;

static int   g_n_audit_rowhits;

static ocg_rectf g_audit_clear_actor;

static ocg_rectf g_audit_clear_action;

static char  g_audit_actor_name[OCG_ADMIN_AUDIT_ACTOR_NAME_CAP];

static ocg_rectf g_storage_refresh;

/* Usage (REQ-043): the console's Usage tab. Daily and weekly active members and
 * messages per day as bar charts, then the busiest channels; a private channel
 * the reader is not in comes with no name. The period is picked from three
 * chips, and each pick asks the daemon again. */
static const unsigned g_usage_periods[3] = { 7, 30, 90 };

static unsigned g_usage_days = 30;

static ocg_rectf g_usage_chips[3];

static const wh_events g_wh_events[] = {
    { "message",               "Messages posted, edited and deleted" },
    { "reaction_added",        "A reaction added" },
    { "reaction_removed",      "A reaction taken away" },
    { "member_joined_channel", "Someone joined a channel" },
    { "member_left_channel",   "Someone left a channel" },
    { "channel_rename",        "A channel renamed" },
    { "channel_archive",       "A channel archived" },
    { "channel_unarchive",     "A channel unarchived" },
    { "user_change",           "A person's profile changed, in any channel" },
    { "channel_created",       "A public channel made, in any channel" },
    { "team_join",             "Someone joined the workspace, in any channel" },
    { "pin_added",             "A message pinned" },
    { "pin_removed",           "A message unpinned" },
    { "emoji_changed",         "A custom emoji added, renamed or removed, in any channel" },
    { "file_shared",           "A file shared" },
    { "subteam_created",       "A user group made, in any channel" },
    { "subteam_updated",       "A user group changed, turned off or on again, in any channel" },
    { "subteam_members_changed", "People added to or taken from a user group, in any channel" },
};

int ocg_admin_emoji_admin_key(ocg_window *hwnd, int vk) {
    const oca_model *m = ocg_ui_model();
    if (!m || ocg_ui_view() != OCG_VIEW_ADMIN || ocg_emoji_adm_tab() != OCG_ADM_EMOJI || ocg_ui_window_is_covered()) return 0;
    if (vk == OCG_KEY_TAB) { ocg_field_focus_set(ocg_field_efind()); return 1; }
    if (vk == OCG_KEY_ESCAPE) {
        if (ocg_emoji_focus() < 0) return 0;
        ocg_emoji_focus_set(-1);
        return 1;
    }
    const oca_custom_emoji *rows[128];
    int n = emoji_admin_rows(m, rows, 128);
    if (n <= 0) return 0;
    float rowh = OCG_UIS(44), visible = g_emoji_list.bottom - g_emoji_list.top;
    int page = rowh > 0 ? (int)(visible / rowh) : 1;
    if (page < 1) page = 1;
    int at = ocg_emoji_focus();
    switch (vk) {
    case OCG_KEY_DOWN:  at = at < 0 ? 0 : at + 1; break;
    case OCG_KEY_UP:    at = at < 0 ? 0 : at - 1; break;
    case OCG_KEY_NEXT:  at = at < 0 ? 0 : at + page; break;
    case OCG_KEY_PRIOR: at = at < 0 ? 0 : at - page; break;
    case OCG_KEY_HOME:  at = 0; break;
    case OCG_KEY_END:   at = n - 1; break;
    case OCG_KEY_DELETE:
        if (at >= 0 && at < n && emoji_admin_can_delete(m, rows[at]))
            ocg_admin_emoji_delete_ask(hwnd, rows[at]->name);
        return 1;
    default: return 0;
    }
    if (at < 0) at = 0;
    if (at >= n) at = n - 1;
    ocg_emoji_focus_set(at);
    ocg_emoji_reveal_set(1);
    return 1;
}

void ocg_admin_groups_roster_tick(const oca_model *m) {
    static uint64_t last_ch, last_sig;
    const oca_channel *c = ocg_ui_sel() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    uint64_t sig = 1469598103934665603ull;
    if (c) sig = (sig ^ c->info_seq) * 1099511628211ull;
    for (uint16_t i = 0; c && i < c->n_groups; i++) {
        const oca_group_view *g = oca_model_group(m, c->groups[i]);
        sig = (sig ^ c->groups[i]) * 1099511628211ull;
        sig = (sig ^ (g ? g->n_members : 0)) * 1099511628211ull;
    }
    if (ocg_ui_sel() == last_ch && sig != last_sig && m->chanmem_channel == ocg_ui_sel() && ocg_ui_client())
        oca_client_list_members(ocg_ui_client(), ocg_ui_sel());
    last_ch = ocg_ui_sel();
    last_sig = sig;
}

static void agents_back(void) { g_agt_sel = 0; }

void ocg_admin_agents_take_token(void) {
    oca_model *m = (oca_model *)ocg_ui_model();
    if (m && m->agent_token[0])
        oca_model_take_agent_token(m, g_agt_tok, sizeof g_agt_tok, &g_agt_tok_agent, NULL,
                                  g_agt_tok_scopes, sizeof g_agt_tok_scopes);
}

/* Ask for a token's name and scopes (and, for a new agent, its name); 1 when
 * answered, with `scopes` the chosen names separated by single spaces. */
static int agents_ask(ocg_window *hwnd, int with_agent, char *agent_name, size_t an_cap,
                      char *token_name, size_t tn_cap, char *scopes, size_t sc_cap) {
    ocg_text_field f[2 + OCW_SCOPES_MAX];
    int n = 0;
    memset(f, 0, sizeof f);
    if (with_agent) {
        f[n].kind = OCG_FF_TEXT; f[n].label = "Agent's name";
        f[n].hint = "How its posts and mentions read.";
        n++;
    }
    f[n].kind = OCG_FF_TEXT; f[n].label = "Token's name";
    f[n].hint = "Say where it is used, such as CI or a laptop.";
    snprintf(f[n].value, sizeof f[n].value, "%s", with_agent ? "first" : "");
    n++;
    int first_scope = n;
    for (size_t i = 0; i < ocw_scope_count() && n < (int)(sizeof f / sizeof f[0]); i++) {
        const ocw_scope *sc = ocw_scope_at(i);
        f[n].kind = OCG_FF_CHECK; f[n].label = sc->name; f[n].hint = sc->desc;
        snprintf(f[n].value, sizeof f[n].value, "0");
        n++;
    }
    if (!ocg_modal_form_dialog(hwnd, with_agent ? "New agent" : "New token", f, n)) return 0;
    if (with_agent) snprintf(agent_name, an_cap, "%s", f[0].value);
    snprintf(token_name, tn_cap, "%s", f[first_scope - 1].value);
    size_t at = 0;
    scopes[0] = '\0';
    for (int i = first_scope; i < n; i++)
        if (!strcmp(f[i].value, "1")) {
            int k = snprintf(scopes + at, sc_cap - at, "%s%s", at ? " " : "", f[i].label);
            if (k < 0 || (size_t)k >= sc_cap - at) break;
            at += (size_t)k;
        }
    return 1;
}

/* Admin > AI clients, an owner's or admin's: everyone's, each with Revoke. */
static void draw_connections(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    ocg_draw_n_agtbtns_set(0);
    float x = body.left + 20, right = body.right - 20, y = body.top + 14;
    char aid[OCG_ACC_AID_MAX], nm[160], line[400];
    if (!oca_model_connections_on(m)) {
        ocg_draw_overlay_empty(rt, body, "This workspace does not let people connect their own AI clients.");
        return;
    }
    ocg_draw_text(rt, "Everyone's AI clients", ocg_draw_title(), ocg_draw_rf(x, y, right, y + 26), OCG_COL_TEXT);
    y += 34;
    if (!m->n_all_conns) { ocg_draw_text(rt, "None connected.", ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 22), OCG_COL_MUTED); return; }
    for (size_t i = 0; i < m->n_all_conns && y < body.bottom - 40; i++) {
        const oca_conn_view *v = &m->all_conns[i];
        ocg_draw_text(rt, v->client_name, ocg_draw_ui_b(), ocg_draw_rf(x, y, right - 90, y + 20), OCG_COL_TEXT);
        ocg_prefs_conn_line(v, 1, line, sizeof line);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right - 90, y + 40), OCG_COL_MUTED);
        snprintf(aid, sizeof aid, "admin.conn.%llu.revoke", (unsigned long long)v->id);
        snprintf(nm, sizeof nm, "Revoke %s for %s", v->client_name, v->user_name);
        ocg_draw_agtbtn(rt, ocg_draw_rf(right - 80, y + 6, right, y + 32), "Revoke", 1, OCG_AGB_CN_REVOKE_ALL, v->id, aid, nm);
        y += 48;
    }
}

void ocg_admin_agents_press(ocg_window *hwnd, int kind, uint64_t id) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    char an[128] = "", tn[64] = "", sc[1024] = "", body[256];
    switch (kind) {
    case OCG_AGB_NEW:
        if (agents_ask(hwnd, 1, an, sizeof an, tn, sizeof tn, sc, sizeof sc) && an[0])
            oca_client_create_agent(ocg_ui_client(), an, tn[0] ? tn : "first", sc);
        break;
    case OCG_AGB_TOKENS:
        g_agt_sel = id;
        oca_client_list_agent_tokens(ocg_ui_client(), id);
        break;
    case OCG_AGB_REMOVE: {
        const char *nm = oca_model_user_name((oca_model *)m, id);
        snprintf(body, sizeof body, "Its tokens stop working at once and it leaves every channel it is in. "
                 "What it posted stays, under its name.");
        char title[160];
        snprintf(title, sizeof title, "Remove %s?", nm && nm[0] ? nm : "this agent");
        ocg_modal_confirm_open(hwnd, OCG_CONF_AGENT_REMOVE, id, title, body, "Remove");
        break;
    }
    case OCG_AGB_BACK: agents_back(); break;
    case OCG_AGB_MINT:
        if (g_agt_sel && agents_ask(hwnd, 0, NULL, 0, tn, sizeof tn, sc, sizeof sc) && tn[0])
            oca_client_mint_agent_token(ocg_ui_client(), g_agt_sel, tn, sc);
        break;
    case OCG_AGB_REVOKE:
        ocg_modal_confirm_open(hwnd, OCG_CONF_AGENT_REVOKE, id, "Revoke this token?",
                     "Anything using it is refused from its next request.", "Revoke");
        break;
    case OCG_AGB_COPY: ocg_plat_clipboard_set_text(g_agt_tok); break;
    case OCG_AGB_DONE:
        for (volatile char *z = g_agt_tok; z < g_agt_tok + sizeof g_agt_tok; z++) *z = 0;
        g_agt_tok_scopes[0] = '\0';
        if (g_agt_sel) oca_client_list_agent_tokens(ocg_ui_client(), g_agt_sel);
        break;
    default: ocg_prefs_conns_press(hwnd, kind, id); break;
    }
    ocg_ui_invalidate();
}

static void draw_agents_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    ocg_draw_n_agtbtns_set(0);
    float x = body.left + 20, right = body.right - 20, y = body.top + 14;
    char aid[OCG_ACC_AID_MAX], nm[96], line[640];
    if (g_agt_tok[0]) {
        /* The token, once: copied now or never seen again. */
        const char *an = oca_model_user_name((oca_model *)m, g_agt_tok_agent);
        snprintf(line, sizeof line, "A new token for %s", an && an[0] ? an : "the agent");
        ocg_draw_text(rt, line, ocg_draw_title(), ocg_draw_rf(x, y, right, y + 24), OCG_COL_TEXT);
        y += 28;
        ocg_draw_text(rt, "Copy it now: it is not shown again.", ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED);
        y += 26;
        ocg_rectf tb = ocg_draw_rf(x, y, right, y + 34);
        ocg_draw_fill_round(rt, tb, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, tb, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_text(rt, g_agt_tok, ocg_draw_ui(), ocg_draw_rf(tb.left + 10, tb.top + 8, tb.right - 10, tb.bottom), OCG_COL_TEXT);
        y += 44;
        ocg_draw_text(rt, "What it may do", ocg_draw_ui_b(), ocg_draw_rf(x, y, right, y + 22), OCG_COL_TEXT);
        y += 26;
        const char *p = g_agt_tok_scopes;
        if (!*p) { ocg_draw_text(rt, "Nothing yet: no access was chosen.", ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED); y += 22; }
        while (*p) {
            const char *e = strchr(p, ' ');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            const ocw_scope *sc = ocw_scope_find(p, len);
            snprintf(line, sizeof line, "%.*s", (int)len, p);
            ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_TEXT);
            if (sc) ocg_draw_text(rt, sc->desc, ocg_draw_meta(), ocg_draw_rf(x + 170, y + 2, right, y + 20), OCG_COL_MUTED);
            y += 22;
            p = e ? e + 1 : p + len;
        }
        y += 10;
        ocg_draw_agtbtn(rt, ocg_draw_rf(x, y, x + 90, y + 28), "Copy", 0, OCG_AGB_COPY, 0, "admin.agents.token.copy", "Copy the token");
        ocg_draw_agtbtn(rt, ocg_draw_rf(x + 100, y, x + 190, y + 28), "Done", 0, OCG_AGB_DONE, 0, "admin.agents.token.done", "Done");
        return;
    }
    if (g_agt_sel) {
        const char *an = oca_model_user_name((oca_model *)m, g_agt_sel);
        ocg_draw_agtbtn(rt, ocg_draw_rf(x, y, x + 70, y + 26), "Back", 0, OCG_AGB_BACK, 0, "admin.agents.back", "Back to agents");
        snprintf(line, sizeof line, "%s's tokens", an && an[0] ? an : "Agent");
        ocg_draw_text(rt, line, ocg_draw_title(), ocg_draw_rf(x + 84, y, right - 110, y + 26), OCG_COL_TEXT);
        ocg_draw_agtbtn(rt, ocg_draw_rf(right - 100, y, right, y + 26), "New token", 0, OCG_AGB_MINT, g_agt_sel, "admin.agents.mint",
               "New token");
        y += 40;
        if (m->atokens_agent != g_agt_sel) { ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom), "Loading tokens."); return; }
        if (!m->n_atokens) { ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom), "This agent has no tokens."); return; }
        for (uint8_t i = 0; i < m->n_atokens && y < body.bottom - 40; i++) {
            const oca_agent_token_row *t = &m->atokens[i];
            char when[24] = "", used[64] = "never used";
            ocg_ui_rel_time(t->created_at, when, sizeof when);
            if (t->last_used_at) {
                char lu[24]; ocg_ui_rel_time(t->last_used_at, lu, sizeof lu);
                snprintf(used, sizeof used, "last used %s%s%s", lu, t->last_from[0] ? " from " : "", t->last_from);
            }
            ocg_draw_text(rt, t->name, ocg_draw_ui_b(), ocg_draw_rf(x, y, right - 90, y + 20), OCG_COL_TEXT);
            snprintf(line, sizeof line, "%s  \xC2\xB7  made %s  \xC2\xB7  %s", t->scopes[0] ? t->scopes : "no access", when, used);
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right - 90, y + 40), OCG_COL_MUTED);
            snprintf(aid, sizeof aid, "admin.token.%llu.revoke", (unsigned long long)t->id);
            snprintf(nm, sizeof nm, "Revoke %s", t->name);
            ocg_draw_agtbtn(rt, ocg_draw_rf(right - 80, y + 6, right, y + 32), "Revoke", 1, OCG_AGB_REVOKE, t->id, aid, nm);
            y += 48;
        }
        return;
    }
    ocg_draw_agtbtn(rt, ocg_draw_rf(x, y, x + 110, y + 28), "New agent", 0, OCG_AGB_NEW, 0, "admin.agents.new", "New agent");
    y += 42;
    int any = 0;
    for (size_t i = 0; i < m->n_users && y < body.bottom - 34; i++) {
        const oca_member *u = &m->users[i];
        if (!u->agent || u->disabled) continue;
        any = 1;
        ocg_draw_text(rt, u->name, ocg_draw_ui(), ocg_draw_rf(x, y, right - 200, y + 30), OCG_COL_TEXT);
        ocg_draw_agent_tag(rt, x + ocg_draw_text_width(u->name, ocg_draw_ui()) + 8, ocg_draw_rf(x, y, right - 200, y + 30));
        snprintf(aid, sizeof aid, "admin.agent.%llu.tokens", (unsigned long long)u->user_id);
        snprintf(nm, sizeof nm, "%s's tokens", u->name);
        ocg_draw_agtbtn(rt, ocg_draw_rf(right - 190, y + 2, right - 100, y + 28), "Tokens", 0, OCG_AGB_TOKENS, u->user_id, aid, nm);
        snprintf(aid, sizeof aid, "admin.agent.%llu.remove", (unsigned long long)u->user_id);
        snprintf(nm, sizeof nm, "Remove %s", u->name);
        ocg_draw_agtbtn(rt, ocg_draw_rf(right - 90, y + 2, right, y + 28), "Remove", 1, OCG_AGB_REMOVE, u->user_id, aid, nm);
        y += 36;
    }
    if (!any)
        ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom),
                      "No agents yet. An agent acts through a token, in the channels it is added to.");
}

void ocg_admin_webhooks_take_secret(void) {
    oca_model *m = (oca_model *)ocg_ui_model();
    if (m && m->outwh_secret[0]) oca_model_take_outwh_secret(m, g_wh_secret, sizeof g_wh_secret, &g_wh_secret_id);
}

static void whbtn(ocg_gfx *rt, ocg_rectf r, const char *label, int danger, int kind, uint64_t id,
                  const char *aid, const char *name) {
    ocg_draw_mem_button(rt, r, label, danger, 0);
    if (g_n_whbtns >= (int)(sizeof g_whbtns / sizeof g_whbtns[0])) return;
    g_whbtns[g_n_whbtns].r = r;
    g_whbtns[g_n_whbtns].kind = kind;
    g_whbtns[g_n_whbtns].id = id;
    snprintf(g_whbtns[g_n_whbtns].aid, sizeof g_whbtns[0].aid, "%s", aid);
    snprintf(g_whbtns[g_n_whbtns].name, sizeof g_whbtns[0].name, "%s", name);
    g_n_whbtns++;
}

/* A named channel's id by its name (a leading '#' allowed), or 0. */
static uint64_t webhooks_channel(const oca_model *m, const char *name, size_t len) {
    if (len && name[0] == '#') { name++; len--; }
    for (size_t i = 0; m && len && i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind == OCW_CHANNEL_KIND && c->name && strlen(c->name) == len && !strncmp(c->name, name, len))
            return c->channel_id;
    }
    return 0;
}

/* A channel's name for a list, or its id when this client does not know it. */
static void webhooks_channel_name(const oca_model *m, uint64_t id, char *out, size_t cap) {
    for (size_t i = 0; m && i < m->n_channels; i++)
        if (m->channels[i].channel_id == id && m->channels[i].name) { snprintf(out, cap, "#%s", m->channels[i].name); return; }
    snprintf(out, cap, "channel %llu", (unsigned long long)id);
}

static void webhooks_new(ocg_window *hwnd) {
    const oca_model *m = ocg_ui_model();
    ocg_text_field f[2 + WH_N_EVENTS];
    int n = 0;
    memset(f, 0, sizeof f);
    f[n].kind = OCG_FF_TEXT; f[n].label = "Address";
    f[n].hint = "Where the events are sent: an https:// address, which must answer the check.";
    snprintf(f[n].value, sizeof f[n].value, "https://");
    n++;
    f[n].kind = OCG_FF_TEXT; f[n].label = "Channels";
    f[n].hint = "Channel names, separated by spaces, such as #general #ops. With none, only profile changes are sent.";
    n++;
    for (size_t i = 0; i < WH_N_EVENTS; i++) {
        f[n].kind = OCG_FF_CHECK; f[n].label = g_wh_events[i].name; f[n].hint = g_wh_events[i].desc;
        snprintf(f[n].value, sizeof f[n].value, "0");
        n++;
    }
    if (!ocg_modal_form_dialog(hwnd, "New webhook", f, n)) return;
    g_wh_note[0] = '\0';
    uint64_t chans[OCW_OUTWH_MAX_CHANNELS];
    size_t nc = 0;
    for (const char *p = f[1].value; *p; ) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        size_t len = strcspn(p, " ,");
        uint64_t id = webhooks_channel(m, p, len);
        if (!id) {
            snprintf(g_wh_note, sizeof g_wh_note, "No channel is called %.*s: nothing was made.", (int)len, p);
            return;
        }
        if (nc < OCW_OUTWH_MAX_CHANNELS) chans[nc++] = id;
        p += len;
    }
    char events[512] = "";
    size_t at = 0;
    for (int i = 2; i < n; i++)
        if (!strcmp(f[i].value, "1")) {
            int k = snprintf(events + at, sizeof events - at, "%s%s", at ? " " : "", f[i].label);
            if (k < 0 || (size_t)k >= sizeof events - at) break;
            at += (size_t)k;
        }
    if (!events[0]) { snprintf(g_wh_note, sizeof g_wh_note, "Choose at least one event: nothing was made."); return; }
    oca_client_create_outgoing_webhook(ocg_ui_client(), f[0].value, events, chans, nc);
}

void ocg_admin_webhooks_press(ocg_window *hwnd, int kind, uint64_t id) {
    if (!ocg_ui_model() || !ocg_ui_client()) return;
    switch (kind) {
    case WHB_NEW: webhooks_new(hwnd); break;
    case WHB_ON:  oca_client_set_outgoing_webhook(ocg_ui_client(), id, 1); break;
    case WHB_OFF: oca_client_set_outgoing_webhook(ocg_ui_client(), id, 0); break;
    case WHB_DELETE:
        ocg_modal_confirm_open(hwnd, OCG_CONF_OUTWH_DELETE, id, "Delete this webhook?",
                     "Its address is sent nothing more, and the events still waiting for it are dropped.", "Delete");
        break;
    case WHB_COPY: ocg_plat_clipboard_set_text(g_wh_secret); break;
    case WHB_DONE:
        for (volatile char *z = g_wh_secret; z < g_wh_secret + sizeof g_wh_secret; z++) *z = 0;
        g_wh_secret_id = 0;
        oca_client_list_outgoing_webhooks(ocg_ui_client());
        break;
    }
    ocg_ui_invalidate();
}

static void draw_webhooks_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_whbtns = 0;
    float x = body.left + 20, right = body.right - 20, y = body.top + 14;
    char aid[OCG_ACC_AID_MAX], nm[96], line[1024];
    if (g_wh_secret[0]) {
        /* The secret, once: copied now or never seen again. */
        ocg_draw_text(rt, "The new webhook's signing secret", ocg_draw_title(), ocg_draw_rf(x, y, right, y + 24), OCG_COL_TEXT);
        y += 28;
        ocg_draw_text(rt, "Copy it now: it is not shown again. The receiver checks each request's signature with it.",
                  ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED);
        y += 26;
        ocg_rectf tb = ocg_draw_rf(x, y, right, y + 34);
        ocg_draw_fill_round(rt, tb, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, tb, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_text(rt, g_wh_secret, ocg_draw_ui(), ocg_draw_rf(tb.left + 10, tb.top + 8, tb.right - 10, tb.bottom), OCG_COL_TEXT);
        y += 48;
        whbtn(rt, ocg_draw_rf(x, y, x + 90, y + 28), "Copy", 0, WHB_COPY, 0, "admin.webhooks.secret.copy", "Copy the signing secret");
        whbtn(rt, ocg_draw_rf(x + 100, y, x + 190, y + 28), "Done", 0, WHB_DONE, 0, "admin.webhooks.secret.done", "Done");
        return;
    }
    whbtn(rt, ocg_draw_rf(x, y, x + 130, y + 28), "New webhook", 0, WHB_NEW, 0, "admin.webhooks.new", "New webhook");
    if (g_wh_note[0]) ocg_draw_text(rt, g_wh_note, ocg_draw_meta(), ocg_draw_rf(x + 144, y + 4, right, y + 26), OCG_COL_MUTED);
    y += 42;
    if (!m->outwhs_have) { ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom), "Loading webhooks."); return; }
    if (!m->n_outwhs) {
        ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom),
                      "No webhooks yet. A webhook sends this workspace's events to an address you choose.");
        return;
    }
    /* Every one can be scrolled to: a webhook out of reach could not be turned
     * off or deleted. */
    ocg_rectf list = ocg_draw_rf(body.left, y - 6, body.right, body.bottom);
    float all = 0;
    for (uint8_t i = 0; i < m->n_outwhs; i++) all += m->outwhs[i].enabled ? 50 : 70;
    ocg_draw_ovl_use(OCG_OVL_OUTWH);
    y = ocg_draw_ovl_begin(rt, list, all + 12);
    for (uint8_t i = 0; i < m->n_outwhs && y < list.bottom; i++) {
        const oca_outwh_view *o = &m->outwhs[i];
        float rowh = o->enabled ? 50 : 70;
        if (y + rowh < list.top) { y += rowh; continue; }
        char when[24] = "", chans[512] = "";
        ocg_ui_rel_time(o->created_at, when, sizeof when);
        size_t at = 0;
        for (uint16_t k = 0; k < o->n_channels && at < sizeof chans - 1; k++) {
            char cn[80];
            webhooks_channel_name(m, o->channels[k], cn, sizeof cn);
            int w = snprintf(chans + at, sizeof chans - at, "%s%s", at ? " " : "", cn);
            if (w < 0) break;
            at += (size_t)w < sizeof chans - at ? (size_t)w : sizeof chans - at - 1;
        }
        ocg_draw_text(rt, o->url, ocg_draw_ui_b(), ocg_draw_rf(x, y, right - 200, y + 20), o->enabled ? OCG_COL_TEXT : OCG_COL_MUTED);
        snprintf(line, sizeof line, "%s  \xC2\xB7  %s  \xC2\xB7  made %s", o->events,
                 o->n_channels ? chans : "no channels: profile changes only", when);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right - 200, y + 40), OCG_COL_MUTED);
        if (!o->enabled) {
            snprintf(line, sizeof line, "Off%s%s", o->reason[0] ? ": " : "", o->reason);
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 40, right - 200, y + 60), OCG_COL_DANGER);
        }
        if (y + 6 < list.top || y + 32 > list.bottom) { y += rowh; continue; }   /* its buttons are not all there to press */
        snprintf(aid, sizeof aid, "admin.webhook.%llu.%s", (unsigned long long)o->id, o->enabled ? "off" : "on");
        snprintf(nm, sizeof nm, "%s the webhook to %.60s", o->enabled ? "Turn off" : "Turn on", o->url);
        whbtn(rt, ocg_draw_rf(right - 190, y + 6, right - 100, y + 32), o->enabled ? "Turn off" : "Turn on", 0,
              o->enabled ? WHB_OFF : WHB_ON, o->id, aid, nm);
        snprintf(aid, sizeof aid, "admin.webhook.%llu.delete", (unsigned long long)o->id);
        snprintf(nm, sizeof nm, "Delete the webhook to %.60s", o->url);
        whbtn(rt, ocg_draw_rf(right - 90, y + 6, right, y + 32), "Delete", 1, WHB_DELETE, o->id, aid, nm);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, list);
}

void ocg_admin_select(int t) {
    ocg_emoji_adm_tab_set(t);
    ocg_composer_grp_pick_close();
    if ((t == OCG_ADM_EMOJI || t == OCG_ADM_MEMBERS) && ocg_field_efind()) ocg_field_set(ocg_field_efind(), "");
    if (!ocg_ui_client()) return;
    /* Ask on entry: these are point-in-time reports, and a stale one is worse
     * than a moment's wait. */
    if (t == OCG_ADM_STORAGE)      { oca_client_toggle_storage(ocg_ui_client(), 1); oca_client_storage_status(ocg_ui_client()); }
    else if (t == OCG_ADM_INVITES)  oca_client_list_invites(ocg_ui_client());
    else if (t == OCG_ADM_GROUPS)  { ocg_composer_grp_sel_set(0); oca_client_list_groups(ocg_ui_client()); }
    else if (t == OCG_ADM_ALERTS)   oca_client_srvalerts_list(ocg_ui_client());
    else if (t == OCG_ADM_AUDIT)   { g_audit_focus = -1; oca_client_toggle_audit(ocg_ui_client(), 1); oca_client_audit_query(ocg_ui_client(), 0); }
    else if (t == OCG_ADM_USAGE)    oca_client_usage(ocg_ui_client(), g_usage_days);
    else if (t == OCG_ADM_BLOCKS)   oca_client_list_blocks(ocg_ui_client());
    else if (t == OCG_ADM_AGENTS)   agents_back();
    else if (t == OCG_ADM_CONNECTIONS) ocg_prefs_conns_refresh();
    else if (t == OCG_ADM_WEBHOOKS) { g_wh_note[0] = '\0'; oca_client_list_outgoing_webhooks(ocg_ui_client()); }
    else if (t == OCG_ADM_MEMBERS)  oca_client_list_users(ocg_ui_client());   /* last seen, as it is now */
    else if (t == OCG_ADM_APPS)     ocg_apps_enter();
}

/* A custom emoji asked for and not yet answered: said once the workspace's list
 * holds it, or once the daemon refuses it, never before. */
static struct { char name[OCW_EMOJI_NAME_MAX + 1]; uint32_t error_seq; int on; } g_emoji_wait;

void ocg_admin_emoji_add_wait(const char *name) {
    const oca_model *m = ocg_ui_model();
    snprintf(g_emoji_wait.name, sizeof g_emoji_wait.name, "%s", name ? name : "");
    g_emoji_wait.error_seq = m ? m->error_seq : 0;
    g_emoji_wait.on = name && name[0];
}

void ocg_admin_emoji_add_tick(const oca_model *m) {
    if (!m || !g_emoji_wait.on) return;
    if (oca_model_custom_emoji(m, g_emoji_wait.name)) {
        char t[96];
        snprintf(t, sizeof t, "Added :%s:.", g_emoji_wait.name);
        ocg_feedback_confirm(t);
        g_emoji_wait.on = 0;
    } else if (m->error_seq != g_emoji_wait.error_seq) {
        ocg_feedback_failed(m->last_error[0] ? m->last_error : "The emoji could not be added.");
        g_emoji_wait.on = 0;
    } else if (!m->connected) {
        g_emoji_wait.on = 0;
    }
}

void ocg_admin_emoji_manage_open(ocg_window *hwnd) {
    ocg_ui_picker_close(hwnd);
    ocg_ui_close_overlays();
    ocg_ui_view_set(OCG_VIEW_ADMIN); ocg_composer_layout_composer(hwnd);
    ocg_admin_select(OCG_ADM_EMOJI);
    ocg_ui_invalidate();
}

/* Outstanding invites (REQ-026). Soonest expiry first, because the useful
 * question is "what is about to lapse" — the server sorts it that way. */
static void draw_invites(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_invrows = 0;
    if (m->invites_loading) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    if (m->n_invites == 0) {
        ocg_draw_overlay_empty(rt, body, "No invites outstanding. Workspace menu \u2192 Invite people.");
        return;
    }
    /* The token is deliberately absent and worth saying so: only its hash is
     * stored, so an invite cannot be re-shown — it can only be revoked and
     * re-minted. */
    ocg_draw_text(rt, "A token is shown once when minted. If it is lost, revoke and invite again.",
              ocg_draw_meta(), ocg_draw_rf(body.left + 20, body.top + 4, body.right - 16, body.top + 24),
              OCG_COL_FAINT);
    body.top += 28;
    ocg_draw_ovl_use(OCG_OVL_INVITES);
    float rowh = OCG_UIS(44);
    float y = ocg_draw_ovl_begin(rt, body, (float)m->n_invites * rowh + 8);
    for (size_t i = 0; i < m->n_invites; i++) {
        const oca_invite_row *iv = &m->invites[i];
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        const char *role = iv->role >= OCW_ROLE_OWNER ? "owner"
                         : iv->role >= OCW_ROLE_ADMIN ? "admin" : "member";
        char head[160];
        if (iv->uses == 1)      snprintf(head, sizeof head, "Invite as %s", role);
        else if (iv->uses == 0) snprintf(head, sizeof head, "Invite link, no limit, %u used", (unsigned)iv->used);
        else                    snprintf(head, sizeof head, "Invite link, %u of %u used", (unsigned)iv->used, (unsigned)iv->uses);
        ocg_draw_text(rt, head, ocg_draw_ui(), ocg_draw_rf(body.left + 20, y + 2, body.right - 130, y + 22), OCG_COL_TEXT);

        /* Expiry as a countdown, not a timestamp: "in 2 days" answers the question,
         * an epoch does not. */
        char sub[200], when[48] = "";
        /* WALL CLOCK, not oca_model_now_ms(): that one is MONOTONIC (the one clock's
         * monotonic reading) because it exists for the reconnect countdown, while a
         * server timestamp is epoch-ms. Comparing the two showed "expires in 20666d"
         * — 56 years, which is the epoch offset, and it was only caught because the
         * number was absurd rather than subtly wrong. */
        uint64_t now = (uint64_t)ocg_ui_app_time() * 1000u;
        if (iv->expires_at > now) {
            uint64_t left = (iv->expires_at - now) / 1000;
            if (left >= 86400)     snprintf(when, sizeof when, "expires in %llud", (unsigned long long)(left / 86400));
            else if (left >= 3600) snprintf(when, sizeof when, "expires in %lluh", (unsigned long long)(left / 3600));
            else                   snprintf(when, sizeof when, "expires in %llum", (unsigned long long)(left / 60 + 1));
        } else {
            snprintf(when, sizeof when, "expired");
        }
        const char *by = oca_model_user_name((oca_model *)m, iv->created_by);
        snprintf(sub, sizeof sub, "%s%s%s", when,
                 (by && by[0]) ? "  \u00B7  from " : "", (by && by[0]) ? by : "");
        ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(body.left + 20, y + 20, body.right - 130, y + 40), OCG_COL_FAINT);

        ocg_rectf b = ocg_draw_rf(body.right - 116, y + 8, body.right - 20, y + 34);
        int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_DANGER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Revoke", ocg_draw_meta(), b, OCG_COL_DANGER);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        if (g_n_invrows < (int)(sizeof g_invrows / sizeof g_invrows[0])) {
            g_invrows[g_n_invrows].r = b;
            g_invrows[g_n_invrows].id = iv->invite_id;
            g_n_invrows++;
        }
        {   /* published, as the other tabs' buttons are: pressed by id */
            char aid[48];
            snprintf(aid, sizeof aid, "admin.invite.%llu.revoke", (unsigned long long)iv->invite_id);
            ocg_draw_control(aid, "Revoke", b);
        }
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

int ocg_admin_entry_tab(const oca_model *m) {
    return m && m->srvalerts_have && m->srvalerts_unacked ? OCG_ADM_ALERTS : ocg_emoji_adm_tab();
}

/* Admin > Alerts (REQ-263): the daemon's critical failures, newest first -- what
 * failed, whether it still holds, how often and when, in the daemon's words --
 * each unacknowledged one with its Acknowledge, and Acknowledge all above. */
static void draw_alerts_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_alertrows = 0;
    if (!m->n_srvalerts) {
        ocg_draw_overlay_empty(rt, body, "Nothing has failed that needs a person.");
        return;
    }
    char line[160];
    if (m->srvalerts_unacked)
        snprintf(line, sizeof line, "%u not acknowledged  \u00B7  %u still failing", m->srvalerts_unacked,
                 m->srvalerts_current);
    else
        snprintf(line, sizeof line, "All acknowledged  \u00B7  %u still failing", m->srvalerts_current);
    ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(body.left + 20, body.top + 8, body.right - 170, body.top + 28), OCG_COL_FAINT);
    if (m->srvalerts_unacked) {
        ocg_rectf all = ocg_draw_rf(body.right - 156, body.top + 4, body.right - 20, body.top + 30);
        int hot = ocg_draw_in_rect(all, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, all, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, all, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Acknowledge all", ocg_draw_meta(), all, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        g_alertrows[g_n_alertrows].r = all; g_alertrows[g_n_alertrows].id = 0;
        snprintf(g_alertrows[g_n_alertrows].key, sizeof g_alertrows[0].key, "all");
        ocg_draw_control("admin.alerts.ack_all", "Acknowledge all", all);
        g_n_alertrows++;
    }
    body.top += 36;
    ocg_draw_ovl_use(OCG_OVL_ALERTS);
    float rowh = OCG_UIS(76);
    float y = ocg_draw_ovl_begin(rt, body, (float)m->n_srvalerts * rowh + 8);
    uint64_t now = (uint64_t)ocg_ui_app_time() * 1000u;      /* wall clock: the times are epoch-ms */
    for (size_t i = 0; i < m->n_srvalerts; i++) {
        const oca_srvalert_view *a = &m->srvalerts[i];
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        uint32_t col = !a->acked ? OCG_COL_DANGER : a->current ? OCG_COL_AWAY : OCG_COL_FAINT;
        ocg_draw_lucide(rt, OCP_ICON_ALERT, ocg_draw_rf(body.left + 20, y + 6, body.left + 38, y + 24), col);
        char ago[48];
        uint64_t d = now > a->last_ms ? (now - a->last_ms) / 1000 : 0;
        if (d >= 86400)     snprintf(ago, sizeof ago, "%llud ago", (unsigned long long)(d / 86400));
        else if (d >= 3600) snprintf(ago, sizeof ago, "%lluh ago", (unsigned long long)(d / 3600));
        else if (d >= 60)   snprintf(ago, sizeof ago, "%llum ago", (unsigned long long)(d / 60));
        else                snprintf(ago, sizeof ago, "just now");
        char head[200];
        snprintf(head, sizeof head, "%s  \u00B7  %s  \u00B7  %u time%s, last %s%s", a->key,
                 a->current ? "still failing" : "stopped", a->count, a->count == 1 ? "" : "s", ago,
                 a->acked ? "" : "  \u00B7  not acknowledged");
        ocg_draw_text(rt, head, ocg_draw_ui(), ocg_draw_rf(body.left + 46, y + 4, body.right - 150, y + 24), OCG_COL_TEXT);
        ocg_draw_text(rt, a->message, ocg_draw_meta_w(), ocg_draw_rf(body.left + 46, y + 26, body.right - 150, y + rowh - 6), OCG_COL_MUTED);
        if (!a->acked && g_n_alertrows < (int)(sizeof g_alertrows / sizeof g_alertrows[0])) {
            ocg_rectf b = ocg_draw_rf(body.right - 136, y + 8, body.right - 20, y + 34);
            int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Acknowledge", ocg_draw_meta(), b, OCG_COL_TEXT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            g_alertrows[g_n_alertrows].r = b; g_alertrows[g_n_alertrows].id = a->id;
            snprintf(g_alertrows[g_n_alertrows].key, sizeof g_alertrows[0].key, "%s", a->key);
            {
                char aid[48], nm[160];
                snprintf(aid, sizeof aid, "admin.alert.%llu.ack", (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "Acknowledge %.120s", a->key);
                ocg_draw_control(aid, nm, b);
            }
            g_n_alertrows++;
        }
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

/* A small bordered button, recorded for the click handler. */
static void grp_button(ocg_gfx *rt, ocg_rectf b, const char *label, int danger, uint64_t id, int act) {
    int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, danger ? OCG_COL_DANGER : OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), b, danger ? OCG_COL_DANGER : OCG_COL_TEXT);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    {   /* As a control (REQ-290): the tab's buttons were drawn and clickable, and absent from the tree. */
        static const char *const ACT[5] = { "", "people", "edit", "delete", "remove" };
        char aid[64], nm[96];
        if (act == GRP_ACT_REMOVE) snprintf(aid, sizeof aid, "admin.group.member.%llu.remove", (unsigned long long)id);
        else if (act)              snprintf(aid, sizeof aid, "admin.group.%llu.%s", (unsigned long long)id, ACT[act]);
        else                       snprintf(aid, sizeof aid, "admin.groups.%s", !strcmp(label, "New group") ? "new" : "back");
        snprintf(nm, sizeof nm, "%s", label);
        ocg_draw_control(aid, nm, b);
    }
    if (act && g_n_grpacts < (int)(sizeof g_grpacts / sizeof g_grpacts[0])) {
        g_grpacts[g_n_grpacts].r = b;
        g_grpacts[g_n_grpacts].id = id;
        g_grpacts[g_n_grpacts].act = act;
        g_n_grpacts++;
    }
}

/* User groups (REQ-307): every group with its people, and New, Rename and
 * Delete; one group open shows its members, with Add people and Remove. */
static void draw_groups(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_grpacts = 0;
    g_grp_new_btn = g_grp_back_btn = ocg_draw_rf(0, 0, 0, 0); ocg_composer_grp_add_btn_set(ocg_draw_rf(0, 0, 0, 0));
    const oca_group_view *sel = ocg_composer_grp_sel() ? oca_model_group(m, ocg_composer_grp_sel()) : NULL;
    /* Deleted meanwhile, or the picker taken by New message since: either way
     * the member view has nothing to stand on, so back to the list. */
    if (ocg_composer_grp_sel() && (!sel || ocg_composer_tgt_host() != OCG_TGT_HOST_GROUP)) { ocg_composer_grp_pick_close(); ocg_composer_grp_sel_set(0); sel = NULL; }
    ocg_rectf bar = ocg_draw_rf(body.left + 20, body.top + 8, body.right - 20, body.top + 36);
    if (!sel) {
        ocg_draw_text(rt, "A group is a set of people one @handle reaches. Give one to a channel "
                      "and everyone in it is in the channel.",
                  ocg_draw_meta(), ocg_draw_rf(bar.left, bar.top, bar.right - 140, bar.bottom), OCG_COL_FAINT);
        if (ocg_ui_groups_may_create(m)) {
            g_grp_new_btn = ocg_draw_rf(bar.right - 120, bar.top, bar.right, bar.bottom);
            grp_button(rt, g_grp_new_btn, "New group", 0, 0, 0);
        }
    } else {
        g_grp_back_btn = ocg_draw_rf(bar.left, bar.top, bar.left + 110, bar.bottom);
        grp_button(rt, g_grp_back_btn, "← All groups", 0, 0, 0);
        char head[200];
        snprintf(head, sizeof head, "@%s  ·  %s", sel->handle, sel->name);
        ocg_draw_text(rt, head, ocg_draw_ui(), ocg_draw_rf(bar.left + 124, bar.top, bar.right, bar.bottom), OCG_COL_TEXT);
    }
    body.top += 44;
    /* Add people: the picker, and Add to its right, dimmed until someone is
     * chosen. The list it drops floats over the members, so it is drawn last. */
    float pick_bottom = 0;
    /* Whose controls these are: a member's own group, or any to an admin. */
    int manage = sel && ocg_ui_group_may_manage(m, sel->created_by);
    if (sel && manage) {
        float ph = ocg_composer_tgt_draw(rt, ocg_draw_rf(bar.left, body.top, bar.right - 108, body.top + OCG_UIS(38)), ocg_composer_grp_pick_focus());
        ocg_composer_grp_add_btn_set(ocg_draw_rf(bar.right - 96, body.top, bar.right, body.top + OCG_UIS(38)));
        int can = ocg_composer_grp_pick_chosen() > 0, hot = can && ocg_draw_in_rect(ocg_composer_grp_add_btn(), ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round(rt, ocg_composer_grp_add_btn(), OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, ocg_composer_grp_add_btn(), OCG_R_CONTROL, can ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Add", ocg_draw_meta(), ocg_composer_grp_add_btn(), can ? OCG_COL_TEXT : OCG_COL_FAINT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        pick_bottom = body.top + ph;
        body.top += ph + 8;
    }
    float rowh = OCG_UIS(44);
    ocg_draw_ovl_use(OCG_OVL_GROUPS);
    if (!sel) {
        if (m->n_groups == 0) { ocg_draw_overlay_empty(rt, body, "No groups yet."); return; }
        float y = ocg_draw_ovl_begin(rt, body, (float)m->n_groups * rowh + 8);
        for (size_t i = 0; i < m->n_groups; i++) {
            const oca_group_view *g = m->groups[i];
            if (y + rowh < body.top) { y += rowh; continue; }
            if (y > body.bottom) break;
            char head[200], sub[200];
            snprintf(head, sizeof head, "@%s", g->handle);
            ocg_draw_text(rt, head, ocg_draw_ui(), ocg_draw_rf(body.left + 20, y + 2, body.right - 330, y + 22), OCG_COL_TEXT);
            snprintf(sub, sizeof sub, "%s  ·  %u %s", g->name, (unsigned)g->n_members,
                     g->n_members == 1 ? "person" : "people");
            ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(body.left + 20, y + 20, body.right - 330, y + 40), OCG_COL_FAINT);
            grp_button(rt, ocg_draw_rf(body.right - 316, y + 8, body.right - 216, y + 34), "People", 0, g->id, GRP_ACT_MEMBERS);
            if (ocg_ui_group_may_manage(m, g->created_by)) {
                grp_button(rt, ocg_draw_rf(body.right - 208, y + 8, body.right - 124, y + 34), "Edit", 0, g->id, GRP_ACT_RENAME);
                grp_button(rt, ocg_draw_rf(body.right - 116, y + 8, body.right - 20, y + 34), "Delete", 1, g->id, GRP_ACT_DELETE);
            }
            ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
            y += rowh;
        }
        ocg_draw_ovl_end(rt, body);
        return;
    }
    if (sel->n_members == 0) {
        ocg_draw_overlay_empty(rt, body, manage ? "Nobody in this group yet. Add people." : "Nobody in this group yet.");
        if (manage) ocg_composer_tgt_list_draw(rt, m, pick_bottom, body.bottom, ocg_composer_grp_pick_focus());
        return;
    }
    float y = ocg_draw_ovl_begin(rt, body, (float)sel->n_members * rowh + 8);
    for (uint16_t i = 0; i < sel->n_members; i++) {
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        const char *nm = oca_model_user_name((oca_model *)m, sel->members[i]);
        ocg_draw_text(rt, nm && nm[0] ? nm : "(unknown)", ocg_draw_ui(),
                  ocg_draw_rf(body.left + 20, y + 10, body.right - 130, y + 34), OCG_COL_TEXT);
        if (manage)
            grp_button(rt, ocg_draw_rf(body.right - 116, y + 8, body.right - 20, y + 34), "Remove", 1,
                       sel->members[i], GRP_ACT_REMOVE);
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
    if (manage) ocg_composer_tgt_list_draw(rt, m, pick_bottom, body.bottom, ocg_composer_grp_pick_focus());
}

/* The three texts of a group, asked for in one form. 1 if confirmed. */
static int group_form(ocg_window *hwnd, const char *title, char *handle, char *name, char *desc) {
    ocg_text_field f[3] = {
        { OCG_FF_TEXT, "Handle", "What @ names: letters, digits, . _ -", "" },
        { OCG_FF_TEXT, "Name", "Shown beside the handle", "" },
        { OCG_FF_MULTILINE, "Description", "Optional", "" },
    };
    snprintf(f[0].value, sizeof f[0].value, "%s", handle);
    snprintf(f[1].value, sizeof f[1].value, "%s", name);
    snprintf(f[2].value, sizeof f[2].value, "%s", desc);
    if (!ocg_modal_form_dialog(hwnd, title, f, 3) || !f[0].value[0]) return 0;
    const char *h = f[0].value[0] == '@' ? f[0].value + 1 : f[0].value;
    snprintf(handle, OCW_GROUP_HANDLE_MAX + 1, "%s", h);
    snprintf(name, OCW_GROUP_NAME_MAX + 1, "%s", f[1].value);
    snprintf(desc, OCW_GROUP_DESC_MAX + 1, "%s", f[2].value);
    return 1;
}

int ocg_admin_groups_click(ocg_window *hwnd, const oca_model *m, int x, int y) {
    if (ocg_draw_in_rect(g_grp_new_btn, x, y)) {
        char h[OCW_GROUP_HANDLE_MAX + 1] = "", n[OCW_GROUP_NAME_MAX + 1] = "", d[OCW_GROUP_DESC_MAX + 1] = "";
        if (group_form(hwnd, "New group", h, n, d)) oca_client_create_group(ocg_ui_client(), h, n, d);
        return 1;
    }
    if (ocg_draw_in_rect(g_grp_back_btn, x, y)) { ocg_composer_grp_pick_close(); ocg_composer_grp_sel_set(0); return 1; }
    /* Add people: its list floats over the member rows, so it is asked first. */
    {   /* Only on a group this person manages: elsewhere the picker is not drawn. */
        const oca_group_view *open = ocg_composer_grp_sel() ? oca_model_group(m, ocg_composer_grp_sel()) : NULL;
        if (open && ocg_ui_group_may_manage(m, open->created_by) && ocg_composer_grp_pick_click(x, y)) return 1;
    }
    for (int i = 0; i < g_n_grpacts; i++) {
        if (!ocg_draw_in_rect(g_grpacts[i].r, x, y)) continue;
        const oca_group_view *g = oca_model_group(m, g_grpacts[i].act == GRP_ACT_REMOVE ? ocg_composer_grp_sel() : g_grpacts[i].id);
        if (!g) return 1;
        switch (g_grpacts[i].act) {
        case GRP_ACT_MEMBERS: ocg_composer_grp_pick_arm(); ocg_composer_grp_sel_set(g->id); break;
        case GRP_ACT_RENAME: {
            char h[OCW_GROUP_HANDLE_MAX + 1], n[OCW_GROUP_NAME_MAX + 1], d[OCW_GROUP_DESC_MAX + 1];
            snprintf(h, sizeof h, "%s", g->handle);
            snprintf(n, sizeof n, "%s", g->name);
            snprintf(d, sizeof d, "%s", g->description);
            uint64_t gid = g->id;
            if (group_form(hwnd, "Edit group", h, n, d)) oca_client_update_group(ocg_ui_client(), gid, h, n, d);
            break;
        }
        case GRP_ACT_DELETE: {
            char body[240];
            snprintf(body, sizeof body, "@%s leaves every channel it is in, and so does everyone who "
                     "was in those channels only through it.", g->handle);
            ocg_modal_confirm_open(hwnd, OCG_CONF_GROUP_DELETE, g->id, "Delete group?", body, "Delete");
            break;
        }
        case GRP_ACT_REMOVE:
            oca_client_group_members(ocg_ui_client(), g->id, 0, &g_grpacts[i].id, 1);
            break;
        }
        return 1;
    }
    return 0;
}

/* Admin > Custom emoji (REQ-072): the workspace's catalogue, by name, each with
 * its picture and who added it, narrowed by the search box. Delete is offered
 * where the daemon allows it -- to the emoji's creator and to admins and owners
 * -- and confirms first, since the messages that used it then show its name.
 * Live: the rows are the model's, which every EMOJI_LIST push replaces. */
static int emoji_admin_can_delete(const oca_model *m, const oca_custom_emoji *e) {
    return e->created_by == m->user_id || ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
}

static int emoji_name_cmp(const void *a, const void *b) {
    return strcmp((*(const oca_custom_emoji *const *)a)->name, (*(const oca_custom_emoji *const *)b)->name);
}

/* The catalogue's entries the search box admits, sorted by name; how many. */
static int emoji_admin_rows(const oca_model *m, const oca_custom_emoji **out, int max) {
    int n = 0;
    for (size_t i = 0; m && i < m->n_cemoji && n < max; i++)
        if (!ocg_emoji_q()[0] || strstr(m->cemoji[i].name, ocg_emoji_q())) out[n++] = &m->cemoji[i];
    qsort(out, (size_t)n, sizeof *out, emoji_name_cmp);
    return n;
}

static void draw_emoji_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_emojirows = 0;
    g_n_emojiren = 0;
    float y = body.top + 8;
    ocg_emoji_search_box_set(ocg_draw_rf(body.left + 20, y, body.right - 20, y + OCG_SEARCH_BOX_H));
    ocg_field_search_box_draw(rt, ocg_emoji_search_box(), OCG_COL_INPUT);
    if (ocg_field_efind()) {
        ocg_field_efind()->placeholder = "Search custom emoji";   /* the box Members shares */
        ocg_field_draw(rt, ocg_field_efind(), ocg_field_search_text_box(ocg_emoji_search_box()), OCG_COL_TEXT);
    }
    body.top = ocg_emoji_search_box().bottom + 8;

    const oca_custom_emoji *rows[128];
    int n = emoji_admin_rows(m, rows, 128);
    if (ocg_emoji_focus() >= n) ocg_emoji_focus_set(n - 1);
    g_emoji_list = body;
    if (!m->n_cemoji) {
        ocg_draw_overlay_empty(rt, body, "No custom emoji yet. Workspace menu \u2192 Add custom emoji.");
        return;
    }
    if (!n) { ocg_draw_overlay_empty(rt, body, "No custom emoji match."); return; }
    ocg_draw_ovl_use(OCG_OVL_EMOJI);
    float rowh = OCG_UIS(44);
    if (ocg_emoji_reveal() && ocg_emoji_focus() >= 0) {
        float top = (float)ocg_emoji_focus() * rowh, visible = body.bottom - body.top;
        if (top < ocg_draw_ovl_scroll())                      ocg_draw_ovl_scroll_set(top);
        if (top + rowh + 8 > ocg_draw_ovl_scroll() + visible) ocg_draw_ovl_scroll_set(top + rowh + 8 - visible);
    }
    ocg_emoji_reveal_set(0);
    float yy = ocg_draw_ovl_begin(rt, body, (float)n * rowh + 8);
    for (int i = 0; i < n; i++) {
        const oca_custom_emoji *e = rows[i];
        if (yy + rowh < body.top) { yy += rowh; continue; }
        if (yy > body.bottom) break;
        if (i == ocg_emoji_focus())
            ocg_draw_fill_round(rt, ocg_draw_rf(body.left + 8, yy + 2, body.right - 12, yy + rowh - 2), OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_rectf pic = ocg_draw_rf(body.left + 20, yy + 6, body.left + 20 + OCG_UIS(32), yy + 6 + OCG_UIS(32));
        if (!ocg_draw_avatar_image(rt, e->attachment_id, pic, 3.0f, 1)) ocg_draw_avatar_want(e->attachment_id);
        float tx = pic.right + 12;
        char nm[56];
        snprintf(nm, sizeof nm, ":%s:", e->name);
        ocg_draw_text(rt, nm, ocg_draw_ui(), ocg_draw_rf(tx, yy + 2, body.right - 130, yy + 22), OCG_COL_TEXT);
        const char *by = oca_model_user_name((oca_model *)m, e->created_by);
        /* Who added it and when, and the old names it still answers to. */
        char sub[400], when[40] = "", was[200] = "";
        if (e->created_at) {
            time_t t = (time_t)(e->created_at / 1000);
            struct tm lt;
            if (ocs_localtime_r(&t, &lt)) strftime(when, sizeof when, " on %d %b %Y", &lt);
        }
        for (uint8_t k = 0; k < e->n_aliases; k++) {
            size_t u = strlen(was);
            snprintf(was + u, sizeof was - u, "%s:%s:", k ? " " : " \xC2\xB7 was ", e->aliases[k]);
        }
        snprintf(sub, sizeof sub, "Added by %s%s%s", (by && by[0]) ? by : "someone no longer here", when, was);
        float lim = body.right - (emoji_admin_can_delete(m, e) ? 220 : 130);
        ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(tx, yy + 20, lim, yy + 40), OCG_COL_FAINT);
        if (emoji_admin_can_delete(m, e)) {
            /* Rename, beside Delete and by the same rule. */
            ocg_rectf rb = ocg_draw_rf(body.right - 212, yy + 8, body.right - 124, yy + 34);
            int rhot = ocg_draw_in_rect(rb, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, rb, OCG_R_CONTROL, rhot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, rb, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Rename", ocg_draw_meta(), rb, OCG_COL_TEXT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            if (g_n_emojiren < (int)(sizeof g_emojiren / sizeof g_emojiren[0])) {
                g_emojiren[g_n_emojiren].r = rb;
                snprintf(g_emojiren[g_n_emojiren].name, sizeof g_emojiren[0].name, "%s", e->name);
                g_n_emojiren++;
            }
            ocg_rectf b = ocg_draw_rf(body.right - 116, yy + 8, body.right - 20, yy + 34);
            int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_DANGER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Delete", ocg_draw_meta(), b, OCG_COL_DANGER);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            if (g_n_emojirows < (int)(sizeof g_emojirows / sizeof g_emojirows[0])) {
                g_emojirows[g_n_emojirows].r = b;
                snprintf(g_emojirows[g_n_emojirows].name, sizeof g_emojirows[0].name, "%s", e->name);
                g_n_emojirows++;
            }
        }
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, yy + rowh - 1, body.right - 20, yy + rowh), OCG_COL_BORDER);
        yy += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

static void pf_btn(ocg_gfx *rt, ocg_rectf b, const char *label, int danger, uint64_t id, int act) {
    int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, danger ? OCG_COL_DANGER : OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), b, danger ? OCG_COL_DANGER : OCG_COL_TEXT);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    if (g_n_pfacts < (int)(sizeof g_pfacts / sizeof g_pfacts[0])) {
        {   /* as a control (REQ-290) */
            char aid[64];
            snprintf(aid, sizeof aid, "admin.field.%llu.%s", (unsigned long long)id,
                     act == PFA_RENAME ? "rename" : act == PFA_UP ? "up" : act == PFA_DOWN ? "down" : "delete");
            ocg_draw_control(aid, label, b);
        }
        g_pfacts[g_n_pfacts].r = b; g_pfacts[g_n_pfacts].id = id; g_pfacts[g_n_pfacts].act = act;
        g_n_pfacts++;
    }
}

static void draw_pfields_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_pfacts = 0;
    float y = body.top + 12;
    ocg_draw_text(rt, "Fields every profile shows, beside name, title and pronouns. People fill in "
                  "their own. At most 20.", ocg_draw_meta_w(),
              ocg_draw_rf(body.left + 20, y, body.right - 160, y + 40), OCG_COL_MUTED);
    g_pf_new_btn = ocg_draw_rf(0, 0, 0, 0);
    if (m->n_pfields < OCW_MAX_PROFILE_FIELDS) {
        g_pf_new_btn = ocg_draw_rf(body.right - 140, y, body.right - 20, y + 30);
        ocg_draw_fill_round(rt, g_pf_new_btn, OCG_R_CONTROL, OCG_COL_ACCENT);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "New field", ocg_draw_ui(), g_pf_new_btn, OCG_COL_ON_ACCENT);
        ocg_draw_control("admin.fields.new", "New field", g_pf_new_btn);   /* as a control (REQ-290) */
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
    }
    y += 48;
    if (!m->n_pfields) {
        ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom), "No profile fields yet.");
        return;
    }
    float rowh = OCG_UIS(44);
    for (uint8_t k = 0; k < m->n_pfields && y + rowh <= body.bottom; k++) {
        const oca_pfield *f = &m->pfields[k];
        ocg_draw_text(rt, f->label, ocg_draw_ui(), ocg_draw_rf(body.left + 20, y + 2, body.right - 380, y + 22), OCG_COL_TEXT);
        {   /* Its kind, and the section it is shown under. */
            static const char *const KIND[] = { "Text", "Link", "Date", "Person" };
            char kl[96];
            snprintf(kl, sizeof kl, "%s%s%s", KIND[f->kind <= OCW_PROFILE_FIELD_PERSON ? f->kind : 0],
                     f->section[0] ? " \u00B7 " : "", f->section);
            ocg_draw_text(rt, kl, ocg_draw_meta(), ocg_draw_rf(body.left + 20, y + 20, body.right - 380, y + 40), OCG_COL_FAINT);
        }
        float bx = body.right - 20;
        ocg_rectf del = ocg_draw_rf(bx - 80, y + 8, bx, y + 34);           bx = del.left - 8;
        ocg_rectf dn  = ocg_draw_rf(bx - 60, y + 8, bx, y + 34);           bx = dn.left - 8;
        ocg_rectf up  = ocg_draw_rf(bx - 50, y + 8, bx, y + 34);           bx = up.left - 8;
        ocg_rectf rn  = ocg_draw_rf(bx - 80, y + 8, bx, y + 34);
        pf_btn(rt, rn, "Rename", 0, f->id, PFA_RENAME);
        if (k > 0)                  pf_btn(rt, up, "Up", 0, f->id, PFA_UP);
        if (k + 1 < m->n_pfields)   pf_btn(rt, dn, "Down", 0, f->id, PFA_DOWN);
        pf_btn(rt, del, "Delete", 1, f->id, PFA_DELETE);
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
}

/* Swap field `id` with its neighbour above (dir -1) or below (+1): each takes
 * the other's position, two renames that keep their labels. */
static void pf_move(const oca_model *m, uint64_t id, int dir) {
    for (uint8_t k = 0; k < m->n_pfields; k++) {
        if (m->pfields[k].id != id) continue;
        int o = (int)k + dir;
        if (o < 0 || o >= m->n_pfields) return;
        const oca_pfield *a = &m->pfields[k], *b = &m->pfields[o];
        uint16_t pa = a->position, pb = b->position;
        /* Equal positions (both made with the same number) are split, so the
         * order the list shows is the order that is stored. */
        if (pa == pb) pb = (uint16_t)(dir < 0 ? pa - 1 : pa + 1);
        if (pb == 0) { pb = 1; pa = 2; }
        oca_client_set_profile_field(ocg_ui_client(), a->id, OCW_PROFILE_FIELD_SET, a->kind, pb, a->label, a->section);
        oca_client_set_profile_field(ocg_ui_client(), b->id, OCW_PROFILE_FIELD_SET, b->kind, pa, b->label, b->section);
        return;
    }
}

int ocg_admin_pfields_click(ocg_window *hwnd, const oca_model *m, int x, int y) {
    if (!ocg_ui_client()) return 0;
    if (ocg_draw_in_rect(g_pf_new_btn, x, y)) {
        ocg_text_field f[3] = {
            { OCG_FF_TEXT,   "Label", "What the field is called, such as Department or Location.", "" },
            { OCG_FF_CHOICE, "Kind",  "Text|Link|Date|Person", "0" },
            { OCG_FF_TEXT,   "Section", "Optional: a heading the card shows it under, such as Work.", "" },
        };
        if (ocg_modal_form_dialog(hwnd, "New profile field", f, 3) && f[0].value[0]) {
            int k = atoi(f[1].value);
            if (k < 0 || k > (int)OCW_PROFILE_FIELD_PERSON) k = 0;
            oca_client_set_profile_field(ocg_ui_client(), 0, OCW_PROFILE_FIELD_SET, k, 0, f[0].value, f[2].value);
        }
        return 1;
    }
    for (int i = 0; i < g_n_pfacts; i++) {
        if (!ocg_draw_in_rect(g_pfacts[i].r, x, y)) continue;
        uint64_t id = g_pfacts[i].id;
        const oca_pfield *pf = NULL;
        for (uint8_t k = 0; k < m->n_pfields; k++) if (m->pfields[k].id == id) pf = &m->pfields[k];
        if (!pf) return 1;
        switch (g_pfacts[i].act) {
        case PFA_RENAME: {
            ocg_text_field f[2] = { { OCG_FF_TEXT, "Label", "", "" },
                                    { OCG_FF_TEXT, "Section", "A heading the card shows it under; empty for none.", "" } };
            snprintf(f[0].value, sizeof f[0].value, "%s", pf->label);
            snprintf(f[1].value, sizeof f[1].value, "%s", pf->section);
            uint8_t kind = pf->kind;
            if (ocg_modal_form_dialog(hwnd, "Rename profile field", f, 2) && f[0].value[0])
                oca_client_set_profile_field(ocg_ui_client(), id, OCW_PROFILE_FIELD_SET, kind, 0, f[0].value, f[1].value);
            break;
        }
        case PFA_UP:   pf_move(m, id, -1); break;
        case PFA_DOWN: pf_move(m, id, +1); break;
        case PFA_DELETE: {
            char body[240];
            snprintf(body, sizeof body, "%.64s goes from every profile, with what everyone wrote in it.", pf->label);
            ocg_modal_confirm_open(hwnd, OCG_CONF_PFIELD_DELETE, id, "Delete profile field?", body, "Delete");
            break;
        }
        }
        return 1;
    }
    return 0;
}

void ocg_admin_emoji_rename_ask(ocg_window *hwnd, const char *name) {
    if (!ocg_ui_client() || !name || !name[0]) return;
    static char hint[160];
    snprintf(hint, sizeof hint, "Letters, digits, _ - and +. Messages that used :%s: keep showing it.", name);
    ocg_text_field f[1] = { { OCG_FF_TEXT, "New name", hint, "" } };
    snprintf(f[0].value, sizeof f[0].value, "%s", name);
    char old[OCW_EMOJI_NAME_MAX + 1];
    snprintf(old, sizeof old, "%s", name);   /* the row's buffer is repainted under the form */
    if (ocg_modal_form_dialog(hwnd, "Rename custom emoji", f, 1) && f[0].value[0] && strcmp(f[0].value, old))
        oca_client_rename_emoji(ocg_ui_client(), old, f[0].value[0] == ':' ? f[0].value + 1 : f[0].value);
}

void ocg_admin_emoji_delete_ask(ocg_window *hwnd, const char *name) {
    char title[80], body[200];
    snprintf(g_confirm_emoji, sizeof g_confirm_emoji, "%s", name);
    snprintf(title, sizeof title, "Delete :%s:?", name);
    snprintf(body, sizeof body, "Messages that used :%s: will show the name instead.", name);
    ocg_modal_confirm_open(hwnd, OCG_CONF_EMOJI_DELETE, 0, title, body, "Delete");
}

/* ---- Members: every person in a table, sorted, filtered, acted on in bulk ---- */

enum { MCOL_NAME = 0, MCOL_EMAIL, MCOL_ROLE, MCOL_STATUS, MCOL_SEEN, MCOL_COUNT };
enum { MB_MEMBER = 0, MB_ADMIN, MB_OWNER, MB_DEACT, MB_REACT, MB_COUNT };
#define MSEL_MAX 512
static int       g_msort, g_mdesc;
static uint64_t  g_msel[MSEL_MAX];
static int       g_n_msel, g_manchor = -1;
static ocg_rectf g_mhead[MCOL_COUNT], g_mall, g_mbtn[MB_COUNT];
static struct { ocg_rectf r; uint64_t uid; int ix; } g_mrow[MSEL_MAX];
static int       g_n_mrow;
static const oca_model *g_mm;          /* the model the last sort read */

static const char *role_name(uint8_t r) { return r == OCW_ROLE_OWNER ? "Owner" : r == OCW_ROLE_ADMIN ? "Admin" : "Member"; }

static int msel_has(uint64_t uid) { for (int i = 0; i < g_n_msel; i++) if (g_msel[i] == uid) return 1; return 0; }
static void msel_toggle(uint64_t uid) {
    for (int i = 0; i < g_n_msel; i++)
        if (g_msel[i] == uid) { g_msel[i] = g_msel[--g_n_msel]; return; }
    if (g_n_msel < MSEL_MAX) g_msel[g_n_msel++] = uid;
}

static int ci_has_s(const char *hay, const char *q) {
    size_t n = strlen(q);
    if (!n) return 1;
    for (const char *p = hay; *p; p++) if (!SDL_strncasecmp(p, q, n)) return 1;
    return 0;
}

static int mcmp(const void *a, const void *b) {
    const oca_member *x = &g_mm->users[*(const size_t *)a], *y = &g_mm->users[*(const size_t *)b];
    int c = 0;
    switch (g_msort) {
    case MCOL_EMAIL:  c = SDL_strcasecmp(x->email, y->email); break;
    case MCOL_ROLE:   c = (int)y->role - (int)x->role; break;
    case MCOL_STATUS: c = (int)x->disabled - (int)y->disabled; break;
    case MCOL_SEEN:   c = x->last_seen > y->last_seen ? -1 : x->last_seen < y->last_seen ? 1 : 0; break;
    default: break;
    }
    if (!c) c = SDL_strcasecmp(x->label[0] ? x->label : x->name, y->label[0] ? y->label : y->name);
    return g_mdesc ? -c : c;
}

/* The people, in the table's order: not agents, not the workspace's own sender,
 * matching the find box by name or email. */
static size_t members_rows(const oca_model *m, size_t *out, size_t cap) {
    size_t n = 0;
    const char *q = ocg_emoji_q();
    for (size_t i = 0; m && i < m->n_users && n < cap; i++) {
        const oca_member *u = &m->users[i];
        if (u->agent || u->user_id == m->ws_sender) continue;
        if (!ci_has_s(u->name, q) && !ci_has_s(u->label, q) && !ci_has_s(u->email, q)) continue;
        out[n++] = i;
    }
    g_mm = m;
    qsort(out, n, sizeof *out, mcmp);
    return n;
}

static void draw_members_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_mrow = 0;
    float y = body.top + 8;
    ocg_emoji_search_box_set(ocg_draw_rf(body.left + 20, y, body.right - 20, y + OCG_SEARCH_BOX_H));
    ocg_field_search_box_draw(rt, ocg_emoji_search_box(), OCG_COL_INPUT);
    if (ocg_field_efind()) {
        ocg_field_efind()->placeholder = "Find members by name or email";   /* the box Custom emoji shares */
        ocg_field_draw(rt, ocg_field_efind(), ocg_field_search_text_box(ocg_emoji_search_box()), OCG_COL_TEXT);
    }
    y = ocg_emoji_search_box().bottom + 10;
    static size_t rows[MSEL_MAX];
    size_t n = members_rows(m, rows, MSEL_MAX);
    /* Select all, what is chosen, and what can be done to it. */
    int all = n > 0;
    for (size_t i = 0; i < n; i++) if (!msel_has(m->users[rows[i]].user_id)) { all = 0; break; }
    float bh = OCG_UIS(26);
    g_mall = ocg_draw_rf(body.left + 20, y + 4, body.left + 20 + OCG_UIS(16), y + 4 + OCG_UIS(16));
    if (all) {
        ocg_draw_fill_round(rt, g_mall, OCG_R_CONTROL, OCG_COL_ACCENT);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "\u2713", ocg_draw_meta(), g_mall, OCG_COL_ON_ACCENT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    } else ocg_draw_stroke_round(rt, g_mall, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_control("admin.members.all", all ? "Select all, all selected" : "Select all", g_mall);
    char chosen[48];
    snprintf(chosen, sizeof chosen, "%d selected", g_n_msel);
    ocg_draw_text(rt, chosen, ocg_draw_meta(), ocg_draw_rf(g_mall.right + 8, y, g_mall.right + 90, y + bh), OCG_COL_MUTED);
    static const char *const BL[MB_COUNT] = { "Make member", "Make admin", "Make owner", "Deactivate", "Reactivate" };
    static const char *const BA[MB_COUNT] = { "admin.members.make_member", "admin.members.make_admin", "admin.members.make_owner",
                                              "admin.members.deactivate", "admin.members.reactivate" };
    float bx = g_mall.right + 96;
    int busy = m->bulk.running;
    for (int k = 0; k < MB_COUNT; k++) {
        float bw = ocg_draw_text_width(BL[k], ocg_draw_meta()) + 18;
        g_mbtn[k] = ocg_draw_rf(bx, y, bx + bw, y + bh);
        int off = !g_n_msel || busy;
        ocg_draw_fill_round(rt, g_mbtn[k], OCG_R_CONTROL, off ? OCG_COL_BASE : (k == MB_DEACT ? OCG_COL_DANGER : OCG_COL_INPUT));
        ocg_draw_stroke_round(rt, g_mbtn[k], OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, BL[k], ocg_draw_meta(), ocg_draw_rf(g_mbtn[k].left, g_mbtn[k].top + 4, g_mbtn[k].right, g_mbtn[k].bottom),
                      off ? OCG_COL_FAINT : (k == MB_DEACT ? 0xFFFFFF : OCG_COL_TEXT));
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        char nm[64];
        snprintf(nm, sizeof nm, "%s%s", BL[k], off ? ", unavailable" : "");
        ocg_draw_control(BA[k], nm, g_mbtn[k]);
        bx = g_mbtn[k].right + 6;
    }
    y += bh + 8;
    /* What the last bulk action did. */
    if (m->bulk.op && (m->bulk.ok || m->bulk.failed || busy)) {
        char res[260];
        if (busy) snprintf(res, sizeof res, "Changing\u2026 %u of %u", (unsigned)(m->bulk.ok + m->bulk.failed), (unsigned)m->bulk.n);
        else if (!m->bulk.failed) snprintf(res, sizeof res, "%u changed.", (unsigned)m->bulk.ok);
        else snprintf(res, sizeof res, "%u changed, %u not: %s", (unsigned)m->bulk.ok, (unsigned)m->bulk.failed, m->bulk.first_reason);
        ocg_draw_text(rt, res, ocg_draw_meta(), ocg_draw_rf(body.left + 20, y, body.right - 20, y + 18),
                      m->bulk.failed ? OCG_COL_DANGER : OCG_COL_MUTED);
        ocg_draw_control("admin.members.result", res, ocg_draw_rf(body.left + 20, y, body.right - 20, y + 18));
        y += 22;
    }
    /* The headers: a click sorts by it, again reverses. */
    static const char *const HL[MCOL_COUNT] = { "Name", "Email", "Role", "Status", "Last seen" };
    static const char *const HA[MCOL_COUNT] = { "admin.members.sort.name", "admin.members.sort.email", "admin.members.sort.role",
                                                "admin.members.sort.status", "admin.members.sort.seen" };
    float x0 = body.left + 48, w = body.right - 20 - x0;
    const float frac[MCOL_COUNT] = { 0.26f, 0.30f, 0.12f, 0.14f, 0.18f };
    float cx[MCOL_COUNT + 1];
    cx[0] = x0;
    for (int k = 0; k < MCOL_COUNT; k++) cx[k + 1] = cx[k] + w * frac[k];
    for (int k = 0; k < MCOL_COUNT; k++) {
        char hl[40];
        snprintf(hl, sizeof hl, "%s%s", HL[k], g_msort == k ? (g_mdesc ? " \u2191" : " \u2193") : "");
        g_mhead[k] = ocg_draw_rf(cx[k], y, cx[k + 1] - 6, y + 20);
        ocg_draw_text(rt, hl, ocg_draw_meta(), g_mhead[k], g_msort == k ? OCG_COL_TEXT : OCG_COL_MUTED);
        char nm[64];
        snprintf(nm, sizeof nm, "Sort by %s%s", HL[k], g_msort == k ? (g_mdesc ? ", descending" : ", ascending") : "");
        ocg_draw_control(HA[k], nm, g_mhead[k]);
    }
    y += 22;
    ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y, body.right - 20, y + 1), OCG_COL_BORDER);
    y += 2;
    /* The rows. */
    float rowh = OCG_UIS(34);
    ocg_rectf list = ocg_draw_rf(body.left, y, body.right, body.bottom);
    ocg_draw_ovl_use(OCG_OVL_MEMBERS);
    float ry = ocg_draw_ovl_begin(rt, list, (float)n * rowh + 8);
    for (size_t i = 0; i < n; i++, ry += rowh) {
        if (ry + rowh < list.top) continue;
        if (ry > list.bottom) break;
        const oca_member *u = &m->users[rows[i]];
        int sel = msel_has(u->user_id);
        ocg_rectf r = ocg_draw_rf(body.left + 20, ry, body.right - 20, ry + rowh);
        if (sel) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_SELECT);
        else if (ocg_draw_in_rect(r, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, r, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_rectf box = ocg_draw_rf(body.left + 20 + 4, ry + (rowh - OCG_UIS(16)) / 2, body.left + 20 + 4 + OCG_UIS(16), ry + (rowh + OCG_UIS(16)) / 2);
        if (sel) {
            ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "\u2713", ocg_draw_meta(), box, OCG_COL_ON_ACCENT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        } else ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        char seen[48] = "Never";
        if (u->last_seen) ocg_ui_rel_time(u->last_seen, seen, sizeof seen);
        const char *cells[MCOL_COUNT] = { u->label[0] ? u->label : u->name, u->email[0] ? u->email : "\u2014",
                                          role_name(u->role), u->disabled ? "Deactivated" : "Active", seen };
        for (int k = 0; k < MCOL_COUNT; k++)
            ocg_draw_text(rt, cells[k], k == 0 ? ocg_draw_ui() : ocg_draw_meta(), ocg_draw_rf(cx[k], ry + 7, cx[k + 1] - 6, ry + rowh),
                          k == 0 ? OCG_COL_TEXT : (k == 3 && u->disabled ? OCG_COL_DANGER : OCG_COL_MUTED));
        if (g_n_mrow < MSEL_MAX) {
            g_mrow[g_n_mrow].r = r; g_mrow[g_n_mrow].uid = u->user_id; g_mrow[g_n_mrow].ix = (int)i; g_n_mrow++;
            char aid[48], nm[400];
            snprintf(aid, sizeof aid, "admin.members.row.%llu", (unsigned long long)u->user_id);
            snprintf(nm, sizeof nm, "%s, %s, %s, %s, last seen %s%s", cells[0], cells[1], cells[2], cells[3], seen, sel ? ", selected" : "");
            ocg_draw_control(aid, nm, r);
        }
    }
    ocg_draw_ovl_end(rt, list);
}

int ocg_admin_members_click(float x, float y) {
    const oca_model *m = ocg_ui_model();
    if (!m) return 0;
    for (int k = 0; k < MCOL_COUNT; k++)
        if (ocg_draw_in_rect(g_mhead[k], x, y)) { if (g_msort == k) g_mdesc = !g_mdesc; else { g_msort = k; g_mdesc = 0; } return 1; }
    if (ocg_draw_in_rect(g_mall, x, y)) {
        static size_t rows[MSEL_MAX];
        size_t n = members_rows(m, rows, MSEL_MAX);
        int all = n > 0;
        for (size_t i = 0; i < n; i++) if (!msel_has(m->users[rows[i]].user_id)) { all = 0; break; }
        g_n_msel = 0;
        if (!all) for (size_t i = 0; i < n && g_n_msel < MSEL_MAX; i++) g_msel[g_n_msel++] = m->users[rows[i]].user_id;
        return 1;
    }
    for (int k = 0; k < MB_COUNT; k++) {
        if (!ocg_draw_in_rect(g_mbtn[k], x, y)) continue;
        if (!g_n_msel || m->bulk.running || !ocg_ui_client()) return 1;
        /* Only those it would change: a role already held, a removal already
         * made, a member already active is no change to count. */
        uint64_t ids[MSEL_MAX]; size_t n = 0;
        for (int i = 0; i < g_n_msel; i++) {
            const oca_member *u = NULL;
            for (size_t j = 0; j < m->n_users; j++) if (m->users[j].user_id == g_msel[i]) u = &m->users[j];
            if (!u) continue;
            int want = k == MB_DEACT ? !u->disabled : k == MB_REACT ? u->disabled
                     : !u->disabled && u->role != (k == MB_OWNER ? OCW_ROLE_OWNER : k == MB_ADMIN ? OCW_ROLE_ADMIN : OCW_ROLE_MEMBER);
            if (want) ids[n++] = u->user_id;
        }
        if (!n) { ocg_feedback_confirm("Nothing to change: they are all that already."); return 1; }
        uint8_t op = k == MB_DEACT ? OCA_BULK_DEACTIVATE : k == MB_REACT ? OCA_BULK_REACTIVATE : OCA_BULK_ROLE;
        uint8_t role = k == MB_OWNER ? OCW_ROLE_OWNER : k == MB_ADMIN ? OCW_ROLE_ADMIN : OCW_ROLE_MEMBER;
        oca_client_admin_bulk(ocg_ui_client(), op, role, ids, n);
        return 1;
    }
    for (int i = 0; i < g_n_mrow; i++) {
        if (!ocg_draw_in_rect(g_mrow[i].r, x, y)) continue;
        int ctrl = ocg_ui_mod_down(OCG_KEY_CONTROL), shift = ocg_ui_mod_down(OCG_KEY_SHIFT);
        if (shift && g_manchor >= 0) {           /* the range from the last one clicked */
            int a = g_manchor < g_mrow[i].ix ? g_manchor : g_mrow[i].ix, b = g_manchor < g_mrow[i].ix ? g_mrow[i].ix : g_manchor;
            static size_t rows[MSEL_MAX];
            size_t n = members_rows(m, rows, MSEL_MAX);
            if (!ctrl) g_n_msel = 0;
            for (int k = a; k <= b && k < (int)n; k++) if (!msel_has(m->users[rows[k]].user_id)) msel_toggle(m->users[rows[k]].user_id);
        } else if (ctrl) {                       /* one more, or one fewer */
            msel_toggle(g_mrow[i].uid);
            g_manchor = g_mrow[i].ix;
        } else {                                 /* that one alone, or none */
            int only = g_n_msel == 1 && g_msel[0] == g_mrow[i].uid;
            g_n_msel = 0;
            if (!only) g_msel[g_n_msel++] = g_mrow[i].uid;
            g_manchor = g_mrow[i].ix;
        }
        return 1;
    }
    return 0;
}

void ocg_admin_members_tick(void) {
    const oca_model *m = ocg_ui_model();
    if (m && m->bulk.running && ocg_ui_client()) oca_client_admin_bulk_step(ocg_ui_client());
}

static void draw_kv(ocg_gfx *rt, ocg_rectf body, float *y,
                    const char *k, const char *v, uint32_t vcol);
/* The workspace's email settings (REQ-367), as the server's operator set them:
 * read-only, as every setting of theirs is here. */
static void draw_email_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    static const struct { const char *key, *label, *unit; } R[5] = {
        { "email_mentions", "Mention email", "" }, { "email_mention_delay_default", "Sent after, unless chosen", " minutes unread" },
        { "email_digest", "Digests", "" }, { "email_digest_days_default", "Digest days, unless chosen", "" },
        { "email_digest_time_default", "Digest time, unless chosen", "" },
    };
    float y = body.top + 12;
    draw_kv(rt, body, &y, "Email", m->email.levels & OCW_EMAIL_PROVIDER ? "on" : "not set up on this workspace", OCG_COL_TEXT);
    for (int i = 0; i < 5; i++) {
        char v[64] = "", line[96];
        if (!oca_model_workspace_setting(m, R[i].key, v, sizeof v)) continue;
        snprintf(line, sizeof line, "%s%s", v, R[i].unit);
        draw_kv(rt, body, &y, R[i].label, line, OCG_COL_TEXT);
    }
    ocg_draw_text(rt, "Set by whoever runs this server. Each member chooses their own in Preferences, Notifications.", ocg_draw_meta(),
                  ocg_draw_rf(body.left + 24, y + 10, body.right - 20, y + 30), OCG_COL_FAINT);
}

void ocg_admin_draw_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.top, reg.right, reg.top + OCG_EMOJI_HEADER_H), OCG_COL_HEADER);
    ocg_draw_text(rt, "Admin", ocg_draw_display(), ocg_draw_rf(reg.left + 20, reg.top, reg.right - 20, reg.top + OCG_EMOJI_HEADER_H),
              OCG_COL_TEXT);

    static const struct { const char *label; int icon; } T[OCG_ADM_COUNT] = {
        { "Storage",   OCP_ICON_FILE },
        { "Audit log", OCP_ICON_SETTINGS },
        { "Invites",   OCP_ICON_USER },
        { "Groups",    OCP_ICON_USER },
        { "Alerts",    OCP_ICON_ALERT },
        { "Custom emoji", OCP_ICON_SMILE },
        { "Usage",     OCP_ICON_USER },
        { "Blocks",    OCP_ICON_USER },
        { "Profile fields", OCP_ICON_USER },
        { "Agents",    OCP_ICON_USER },
        { "AI clients", OCP_ICON_USER },
        { "Webhooks",  OCP_ICON_SEND },
        { "Members",   OCP_ICON_USER },
        { "Linkifiers", OCP_ICON_AT },
        { "Email",     OCP_ICON_SEND },
        { "Apps",      OCP_ICON_SETTINGS },
    };
    /* Members first: the tab an admin comes for most. */
    static const int ORDER[OCG_ADM_COUNT] = { OCG_ADM_MEMBERS, OCG_ADM_STORAGE, OCG_ADM_AUDIT, OCG_ADM_INVITES, OCG_ADM_GROUPS,
                                              OCG_ADM_ALERTS, OCG_ADM_EMOJI, OCG_ADM_USAGE, OCG_ADM_BLOCKS, OCG_ADM_PFIELDS,
                                              OCG_ADM_AGENTS, OCG_ADM_CONNECTIONS, OCG_ADM_WEBHOOKS, OCG_ADM_APPS, OCG_ADM_LINKIFIERS, OCG_ADM_EMAIL };
    float tx = reg.left + 16, ty = reg.top + OCG_EMOJI_HEADER_H;
    int admin = ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
    /* The row wraps: a tab that would pass the edge starts a second row (a
     * third if need be), every tab keeping its label, and the page starts
     * below the last. A tab past the edge could not be reached. */
    float right = reg.right - 16;
    int rows = 1;
    {
        float x = tx;
        for (int k = 0; k < OCG_ADM_COUNT; k++) {
            int i = ORDER[k];
            if (!admin && i != OCG_ADM_EMOJI) continue;
            float tw = 26 + ocg_draw_text_width(T[i].label, ocg_draw_ui()) + 16;
            if (x + tw > right && x > tx) { rows++; x = tx; }
            x += tw + 4;
        }
    }
    float bar = OCG_TABBAR_H * (float)rows;
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, ty, reg.right, ty + bar), OCG_COL_HEADER);
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, ty + bar - 1, reg.right, ty + bar), OCG_COL_BORDER);
    float rowy = ty;
    for (int k = 0; k < OCG_ADM_COUNT; k++) {
        int i = ORDER[k];
        /* A member reaches Admin only through the picker's Manage link, and is
         * shown the one tab it opens. */
        if (!admin && i != OCG_ADM_EMOJI && !(i == OCG_ADM_GROUPS && ocg_ui_groups_may_create(m))) {
            g_adm_tabs[i] = ocg_draw_rf(0, 0, 0, 0); continue;
        }
        int on = (ocg_emoji_adm_tab() == i);
        float tw = 26 + ocg_draw_text_width(T[i].label, ocg_draw_ui()) + 16;
        if (tx + tw > right && tx > reg.left + 16) { tx = reg.left + 16; rowy += OCG_TABBAR_H; }
        ocg_rectf r = ocg_draw_rf(tx, rowy + 2, tx + tw, rowy + OCG_TABBAR_H - 1);
        uint32_t col = on ? OCG_COL_TEXT : OCG_COL_MUTED;
        ocg_draw_lucide(rt, T[i].icon, ocg_draw_rf(r.left + 6, r.top + 8, r.left + 22, r.bottom - 8), col);
        ocg_draw_text(rt, T[i].label, ocg_draw_ui(), ocg_draw_rf(r.left + 26, r.top, r.right, r.bottom), col);
        if (on) ocg_draw_fill(rt, ocg_draw_rf(r.left + 4, r.bottom - 2, r.right - 4, r.bottom), OCG_COL_ACCENT);
        g_adm_tabs[i] = r;
        tx = r.right + 4;
    }
    ty += bar - OCG_TABBAR_H;   /* the page below the last row */
    ocg_rectf body = ocg_draw_rf(reg.left, ty + OCG_TABBAR_H, reg.right, reg.bottom);
    if (ocg_emoji_adm_tab() == OCG_ADM_EMOJI) { draw_emoji_admin(rt, m, body); return; }
    /* Groups, to a member where members make their own (REQ-307). */
    if (!admin && ocg_emoji_adm_tab() == OCG_ADM_GROUPS && ocg_ui_groups_may_create(m)) { draw_groups(rt, m, body); return; }
    if (!admin) {
        ocg_draw_overlay_empty(rt, body, "Admin only.");
        return;
    }
    if (ocg_emoji_adm_tab() == OCG_ADM_MEMBERS)     draw_members_admin(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_STORAGE) ocg_admin_draw_storage(rt, m, body, 1);
    else if (ocg_emoji_adm_tab() == OCG_ADM_INVITES) draw_invites(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_GROUPS)  draw_groups(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_PFIELDS) draw_pfields_admin(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_ALERTS)  draw_alerts_admin(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_USAGE)   draw_usage(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_BLOCKS)  draw_blocks_admin(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_AGENTS)  draw_agents_admin(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_CONNECTIONS) draw_connections(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_WEBHOOKS) draw_webhooks_admin(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_LINKIFIERS) ocg_admin_draw_linkifiers(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_EMAIL)   draw_email_admin(rt, m, body);
    else if (ocg_emoji_adm_tab() == OCG_ADM_APPS)    ocg_apps_draw(rt, m, body);
    else                              ocg_admin_draw_audit(rt, m, body, 1);
}

void ocg_admin_draw_sessions(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    if (m->sessions_loading) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    if (m->n_sessions == 0) {
        ocg_draw_overlay_empty(rt, body, "No other sessions.");
        return;
    }
    float rowh = OCG_UIS(52);
    g_n_sess_rows = 0;
    ocg_draw_ovl_use(OCG_OVL_SESSIONS);
    float y = ocg_draw_ovl_begin(rt, body, (float)m->n_sessions * rowh + 12);
    for (size_t i = 0; i < m->n_sessions; i++) {
        const oca_session_row *sr = &m->sessions[i];
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        char head[128];
        snprintf(head, sizeof head, "%s%s",
                 sr->device[0] ? sr->device : "Unnamed device",
                 sr->current ? "   (this device)" : "");
        ocg_draw_text(rt, head, sr->current ? ocg_draw_ui_b() : ocg_draw_ui(),
                  ocg_draw_rf(body.left + 8, y + 4, body.right - 8, y + 26),
                  sr->current ? OCG_COL_TEXT : OCG_COL_MUTED);
        char sub[160], seen[48] = "", exp[48] = "";
        if (sr->last_seen) ocg_ui_rel_time(sr->last_seen, seen, sizeof seen);
        uint64_t now = (uint64_t)ocg_ui_app_time() * 1000ull;   /* wall clock, not the monotonic one */
        if (sr->expires_at > now) {
            uint64_t d = (sr->expires_at - now) / 86400000ull;
            snprintf(exp, sizeof exp, "expires in %llud", (unsigned long long)d);
        }
        snprintf(sub, sizeof sub, "%s%s%s", seen[0] ? "last seen " : "", seen,
                 exp[0] ? (seen[0] ? "  \u00B7  " : "") : "");
        if (exp[0]) snprintf(sub + strlen(sub), sizeof sub - strlen(sub), "%s", exp);
        ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(body.left + 8, y + 24, body.right - 8, y + 44),
                  OCG_COL_FAINT);
        if (!sr->current && g_n_sess_rows < 32) {   /* another device: signed out on its own */
            ocg_rectf b = ocg_draw_rf(body.right - 100, y + 12, body.right - 8, y + 40);
            ocg_draw_fill_round(rt, b, OCG_R_CONTROL, ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y()) ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Sign out", ocg_draw_ui(), ocg_draw_rf(b.left, b.top + 1, b.right, b.bottom), OCG_COL_TEXT);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            g_sess_rows[g_n_sess_rows].r = b;
            g_sess_rows[g_n_sess_rows].sid = sr->session_id;
            g_n_sess_rows++;
            char aid[64], nm[96];
            snprintf(aid, sizeof aid, "sessions.%llu.signout", (unsigned long long)sr->session_id);
            snprintf(nm, sizeof nm, "Sign out %s", sr->device[0] ? sr->device : "Unnamed device");
            ocg_draw_control(aid, nm, b);
        }
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 8, y + rowh - 1, body.right - 8, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

void ocg_admin_via_group_reason(char *buf, size_t cap, const char *name, const char *handle) {
    snprintf(buf, cap, "%s is in this channel through @%s. Take them out of the "
             "group, or the group off the channel.", name, handle);
}

void ocg_admin_channel_group_remove_ask(ocg_window *hwnd, const oca_model *m, uint64_t cid, uint64_t gid) {
    const oca_group_view *g = oca_model_group(m, gid);
    const oca_channel *c = oca_model_channel((oca_model *)m, cid);
    if (!g || !c) return;
    char where[96] = "", title[80], body[240];
    ocg_ui_channel_label(m, c, where, sizeof where);
    snprintf(title, sizeof title, "Take @%.24s off %.40s?", g->handle, where);
    snprintf(body, sizeof body, "Anyone in %s only through @%s leaves it.", where, g->handle);
    ocg_modal_confirm_open(hwnd, OCG_CONF_CHANNEL_GROUP_REMOVE, gid, title, body, "Remove");
    g_confirm_cid = cid;
}

void ocg_admin_channel_group_pick(ocg_window *hwnd, const oca_model *m, uint64_t cid, int add) {
    const oca_channel *ch = oca_model_channel((oca_model *)m, cid);
    if (!ch) return;
    uint64_t ids[64]; int n = 0;
    char opts[1024] = "";
    size_t used = 0;
    for (size_t i = 0; i < m->n_groups && n < 64; i++) {
        int has = 0;
        for (uint16_t k = 0; k < ch->n_groups; k++) if (ch->groups[k] == m->groups[i]->id) has = 1;
        if (has != !add) continue;
        int w = snprintf(opts + used, sizeof opts - used, "%s@%s", n ? "|" : "", m->groups[i]->handle);
        if (w < 0 || (size_t)w >= sizeof opts - used) break;
        used += (size_t)w;
        ids[n++] = m->groups[i]->id;
    }
    if (!n) {
        /* Remove a group is offered only while the channel has one: none
         * here means it was taken off while the menu was open, and there is
         * nothing to say. */
        if (add)
            ocg_feedback_confirm(m->n_groups ? "This channel already has every group."
                                             : "There are no groups yet. An admin makes them in Admin > Groups.");
        return;
    }
    ocg_text_field f[1] = { { OCG_FF_SELECT, "Group", opts, "0" } };
    if (!ocg_modal_form_dialog(hwnd, add ? "Add a group to this channel" : "Remove a group from this channel", f, 1))
        return;
    int pick = atoi(f[0].value);
    if (pick < 0 || pick >= n) return;
    if (add) oca_client_channel_group(ocg_ui_client(), cid, ids[pick], 1);
    else     ocg_admin_channel_group_remove_ask(hwnd, m, cid, ids[pick]);
}

static void draw_kv(ocg_gfx *rt, ocg_rectf body, float *y,
                    const char *k, const char *v, uint32_t vcol) {
    ocg_draw_text(rt, k, ocg_draw_ui(), ocg_draw_rf(body.left + 24, *y, body.left + 240, *y + 26), OCG_COL_MUTED);
    ocg_draw_text(rt, v, ocg_draw_ui(), ocg_draw_rf(body.left + 240, *y, body.right - 20, *y + 26), vcol);
    *y += 28;
}

void ocg_admin_draw_storage(ocg_gfx *rt, const oca_model *m, ocg_rectf reg, int embedded) {
    ocg_rectf body = embedded ? reg : ocg_draw_pane_header(rt, reg, "Storage usage");

    g_storage_refresh = ocg_draw_rf(body.right - 116, body.top + 8, body.right - 20, body.top + 36);
    ocg_draw_fill_round(rt, g_storage_refresh, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, g_storage_refresh, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "Refresh", ocg_draw_meta(), g_storage_refresh, OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;

    if (!m->storage_have) { ocg_draw_overlay_empty(rt, body, "Loading\u2026"); return; }
    const oca_storage_view *s = &m->storage;
    char v[96]; float y = body.top + 12;

    ocg_draw_text(rt, "DISK", ocg_draw_meta(), ocg_draw_rf(body.left + 24, y, body.right - 20, y + 18), OCG_COL_FAINT);
    y += 22;
    if (s->total_bytes == 0) {
        /* Attachments in S3: the daemon measures no filesystem (CONFIG.md). */
        draw_kv(rt, body, &y, "Free", "not measured (attachments in S3)", OCG_COL_TEXT);
    } else {
    ocg_ui_human_bytes(s->avail_bytes, v, sizeof v);
    char tot[64], free_[96];
    ocg_ui_human_bytes(s->total_bytes, tot, sizeof tot);
    snprintf(free_, sizeof free_, "%s free of %s", v, tot);
    draw_kv(rt, body, &y, "Free", free_, s->under_pressure ? OCG_COL_DANGER : OCG_COL_TEXT);
    }
    char both[96];
    ocg_ui_human_bytes(s->attach_bytes, v, sizeof v);
    snprintf(both, sizeof both, "%llu file(s), %s", (unsigned long long)s->attach_count, v);
    draw_kv(rt, body, &y, "Attachments", both, OCG_COL_TEXT);
    if (s->under_pressure)
        draw_kv(rt, body, &y, "State", "under pressure: uploads may be refused", OCG_COL_DANGER);

    y += 10;
    ocg_draw_text(rt, "POLICY", ocg_draw_meta(), ocg_draw_rf(body.left + 24, y, body.right - 20, y + 18), OCG_COL_FAINT);
    y += 22;
    if (s->max_age_days) snprintf(v, sizeof v, "expire after %llu day(s)", (unsigned long long)s->max_age_days);
    else                 snprintf(v, sizeof v, "kept indefinitely");
    draw_kv(rt, body, &y, "Attachments", v, OCG_COL_TEXT);
    draw_kv(rt, body, &y, "Eviction under pressure",
            s->evict_enabled ? "on (oldest first)" : "off", OCG_COL_TEXT);
    ocg_ui_human_bytes(s->reserve_bytes, v, sizeof v);
    draw_kv(rt, body, &y, "Database reserve", v, OCG_COL_TEXT);

    y += 10;
    ocg_draw_text(rt, "RECLAIMED SO FAR", ocg_draw_meta(), ocg_draw_rf(body.left + 24, y, body.right - 20, y + 18), OCG_COL_FAINT);
    y += 22;
    snprintf(v, sizeof v, "%llu abandoned \u00b7 %llu expired \u00b7 %llu evicted",
             (unsigned long long)s->rec_orphan, (unsigned long long)s->rec_expired,
             (unsigned long long)s->rec_evicted);
    /* Evictions are the destructive reclaims — flagged once any have happened. */
    draw_kv(rt, body, &y, "Attachments", v, s->rec_evicted ? OCG_COL_DANGER : OCG_COL_TEXT);
}

/* One bar chart: a caption, then `n` bars scaled to the largest, each labelled
 * below by `labels` (every `every`-th, so they never collide), its value above
 * the tallest. Returns the y below it. */
static float usage_bars(ocg_gfx *rt, ocg_rectf body, float y, const char *caption, const uint32_t *vals,
                        char labels[][12], int n, int every) {
    ocg_draw_text(rt, caption, ocg_draw_meta(), ocg_draw_rf(body.left + 24, y, body.right - 20, y + 18), OCG_COL_FAINT);
    y += 22;
    uint32_t top = 0;
    for (int i = 0; i < n; i++) if (vals[i] > top) top = vals[i];
    char peak[32];
    snprintf(peak, sizeof peak, "most: %u", (unsigned)top);
    ocg_draw_text(rt, peak, ocg_draw_micro(), ocg_draw_rf(body.left + 24, y, body.right - 20, y + 14), OCG_COL_MUTED);
    y += 16;
    const float h = 72, left = body.left + 24, width = body.right - 20 - left;
    float slot = n > 0 ? width / (float)n : width, gap = slot > 6 ? 2 : 0;
    ocg_draw_fill(rt, ocg_draw_rf(left, y + h, left + width, y + h + 1), OCG_COL_BORDER);
    for (int i = 0; i < n; i++) {
        float bh = top ? h * (float)vals[i] / (float)top : 0;
        if (vals[i] && bh < 2) bh = 2;
        float x = left + slot * (float)i;
        if (bh > 0) ocg_draw_fill(rt, ocg_draw_rf(x, y + h - bh, x + slot - gap, y + h), OCG_COL_ACCENT);
        if (labels && (i % every == 0 || i == n - 1))
            ocg_draw_text(rt, labels[i], ocg_draw_micro(), ocg_draw_rf(x, y + h + 3, x + slot * (float)every, y + h + 17), OCG_COL_MUTED);
    }
    return y + h + 24;
}

/* "Nov 11" for a day since the epoch (UTC), with no C library date call:
 * Windows' has no gmtime_r. H. Hinnant's civil_from_days. */
static void usage_day_label(uint32_t day, char out[12]) {
    static const char *const MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int64_t z = (int64_t)day + 719468;
    int64_t era = z / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned mo = mp < 10 ? mp + 3 : mp - 9;
    snprintf(out, 12, "%s %u", MON[mo - 1], d);
}

static void draw_usage(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    float cx = body.left + 20;
    for (int i = 0; i < 3; i++) {
        char lab[24];
        snprintf(lab, sizeof lab, "Last %u days", g_usage_periods[i]);
        float cw = ocg_draw_text_width(lab, ocg_draw_meta()) + 22;
        g_usage_chips[i] = ocg_draw_rf(cx, body.top + 6, cx + cw, body.top + 30);
        ocg_draw_chip_r(rt, g_usage_chips[i], lab, g_usage_days == g_usage_periods[i]);
        cx += cw + 6;
    }
    if (!m->usage_have) { ocg_draw_overlay_empty(rt, body, "Loading…"); return; }
    const oca_usage_view *u = &m->usage;
    static uint32_t vals[OCW_USAGE_MAX_DAYS];
    static char labels[OCW_USAGE_MAX_DAYS][12];
    float y = body.top + 42;

    /* The heavy work's memory, as it is now: the budget, what is held, and
     * what waits for it, by stream. */
    if (u->heavy_budget_mb) {
        char held[80], waits[200] = "";
        snprintf(held, sizeof held, "%u of %u MB in use", (unsigned)u->heavy_held_mb, (unsigned)u->heavy_budget_mb);
        static const char *const WHAT[OCW_HEAVY_STREAMS] = { "voice input", "read-aloud", "export", "call recording", "summary" };
        static const char *const WHATS[OCW_HEAVY_STREAMS] = { "voice input", "read-aloud", "exports", "call recordings", "summaries" };
        for (int i = 0; i < OCW_HEAVY_STREAMS; i++) {
            if (!u->heavy_waiting[i]) continue;
            size_t at = strlen(waits);
            snprintf(waits + at, sizeof waits - at, "%s%u %s", at ? ", " : "", (unsigned)u->heavy_waiting[i],
                     u->heavy_waiting[i] == 1 ? WHAT[i] : WHATS[i]);
        }
        draw_kv(rt, body, &y, "Heavy work's memory", held, OCG_COL_TEXT);
        draw_kv(rt, body, &y, "Waiting for memory", waits[0] ? waits : "nothing", waits[0] ? OCG_COL_NOTICE : OCG_COL_MUTED);
        y += 10;
    }
    int every = u->n_days > 45 ? 14 : u->n_days > 10 ? 7 : 1;

    for (int i = 0; i < u->n_days; i++) {
        usage_day_label(u->day[i].day, labels[i]);
        vals[i] = u->day[i].active;
    }
    y = usage_bars(rt, body, y, "ACTIVE MEMBERS, BY DAY", vals, labels, u->n_days, every);
    for (int i = 0; i < u->n_weeks; i++) {
        snprintf(labels[i], sizeof labels[i], "W%02u", (unsigned)(u->week[i].week % 100));
        vals[i] = u->week[i].active;
    }
    y = usage_bars(rt, body, y, "ACTIVE MEMBERS, BY WEEK", vals, labels, u->n_weeks, 1);
    for (int i = 0; i < u->n_days; i++) {
        usage_day_label(u->day[i].day, labels[i]);
        vals[i] = u->day[i].messages;
    }
    y = usage_bars(rt, body, y, "MESSAGES POSTED, BY DAY", vals, labels, u->n_days, every);

    ocg_draw_text(rt, "BUSIEST CHANNELS", ocg_draw_meta(), ocg_draw_rf(body.left + 24, y, body.right - 20, y + 18), OCG_COL_FAINT);
    y += 22;
    if (!u->n_channels) {
        ocg_draw_text(rt, "No messages in channels in this period.", ocg_draw_ui(), ocg_draw_rf(body.left + 24, y, body.right - 20, y + 22),
                  OCG_COL_MUTED);
        return;
    }
    for (int i = 0; i < u->n_channels && y < body.bottom - 22; i++) {
        char name[160], cnt[48];
        if (u->channel[i].name[0]) snprintf(name, sizeof name, "#%s", u->channel[i].name);
        else                       snprintf(name, sizeof name, "private channel");
        snprintf(cnt, sizeof cnt, "%u message%s", (unsigned)u->channel[i].messages,
                 u->channel[i].messages == 1 ? "" : "s");
        draw_kv(rt, body, &y, name, cnt, OCG_COL_TEXT);
    }
}

int ocg_admin_usage_click(float x, float y) {
    for (int i = 0; i < 3; i++)
        if (ocg_draw_in_rect(g_usage_chips[i], x, y)) {
            g_usage_days = g_usage_periods[i];
            if (ocg_ui_client()) oca_client_usage(ocg_ui_client(), g_usage_days);
            return 1;
        }
    return 0;
}

/* The workspace's blocks, for an owner or admin: who blocks whom, and since
 * when. Nobody else sees a block, the person blocked included. */
static void draw_blocks_admin(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    if (!m->block_list_have) { ocg_draw_overlay_empty(rt, body, "Loading…"); return; }
    if (!m->n_block_list) { ocg_draw_overlay_empty(rt, body, "Nobody has blocked anyone."); return; }
    static const char *const MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    float y = body.top + 12;
    for (uint16_t i = 0; i < m->n_block_list && y < body.bottom - 22; i++) {
        const ocw_block_entry *b = &m->block_list[i];
        const char *a = oca_model_user_name((oca_model *)m, b->blocker_id);
        const char *t = oca_model_user_name((oca_model *)m, b->blocked_id);
        /* The day, from days since the epoch (H. Hinnant's civil_from_days):
         * Windows' C library has no gmtime_r. */
        int64_t z = (int64_t)(b->since_ms / 86400000ull) + 719468;
        int64_t era = z / 146097;
        unsigned doe = (unsigned)(z - era * 146097);
        unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        unsigned mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, mo = mp < 10 ? mp + 3 : mp - 9;
        long yr = (long)((int64_t)yoe + era * 400 + (mo <= 2));
        char who[200], since[48];
        snprintf(who, sizeof who, "%s blocks %s", a && a[0] ? a : "someone", t && t[0] ? t : "someone");
        snprintf(since, sizeof since, "since %s %u, %ld", MON[mo - 1], d, yr);
        draw_kv(rt, body, &y, who, since, OCG_COL_TEXT);
    }
}

static const char *admin_audit_family(uint8_t f) {
    return f == 1 ? "admin" : f == 2 ? "account" : f == 3 ? "security" : f == 4 ? "moderation" :
           f == 5 ? "MCP" : f == 6 ? "content check" : "";
}

void ocg_admin_draw_audit(ocg_gfx *rt, const oca_model *m, ocg_rectf reg, int embedded) {
    ocg_rectf body = embedded ? reg : ocg_draw_pane_header(rt, reg, "Audit log");
    ocg_draw_ovl_use(OCG_OVL_AUDIT);

    /* The filters are the daemon's (AUDIT_QUERY): a chip asks for the newest
     * page of that family, so a sparse family still fills a page, paged back by
     * time. The actor and action set from a row show as chips that clear them. */
    static const char *FAMS[5] = { "All", "Admin", "Account", "Security", "Moderation" };
    float fx = body.left + 20;
    g_n_audit_filters = 0;
    for (int f = 0; f < 5; f++) {
        float fw = ocg_draw_text_width(FAMS[f], ocg_draw_meta()) + 22;
        ocg_rectf b = ocg_draw_rf(fx, body.top + 6, fx + fw, body.top + 30);
        int on = (m->audit_family == f);
        ocg_draw_chip_r(rt, b, FAMS[f], on);
        if (g_n_audit_filters < 5) g_audit_filters[g_n_audit_filters++] = b;
        fx += fw + 6;
    }
    g_audit_clear_actor = g_audit_clear_action = ocg_draw_rf(0, 0, 0, 0);
    if (m->audit_actor) {
        char lab[96];
        snprintf(lab, sizeof lab, "By %s  \u00d7", g_audit_actor_name[0] ? g_audit_actor_name : "one person");
        float fw = ocg_draw_text_width(lab, ocg_draw_meta()) + 22;
        g_audit_clear_actor = ocg_draw_rf(fx, body.top + 6, fx + fw, body.top + 30);
        ocg_draw_chip_r(rt, g_audit_clear_actor, lab, 1);
        fx += fw + 6;
    }
    if (m->audit_action[0]) {
        char lab[96];
        snprintf(lab, sizeof lab, "%s  \u00d7", m->audit_action);
        float fw = ocg_draw_text_width(lab, ocg_draw_meta()) + 22;
        g_audit_clear_action = ocg_draw_rf(fx, body.top + 6, fx + fw, body.top + 30);
        ocg_draw_chip_r(rt, g_audit_clear_action, lab, 1);
    }
    body.top += 36;

    g_n_audit_rowhits = 0;
    if (m->n_audit == 0) {
        int any = m->audit_family || m->audit_actor || m->audit_action[0];
        ocg_draw_overlay_empty(rt, body, any ? "Nothing matches these filters yet." : "No audit entries.");
        return;
    }

    float rowh = OCG_UIS(46);
    if (g_audit_focus >= (int)m->n_audit) g_audit_focus = (int)m->n_audit - 1;
    if (g_audit_reveal && g_audit_focus >= 0) {
        float top = (float)g_audit_focus * rowh, visible = body.bottom - body.top;
        if (top < ocg_draw_ovl_scroll())                 ocg_draw_ovl_scroll_set(top);
        if (top + rowh > ocg_draw_ovl_scroll() + visible) ocg_draw_ovl_scroll_set(top + rowh - visible);
    }
    g_audit_reveal = 0;
    float y = ocg_draw_ovl_begin(rt, body, (float)m->n_audit * rowh + 34);
    for (size_t i = 0; i < m->n_audit; i++) {
        const oca_audit_view *a = &m->audit[i];
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        if ((int)i == g_audit_focus)
            ocg_draw_fill_round(rt, ocg_draw_rf(body.left + 12, y + 1, body.right - 12, y + rowh - 1), OCG_R_CONTROL, OCG_COL_HOVER);
        char when[20] = "";
        if (a->at_ms) { time_t t = (time_t)(a->at_ms / 1000); struct tm tv;
            if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tv); }
        char head[220];
        snprintf(head, sizeof head, "%s  ·  %s  ·  %s%s%s", when,
                 a->actor_name[0] ? a->actor_name : "system", a->action,
                 a->target[0] ? " → " : "", a->target);
        ocg_draw_text(rt, head, ocg_draw_ui(), ocg_draw_rf(body.left + 20, y, body.right - 90, y + 24),
                  a->outcome ? OCG_COL_TEXT : OCG_COL_DANGER);
        /* Where the actor and the action fall in the head, as clickable
         * pickers: "<when>  ·  <actor>  ·  <action>". */
        if (g_n_audit_rowhits < (int)(sizeof g_audit_rowhits / sizeof g_audit_rowhits[0])) {
            char pre[96];
            snprintf(pre, sizeof pre, "%s  \u00b7  ", when);
            float ax = body.left + 20 + ocg_draw_text_width(pre, ocg_draw_ui());
            const char *who = a->actor_name[0] ? a->actor_name : "system";
            float aw = ocg_draw_text_width(who, ocg_draw_ui());
            char mid[96];
            snprintf(mid, sizeof mid, "%s  \u00b7  ", who);
            float cx = body.left + 20 + ocg_draw_text_width(pre, ocg_draw_ui()) + ocg_draw_text_width(mid, ocg_draw_ui());
            float cw = ocg_draw_text_width(a->action, ocg_draw_ui());
            g_audit_rowhits[g_n_audit_rowhits].actor = ocg_draw_rf(ax, y, ax + aw, y + 24);
            g_audit_rowhits[g_n_audit_rowhits].action = ocg_draw_rf(cx, y, cx + cw, y + 24);
            g_audit_rowhits[g_n_audit_rowhits].actor_id = a->actor_id;
            g_audit_rowhits[g_n_audit_rowhits].row = ocg_draw_rf(body.left + 12, y, body.right - 12, y + rowh);
            g_audit_rowhits[g_n_audit_rowhits].idx = (int)i;
            snprintf(g_audit_rowhits[g_n_audit_rowhits].action_name,
                     sizeof g_audit_rowhits[0].action_name, "%s", a->action);
            g_n_audit_rowhits++;
        }
        char meta[160];
        snprintf(meta, sizeof meta, "%s%s%s", admin_audit_family(a->family),
                 a->detail[0] ? " · " : "", a->detail);
        ocg_draw_text(rt, meta, ocg_draw_meta(), ocg_draw_rf(body.left + 20, y + 24, body.right - 20, y + 44), OCG_COL_MUTED);
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
    /* Scrolling to the bottom pages older entries: the frame is timestamp-cursor
     * paged, but oca_client_audit_query(c, 0) was called once and never again. */
    if (ocg_draw_ovl_max() > 0.5f && ocg_draw_ovl_scroll() >= ocg_draw_ovl_max() - 1.0f)
        ocg_draw_text(rt, "Loading older entries\u2026", ocg_draw_meta(),
                  ocg_draw_rf(body.left + 20, y + 4, body.right - 20, y + 26), OCG_COL_FAINT);
    ocg_draw_ovl_end(rt, body);
}

void ocg_admin_draw_weblist(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    const oca_channel *c = oca_model_channel((oca_model *)m, m->weblist_channel);
    char title[160];
    snprintf(title, sizeof title, "Webhooks: %s", (c && c->name) ? c->name : "channel");
    ocg_rectf body = ocg_draw_pane_header(rt, reg, title);
    g_n_webrows = 0;
    g_n_webacts = 0;
    if (m->n_webhooks == 0) {
        ocg_draw_overlay_empty(rt, body, "No webhooks. Right-click the channel → Create webhook.");
        return;
    }
    /* Rotate is the answer to a leaked token, because REVEAL IS IMPOSSIBLE: only the
     * SHA-256 is stored, so the token cannot be shown again. Saying that
     * here is the difference between a missing feature and an explained one. */
    ocg_draw_text(rt, "A token is shown once. If one leaks, rotate it. It cannot be shown again.",
              ocg_draw_meta(), ocg_draw_rf(body.left + 20, body.top + 4, body.right - 16, body.top + 24), OCG_COL_FAINT);
    body.top += 28;
    ocg_draw_ovl_use(OCG_OVL_WEB);
    float rowh = OCG_UIS(40);
    float y = ocg_draw_ovl_begin(rt, body, (float)m->n_webhooks * rowh);
    for (size_t i = 0; i < m->n_webhooks; i++) {
        const oca_webhook_view *wv = &m->webhooks[i];
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        ocg_draw_text(rt, wv->label, ocg_draw_ui(), ocg_draw_rf(body.left + 20, y, body.right - 120, y + 24),
                  wv->disabled ? OCG_COL_MUTED : OCG_COL_TEXT);
        /* State as a chip rather than a "(disabled)" suffix, so an enabled hook
         * is positively marked instead of merely lacking a word. */
        const char *st = wv->disabled ? "disabled" : "active";
        float cw = ocg_draw_text_width(st, ocg_draw_meta()) + 18;
        /* Three buttons on the right; the chip sits left of them. */
        struct { const char *lbl; int act; } B[3] = {
            { wv->disabled ? "Enable" : "Disable", 1 }, { "Rotate", 2 }, { "Delete", 3 }
        };
        float bx = body.right - 20;
        for (int k = 2; k >= 0; k--) {
            float bw = ocg_draw_text_width(B[k].lbl, ocg_draw_meta()) + 22;
            ocg_rectf b = ocg_draw_rf(bx - bw, y + 4, bx, y + 30);
            int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, B[k].act == 3 ? OCG_COL_DANGER : OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, B[k].lbl, ocg_draw_meta(), b, B[k].act == 3 ? OCG_COL_DANGER : OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            {   /* the button, a control a screen reader presses */
                static const char *const ACT[] = { "", "switch", "rotate", "delete" };
                char aid[64], nm[120];
                snprintf(aid, sizeof aid, "webhook.%llu.%s", (unsigned long long)wv->webhook_id, ACT[B[k].act]);
                snprintf(nm, sizeof nm, "%s the webhook %.60s", B[k].lbl, wv->label);
                ocg_draw_control(aid, nm, b);
            }
            if (g_n_webacts < (int)(sizeof g_webacts / sizeof g_webacts[0])) {
                g_webacts[g_n_webacts].r = b;
                g_webacts[g_n_webacts].wid = wv->webhook_id;
                g_webacts[g_n_webacts].act = B[k].act;
                g_webacts[g_n_webacts].disabled = wv->disabled;
                g_n_webacts++;
            }
            bx = b.left - 6;
        }
        ocg_rectf ocg_draw_chip = ocg_draw_rf(bx - cw - 8, y + 2, bx - 8, y + 24);
        ocg_draw_fill_round(rt, ocg_draw_chip, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, ocg_draw_chip, OCG_R_CONTROL, wv->disabled ? OCG_COL_BORDER : OCG_COL_ONLINE, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, st, ocg_draw_meta(), ocg_draw_chip, wv->disabled ? OCG_COL_FAINT : OCG_COL_ONLINE);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        /* No created-date column: WEBHOOK_LIST carries id/channel/label/disabled
         * and nothing else, so there is no date to show without a wire change. */
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        if (g_n_webrows < (int)(sizeof g_webrows / sizeof g_webrows[0])) {
            g_webrows[g_n_webrows].top = y; g_webrows[g_n_webrows].bot = y + rowh;
            g_webrows[g_n_webrows].wid = wv->webhook_id; g_n_webrows++;
        }
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

static int audit_is_message(const oca_audit_view *a) { return !strncmp(a->action, "message.", 8); }

int ocg_admin_audit_menu_open(ocg_window *hwnd, const oca_model *m, int idx, float x, float y) {
    if (!m || idx < 0 || (size_t)idx >= m->n_audit) return 0;
    g_audit_menu = m->audit[idx];
    const oca_audit_view *a = &g_audit_menu;
    int seen = a->channel_id && oca_model_channel((oca_model *)m, a->channel_id);
    const char *who = a->actor_id ? oca_model_user_name(m, a->actor_id) : NULL;
    ocg_menu_n_mi_set(0);
    OCG_MI_SECTION("AUDIT ENTRY");
    if (who && who[0] && !oca_model_is_workspace_sender(m, a->actor_id))
        OCG_MI_ITEM(AUDIT_CMD_MEMBER, "Open member");
    if (seen) OCG_MI_ITEM(AUDIT_CMD_CHANNEL, "Go to channel");
    if (seen && audit_is_message(a) && a->target_id) OCG_MI_ITEM(AUDIT_CMD_MESSAGE, "Go to message");
    if (a->actor_id && m->audit_actor != a->actor_id) OCG_MI_ITEM(AUDIT_CMD_BY_ACTOR, "Filter by this actor");
    if (a->action[0] && strcmp(m->audit_action, a->action) != 0)
        OCG_MI_ITEM(AUDIT_CMD_BY_ACTION, "Filter by this action");
    if (ocg_menu_n_mi() <= 1) { ocg_menu_n_mi_set(0); return 0; }
    ocg_ui_menu_set(OCG_MENU_AUDIT); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1);
    ocg_menu_w_set(OCG_UIS(220));
    ocg_menu_x_set(x); ocg_menu_y_set(y);
    float mh = 12; for (int k = 0; k < ocg_menu_n_mi(); k++) mh += ocg_menu_item_h(ocg_menu_mi()[k].kind);
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
    if (ocg_menu_y() + mh > H - 8) ocg_menu_y_set(H - 8 - mh);
    if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
    ocg_ui_invalidate();
    return 1;
}

void ocg_admin_audit_menu_run(ocg_window *hwnd, int cmd) {
    const oca_model *m = ocg_ui_model();
    const oca_audit_view *a = &g_audit_menu;
    if (!m || !ocg_ui_client()) return;
    switch (cmd) {
    case AUDIT_CMD_MEMBER:
        ocg_ui_view_set(OCG_VIEW_HOME); ocg_ui_close_overlays();
        ocg_members_profile_open(a->actor_id);
        break;
    case AUDIT_CMD_CHANNEL:
    case AUDIT_CMD_MESSAGE:
        if (!a->channel_id || !oca_model_channel((oca_model *)m, a->channel_id)) {
            ocg_feedback_failed("That conversation is not one you can see.");
            break;
        }
        ocg_ui_open_conversation_at(hwnd, a->channel_id, cmd == AUDIT_CMD_MESSAGE ? a->target_id : 0);
        break;
    case AUDIT_CMD_BY_ACTOR:
        snprintf(g_audit_actor_name, sizeof g_audit_actor_name, "%s", a->actor_name);
        oca_client_audit_filter(ocg_ui_client(), m->audit_family, a->actor_id, m->audit_action);
        ocg_draw_ovl_scroll_set(0); g_audit_focus = -1;
        break;
    case AUDIT_CMD_BY_ACTION:
        oca_client_audit_filter(ocg_ui_client(), m->audit_family, m->audit_actor, a->action);
        ocg_draw_ovl_scroll_set(0); g_audit_focus = -1;
        break;
    }
    ocg_ui_invalidate();
}

int ocg_admin_audit_key(ocg_window *hwnd, int vk) {
    (void)hwnd;
    const oca_model *m = ocg_ui_model();
    if (!m || !m->audit_open || m->n_audit == 0 || ocg_field_ed_focus() || ocg_ui_menu() || ocg_ui_modal_open()) return 0;
    int n = (int)m->n_audit, at = g_audit_focus;
    switch (vk) {
    case OCG_KEY_DOWN: at = at < 0 ? 0 : at + 1; break;
    case OCG_KEY_UP:   at = at < 0 ? 0 : at - 1; break;
    case OCG_KEY_HOME: at = 0; break;
    case OCG_KEY_END:  at = n - 1; break;
    default: return 0;
    }
    if (at < 0) at = 0;
    if (at >= n) at = n - 1;
    g_audit_focus = at;
    g_audit_reveal = 1;
    return 1;
}

/* This component's state, as the other components reach it. */
const ocg_rectf *ocg_admin_adm_tabs(void) { return g_adm_tabs; }
const ocg_whbtns *ocg_admin_whbtns(void) { return g_whbtns; }
int      ocg_admin_n_whbtns(void) { return g_n_whbtns; }
const ocg_sess_rows *ocg_admin_sess_rows(void) { return g_sess_rows; }
int      ocg_admin_n_sess_rows(void) { return g_n_sess_rows; }
uint64_t ocg_admin_agt_sel(void) { return g_agt_sel; }
void     ocg_admin_agt_sel_set(uint64_t agent) { g_agt_sel = agent; }
uint64_t ocg_admin_confirm_cid(void) { return g_confirm_cid; }
const ocg_invrows *ocg_admin_invrows(void) { return g_invrows; }
const ocg_alertrows *ocg_admin_alertrows(void) { return g_alertrows; }
int ocg_admin_n_alertrows(void) { return g_n_alertrows; }
int ocg_admin_n_invrows(void) { return g_n_invrows; }
const ocg_emojirows *ocg_admin_emojirows(void) { return g_emojirows; }
const ocg_emojiren *ocg_admin_emojiren(void) { return g_emojiren; }
int ocg_admin_n_emojiren(void) { return g_n_emojiren; }
int ocg_admin_n_emojirows(void) { return g_n_emojirows; }
const char *ocg_admin_confirm_emoji(void) { return g_confirm_emoji; }
const ocg_webacts *ocg_admin_webacts(void) { return g_webacts; }
int ocg_admin_n_webacts(void) { return g_n_webacts; }
const ocg_webrows *ocg_admin_webrows(void) { return g_webrows; }
int ocg_admin_n_webrows(void) { return g_n_webrows; }
const ocg_rectf *ocg_admin_audit_filters(void) { return g_audit_filters; }
int ocg_admin_n_audit_filters(void) { return g_n_audit_filters; }
const ocg_audit_rowhits *ocg_admin_audit_rowhits(void) { return g_audit_rowhits; }
int   ocg_admin_audit_focus(void) { return g_audit_focus; }
void  ocg_admin_audit_focus_set(int idx) { g_audit_focus = idx; }
int   ocg_admin_n_audit_rowhits(void) { return g_n_audit_rowhits; }
ocg_rectf ocg_admin_audit_clear_actor(void) { return g_audit_clear_actor; }
ocg_rectf ocg_admin_audit_clear_action(void) { return g_audit_clear_action; }
char *ocg_admin_audit_actor_name(void) { return g_audit_actor_name; }
ocg_rectf ocg_admin_storage_refresh(void) { return g_storage_refresh; }
