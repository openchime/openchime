/* Members: the member list, a person's profile card, and the directory. */

#include "ocg/members.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/reactions.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "oca/directory.h"

typedef struct { ocg_rectf rm; uint64_t uid; } memrm;

static void draw_profile_card(ocg_gfx *rt, const oca_model *m, ocg_rectf reg);

static int   g_chrome_hover;          /* small chrome buttons (gear/compose/…): which one */

static uint64_t g_mem_hover;          /* member-pane row under the pointer (uid) */

static ocg_rectf g_prof_dm_btn;
static ocg_rectf g_prof_say_btn;   /* "Play" beside how the name is said (REQ-240) */

static ocg_rectf g_prof_files_btn;   /* View files: theirs, in the Files view */

static ocg_rectf g_prof_mute_btn;

static ocg_rectf g_prof_block_btn;

static ocg_prof_link g_prof_link[OCW_MAX_PROFILE_FIELDS];

static int g_n_prof_link;

static ocg_selfcard_btn g_selfcard_btn[8];

/* Your own card as others see it: without its own buttons, under a bar that
 * says so. On for the person whose card it was turned on in; any other card
 * ends it. */
static int g_prof_preview;
static uint64_t g_prof_drawn_uid;     /* whose card was drawn last */
static ocg_rectf g_prof_preview_btn, g_prof_preview_close;

static int g_n_selfcard_btn;

static int g_await_invite;      /* show the minted invite token once it arrives */
static int g_await_batch;       /* several invited: show the one result once all are answered */

/* How many may use a token (REQ-026), as the form's choice: one person, as an
 * invitation always was, or a link to pass around. A shared one makes members
 * only, so an invitation as admin is not asked. */
static const char g_invite_uses_opts[] =
    "One person|Up to 5 people|Up to 25 people|Anyone with the link, until it expires";

static const uint16_t g_invite_uses[] = { 1, 5, 25, 0 };

static ocg_rectf g_rp_back;

static ocg_rectf g_rp_close;

static ocg_memrows g_memrows[256];

static ocg_rectf g_mem_agents_label;   /* the members pane's AGENTS label, as last drawn; empty when none */

static int g_n_memrows;

static ocg_memgrprows g_memgrprows[32];

static int g_n_memgrprows;

static memrm g_memrm;

static float g_mem_scroll;

static float g_mem_max;

static int g_await_reset;       /* a reset asked for: show it once (AUTH.md §2) */

static char        g_dir_filter[OCG_MEMBERS_DIR_FILTER_CAP];     /* the People pane's search text (REQ-289) */

static ocg_rectf g_mem_addppl;

static ocg_rectf g_grp_plus;

void ocg_members_show_member_menu(ocg_window *hwnd, const oca_model *m, uint64_t uid, float cx, float cy) {
    if (oca_model_is_workspace_sender(m, uid)) return;   /* not a person: nothing to do to it */
    int self = (uid == m->user_id);
    uint8_t me = ocg_ui_self_role(m);
    ocg_menu_n_mi_set(0);
    OCG_MI_ITEM(2, "View profile");
    if (!self) OCG_MI_ITEM(1, "Message");
    if (!self) OCG_MI_ITEM(18, oca_model_is_muted_user(m, uid) ? "Unmute" : "Mute");
    if (!self) OCG_MI_ITEM(19, oca_model_is_blocked(m, uid) ? "Unblock" : "Block");
    /* Out of the open channel (REQ-309), as the pane's row offers -- or, for
     * someone a group keeps in, why not, as Leave does for yourself. */
    uint64_t chan = 0;
    {
        const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
        if (!self && c && c->kind != OCW_CHANNEL_KIND_DM && m->chanmem_channel == ocg_ui_sel())
            for (size_t i = 0; i < m->n_chanmem; i++)
                if (m->chanmem[i].user_id == uid) { chan = ocg_ui_sel(); break; }
        if (chan) {
            const oca_group_view *vg = oca_model_group(m, oca_model_via_group(m, chan, uid));
            OCG_MI_SEP();
            if (vg) {
                char sec[96];
                snprintf(sec, sizeof sec, "IN THROUGH @%.40s \xE2\x80\x94 CAN'T BE REMOVED ALONE", vg->handle);
                OCG_MI_SECTION(sec);
            } else {
                OCG_MI_ITEM_D(14, "Remove from channel");
            }
        }
    }
    int removed = 0;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == uid) { removed = m->users[i].disabled; break; }
    if (removed && me >= OCW_ROLE_ADMIN && !self) {
        /* Removed: the one thing to do is bring them back (REQ-033). */
        OCG_MI_SEP();
        OCG_MI_ITEM(17, "Bring back to the workspace");
    } else if (me >= OCW_ROLE_ADMIN && !self) {
        /* The role submenu is FLATTENED into a checked section: the custom
         * menu has no submenus, and "set role" is a three-way choice where showing
         * the current one is the useful part — a submenu hid it behind a hover. */
        OCG_MI_SEP();
        OCG_MI_SECTION("ROLE");
        uint8_t r = OCW_ROLE_MEMBER;
        for (size_t i = 0; i < m->n_users; i++)
            if (m->users[i].user_id == uid) { r = m->users[i].role; break; }
        char lbl[48];
        snprintf(lbl, sizeof lbl, "%sMember", r == OCW_ROLE_MEMBER ? "\xE2\x9C\x93 " : "    ");
        OCG_MI_ITEM(10, lbl);
        snprintf(lbl, sizeof lbl, "%sAdmin",  r == OCW_ROLE_ADMIN  ? "\xE2\x9C\x93 " : "    ");
        OCG_MI_ITEM(11, lbl);
        if (me >= OCW_ROLE_OWNER) {
            snprintf(lbl, sizeof lbl, "%sOwner", r == OCW_ROLE_OWNER ? "\xE2\x9C\x93 " : "    ");
            OCG_MI_ITEM(12, lbl);
        }
        OCG_MI_SEP();
        OCG_MI_ITEM(15, "Reset password\xE2\x80\xA6");
        OCG_MI_ITEM(16, "Reset password and two-step sign-in\xE2\x80\xA6");
        OCG_MI_ITEM_D(13, "Remove from workspace");
    }
    ocg_ui_menu_set(OCG_MENU_MEMBER); ocg_menu_headerblock_set(0); ocg_menu_hover_set(-1); ocg_menu_w_set(236);
    ocg_menu_target_set(uid); ocg_menu_target2_set(chan);
    ocg_menu_x_set(cx); ocg_menu_y_set(cy);
    {
        float h = 12; for (int i = 0; i < ocg_menu_n_mi(); i++) h += ocg_menu_item_h(ocg_menu_mi()[i].kind);
        ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
        float H = OCG_DIPF(rc.bottom), W = OCG_DIPF(rc.right);
        ocg_menu_fit(W - 16);
        if (ocg_menu_y() + h > H - 8) ocg_menu_y_set(H - 8 - h);
        if (ocg_menu_y() < 8) ocg_menu_y_set(8);
        if (ocg_menu_x() + ocg_menu_w() > W - 8) ocg_menu_x_set(W - 8 - ocg_menu_w());
    }
}

void ocg_members_member_menu_run(ocg_window *hwnd, int cmd) {
    (void)hwnd;
    uint64_t uid = ocg_menu_target();
    switch (cmd) {
    case 1:  ocg_dms_open_dm_go(uid); break;
    case 2:  ocg_members_profile_open(uid); break;
    case 10: oca_client_set_role(ocg_ui_client(), uid, OCW_ROLE_MEMBER); break;
    case 11: oca_client_set_role(ocg_ui_client(), uid, OCW_ROLE_ADMIN); break;
    case 12: oca_client_set_role(ocg_ui_client(), uid, OCW_ROLE_OWNER); break;
    case 13: oca_client_remove_user(ocg_ui_client(), uid); break;
    case 17:   /* back, with a reset to set their password (REQ-033) */
        g_await_reset = 1;
        oca_client_enable_user(ocg_ui_client(), uid);
        break;
    case 15: case 16:   /* a one-time reset for them, shown once it comes (AUTH.md §2) */
        g_await_reset = 1;
        oca_client_reset_credential(ocg_ui_client(), uid, cmd == 16);
        break;
    case 14: if (ocg_menu_target2()) oca_client_channel_kick(ocg_ui_client(), ocg_menu_target2(), uid); break;
    case 18: {   /* mute or unmute them, for me alone */
        const oca_model *m = ocg_ui_model();
        int on = !(m && oca_model_is_muted_user(m, uid));
        if (ocg_ui_client()) oca_client_set_user_mute(ocg_ui_client(), uid, on);
        ocg_feedback_confirm(on ? "Muted. Their messages stay folded away and no longer notify you." : "Unmuted.");
        break;
    }
    case 19: {   /* block or unblock them, for me alone */
        const oca_model *m = ocg_ui_model();
        int on = !(m && oca_model_is_blocked(m, uid));
        if (ocg_ui_client()) oca_client_set_block(ocg_ui_client(), uid, on);
        ocg_feedback_confirm(on ? "Blocked. They can't start a conversation with you, and you won't get their direct messages."
                      : "Unblocked.");
        break;
    }
    default: break;
    }
}

void ocg_members_invite_people(ocg_window *hwnd, uint8_t role) {
    const oca_model *m = ocg_ui_model();
    if (!ocg_ui_client() || !m) return;
    int by_addr = oca_model_offers_browser(m), by_token = oca_model_offers_local(m);
    int ask_uses = by_token && role == OCW_ROLE_MEMBER;
    if (!by_addr) {   /* passwords only: a token is the one kind of invite there is */
        uint16_t uses = 1;
        if (ask_uses) {
            ocg_text_field f[1] = { { OCG_FF_SELECT, "Who can use it", g_invite_uses_opts, "0" } };
            if (!ocg_modal_form_dialog(hwnd, "Invite people", f, 1)) return;
            uses = g_invite_uses[atoi(f[0].value) & 3];
        }
        oca_client_invite(ocg_ui_client(), role, NULL, uses);
        g_await_invite = 1;
        return;
    }
    const char *prov = oca_model_signin_provider(m);
    char hint[320];
    snprintf(hint, sizeof hint,
             "One or more addresses, separated by commas or new lines, up to 50. Each invitation is "
             "bound to its address, which must be able to sign in with %s.%s",
             prov[0] ? prov : "this workspace's sign-in provider",
             by_token ? " Leave it empty to make an invite token for a password "
                        "account instead." : "");
    ocg_text_field f[2] = { { OCG_FF_TEXT, "Email addresses", hint, "" },
                      { OCG_FF_SELECT, "Who can use a token", g_invite_uses_opts, "0" } };
    int n_addrs = 0;
    char (*addr_list)[256] = NULL;
    for (;;) {
        if (!ocg_modal_form_dialog(hwnd, role == OCW_ROLE_ADMIN ? "Invite people as admin" : "Invite people",
                         f, ask_uses ? 2 : 1)) return;
        {   /* checked as it will be sent: without the spaces a paste brings along */
            char *v = f[0].value, *b = v;
            while (*b == ' ' || *b == '\t') b++;
            size_t n = strlen(b);
            while (n && (b[n - 1] == ' ' || b[n - 1] == '\t' || b[n - 1] == '\r' || b[n - 1] == '\n')) n--;
            memmove(v, b, n);
            v[n] = '\0';
        }
        /* Several at once: each checked, a bad one named, at most 50. */
        static char addrs[OCA_INVITE_BATCH_MAX][256];
        char bad[96], badmsg[160];
        n_addrs = f[0].value[0] ? ocw_invite_addresses(f[0].value, addrs, OCA_INVITE_BATCH_MAX, bad, sizeof bad) : 0;
        if (n_addrs < 0) snprintf(badmsg, sizeof badmsg, "\u201c%.80s\u201d does not look like an email address.", bad);
        const char *why = (!f[0].value[0] && !by_token) ? "An email address is needed to invite someone here."
                        : n_addrs > OCA_INVITE_BATCH_MAX ? "Invite at most 50 people at a time."
                        : n_addrs < 0 ? badmsg : NULL;
        if (!why) { addr_list = addrs; break; }
        /* Said at the field, and the form asked again with what was typed: a
         * problem with a value belongs on the value (REQ-263). */
        f[0].hint = why;
        ocg_modal_form_err_field_set(0);
    }
    uint16_t uses = ask_uses ? g_invite_uses[atoi(f[1].value) & 3] : 1;
    if (n_addrs <= 1) {   /* one, or a token: as it always was */
        oca_client_invite(ocg_ui_client(), role, n_addrs == 1 ? addr_list[0] : f[0].value, uses);
        g_await_invite = 1;
        return;
    }
    /* Several: one INVITE_USER each, and one result once all are answered. */
    oca_model_invite_batch_begin((oca_model *)m, n_addrs);
    for (int i = 0; i < n_addrs; i++) oca_client_invite(ocg_ui_client(), role, addr_list[i], uses);
    g_await_batch = 1;
}

/* A channel just asked for: its name, the client asked, any channel of that
 * name already there (not it), and when, so a refusal is not waited on forever. */
static char        g_created_name[OCW_MAX_CHANNEL_NAME + 1];
static oca_client *g_created_cl;
static uint64_t    g_created_old, g_created_at, g_created_cid;
static const oca_channel_template *g_created_tpl;
/* A template's message on its way, to be pinned once it has its id. */
static oca_client *g_topin_cl;
static uint64_t    g_topin_cid, g_topin_at;
static const char *g_topin_body;

static const oca_channel *created_find(const oca_model *m) {
    for (size_t i = 0; m && i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind == OCW_CHANNEL_KIND && c->joined && c->channel_id != g_created_old &&
            !SDL_strcasecmp(c->name, g_created_name)) return c;
    }
    return NULL;
}

void ocg_members_await_created(const char *name, const oca_channel_template *tpl) {
    g_created_tpl = tpl;
    snprintf(g_created_name, sizeof g_created_name, "%s", name ? name : "");
    g_created_cl = ocg_ui_client();
    g_created_at = ocg_ui_now_ms();
    g_created_old = 0;
    const oca_channel *c = created_find(ocg_ui_model());
    if (c) g_created_old = c->channel_id;
}

/* A channel just made from a template: its message posted, its bookmarks added
 * and its posting limited at once; the message pinned when it is back with its
 * id. */
static void created_from(uint64_t cid, const oca_channel_template *t) {
    oca_client *cl = ocg_ui_client();
    oca_client_send(cl, cid, t->pinned);
    for (int i = 0; i < t->n_bookmarks; i++) oca_client_set_bookmark(cl, cid, 0, t->bookmarks[i].title, t->bookmarks[i].address, 0);
    if (t->managers_post) oca_client_update_channel(cl, cid, OCW_CHUP_POST_MANAGERS, "");
    g_topin_cl = cl; g_topin_cid = cid; g_topin_body = t->pinned; g_topin_at = ocg_ui_now_ms();
}

static void topin_tick(void) {
    if (!g_topin_cid) return;
    const oca_model *m = ocg_ui_model();
    if (g_topin_cl != ocg_ui_client() || ocg_ui_now_ms() - g_topin_at > 30000) { g_topin_cid = 0; return; }
    const oca_channel *c = m ? oca_model_channel((oca_model *)m, g_topin_cid) : NULL;
    for (size_t i = 0; c && i < c->n_msgs; i++) {
        const oca_msg *x = &c->msgs[i];
        if (x->author_id != m->user_id || !x->message_id || !x->body || strcmp(x->body, g_topin_body) != 0) continue;
        oca_client_pin(g_topin_cl, g_topin_cid, x->message_id, OCW_PIN_ADD);
        g_topin_cid = 0;
        return;
    }
}

void ocg_members_created_tick(ocg_window *hwnd) {
    topin_tick();
    if (!g_created_name[0]) return;
    if (g_created_cl != ocg_ui_client() || ocg_ui_now_ms() - g_created_at > 30000) { g_created_name[0] = '\0'; return; }
    if (ocg_ui_modal_open()) return;
    const oca_channel *c = created_find(ocg_ui_model());
    if (!c) return;
    g_created_name[0] = '\0';
    g_created_cid = c->channel_id;
    ocg_members_open(hwnd, g_created_cid, 1);
    if (g_created_tpl) created_from(g_created_cid, g_created_tpl);
    g_created_tpl = NULL;
    ocg_composer_tgt_quiet_set(1);   /* Add and Skip in sight until someone is asked for */
}

int ocg_members_add_skips(void) {
    return g_created_cid && ocg_composer_mem_mode() == OCG_MEM_ADDING && ocg_composer_mem_mode_cid() == g_created_cid;
}
int  ocg_members_await_batch(void) { return g_await_batch; }
void ocg_members_await_batch_set(int on) { g_await_batch = on; }

void ocg_members_dm_exists_tick(const oca_model *m) {
    static uint32_t seen;
    static const oca_model *of;
    if (of != m) { of = m; seen = m ? m->dm_exists_seq : 0; return; }
    if (!m || m->dm_exists_seq == seen) return;
    seen = m->dm_exists_seq;
    ocg_feedback_confirm("You already have a conversation with these people.");
    ocg_ui_view_set(OCG_VIEW_HOME);
    ocg_ui_select_channel(m->dm_exists);
    ocg_ui_invalidate();
}

void ocg_members_open(ocg_window *hwnd, uint64_t cid, int adding) {
    ocg_composer_tgt_quiet_set(0);
    if (cid != ocg_ui_sel()) ocg_ui_select_channel(cid);
    if (!ocg_ui_transcript_shell()) ocg_ui_view_set(OCG_VIEW_HOME);
    ocg_ui_rp_push(OCG_RP_MEMBERS);
    ocg_composer_mem_mode_set(adding ? OCG_MEM_ADDING : OCG_MEM_NORMAL, cid);
    ocg_composer_layout_composer(hwnd);
    /* The pane yields to the conversation in a narrow window; say so rather
     * than seem to do nothing. */
    ocg_irect rc; ocg_ui_client_rect(hwnd, &rc);
    if (ocg_ui_members_w(OCG_DIPF(rc.right)) <= 0)
        ocg_feedback_confirm("Widen the window to show the channel's members.");
}

/* The directory (CLIENT.md, "The directory"): People, Channels and Groups,
 * one search -- the top bar's, its text in g_dir_filter -- across all three,
 * and each tab's filters and sort, applied by the client core (oca/directory.h)
 * to what the client already holds. */
static int g_dir_tab;                     /* OCG_DIR_PEOPLE, _CHANNELS, _GROUPS */
static int g_dir_role = -1, g_dir_state, g_dir_title = -1, g_dir_tz = -1, g_dir_psort;
static int g_dir_vis, g_dir_member, g_dir_arch, g_dir_csort, g_dir_gsort;
static ocg_rectf g_dir_tabs[3];
static struct { ocg_rectf r; int which; } g_dir_btns[8];
static int g_n_dir_btns;
static struct { ocg_rectf r; uint64_t cid; } g_dir_chan_btns[64];
static int g_n_dir_chan_btns;

/* The distinct non-empty values of a person's field, in first-seen order:
 * what the title and time-zone filters step through. */
static int distinct_of(const oca_model *m, int tz, const char **out, int cap) {
    int n = 0;
    for (size_t i = 0; i < m->n_users && n < cap; i++) {
        const char *v = tz ? m->users[i].timezone : m->users[i].title;
        if (!v[0] || m->users[i].agent) continue;
        int dup = 0;
        for (int k = 0; k < n && !dup; k++) dup = !strcmp(out[k], v);
        if (!dup) out[n++] = v;
    }
    return n;
}

/* One filter or sort button, "Label: value"; clicking steps to the next value. */
static float dir_button(ocg_gfx *rt, float x, float y, const char *aid, const char *label, const char *value, int which) {
    char t[160];
    snprintf(t, sizeof t, "%s: %s", label, value);
    float w = ocg_draw_text_width(t, ocg_draw_meta()) + 24;
    ocg_rectf b = ocg_draw_rf(x, y, x + w, y + 26);
    if (ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, t, ocg_draw_meta(), b, OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    ocg_draw_control(aid, t, b);
    if (g_n_dir_btns < 8) { g_dir_btns[g_n_dir_btns].r = b; g_dir_btns[g_n_dir_btns].which = which; g_n_dir_btns++; }
    return w + 8;
}

enum { DB_ROLE = 1, DB_STATE, DB_TITLE, DB_TZ, DB_PSORT, DB_VIS, DB_MEMBER, DB_ARCH, DB_CSORT, DB_GSORT };

static void draw_people(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    const char *titles[32], *tzs[32];
    int nt = distinct_of(m, 0, titles, 32), nz = distinct_of(m, 1, tzs, 32);
    if (g_dir_title >= nt) g_dir_title = -1;
    if (g_dir_tz >= nz) g_dir_tz = -1;
    int admin = ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
    float x = body.left + 24, y = body.top;
    static const char *const ROLE[] = { "Any", "Owner", "Admin", "Member" };
    static const int ROLE_V[] = { -1, OCW_ROLE_OWNER, OCW_ROLE_ADMIN, OCW_ROLE_MEMBER };
    int ri = 0;
    for (int k = 0; k < 4; k++) if (ROLE_V[k] == g_dir_role) ri = k;
    x += dir_button(rt, x, y, "dir.people.role", "Role", ROLE[ri], DB_ROLE);
    if (admin) {
        static const char *const ST[] = { "Any", "Active", "Deactivated" };
        x += dir_button(rt, x, y, "dir.people.state", "Account", ST[g_dir_state], DB_STATE);
    }
    x += dir_button(rt, x, y, "dir.people.title", "Title", g_dir_title < 0 ? "Any" : titles[g_dir_title], DB_TITLE);
    x += dir_button(rt, x, y, "dir.people.tz", "Time zone", g_dir_tz < 0 ? "Any" : tzs[g_dir_tz], DB_TZ);
    dir_button(rt, x, y, "dir.people.sort", "Sort", g_dir_psort == OCA_DIR_BY_ACTIVE ? "Recently active" : "Name", DB_PSORT);
    body.top += 38;

    oca_dir_people f = { g_dir_role, admin ? g_dir_state : OCA_DIR_ACTIVE, g_dir_title < 0 ? NULL : titles[g_dir_title],
                         g_dir_tz < 0 ? NULL : tzs[g_dir_tz], g_dir_filter, g_dir_psort };
    static size_t ix[4096];
    size_t shown = oca_dir_filter_people(m, &f, ix, sizeof ix / sizeof ix[0]);
    const float ROWH2 = OCG_UIS(56.0f);
    if (!shown) {
        ocg_draw_text(rt, g_dir_filter[0] ? "Nobody by that name." : "Nobody matches these filters.",
                  ocg_draw_meta(), ocg_draw_rf(body.left + 24, body.top + 8, body.right - 24, body.top + 30),
                  OCG_COL_FAINT);
        return;
    }
    ocg_draw_ovl_use(OCG_OVL_LATER);
    y = ocg_draw_ovl_begin(rt, body, (float)shown * ROWH2 + 16);
    for (size_t k = 0; k < shown; k++) {
        const oca_member *u = &m->users[ix[k]];
        if (y + ROWH2 < body.top) { y += ROWH2; continue; }
        if (y > body.bottom) break;
        ocg_rectf row = ocg_draw_rf(body.left + 16, y, body.right - 16, y + ROWH2 - 4);
        if (ocg_activity_listrow_hover() == u->user_id) ocg_draw_fill_round(rt, row, OCG_R_CONTROL, OCG_COL_HOVER);

        ocg_rectf uav = ocg_draw_rf(row.left + 12, y + 10, row.left + 44, y + 42);
        ocg_draw_user_avatar(rt, m, u->user_id, u->name[0] ? u->name : "?", uav, ocg_draw_ui());
        ocg_draw_avatar_presence(rt, uav,
                             oca_model_presence_of(m, u->user_id), OCG_COL_BASE,
                             oca_model_dnd_of(m, u->user_id));
        /* Title, or the custom status when there is one — Slack shows the status
         * in its place, because it is the more current of the two. */
        char sub[320];
        if (u->disabled) snprintf(sub, sizeof sub, "Removed \xE2\x80\x94 right-click to bring them back");
        else if (oca_model_ooo_active(m, u->user_id, ocg_ui_wall_ms())) {
            /* Out of office, with the custom status beside it, not in its
             * place: the two are separate, and both are said (REQ-122). */
            char ol[96];
            oca_model_ooo_label(u, ol, sizeof ol);
            if (u->status_text[0] || u->status_emoji[0])
                snprintf(sub, sizeof sub, "%s  \xC2\xB7  %s%s%s", ol, u->status_emoji,
                         u->status_emoji[0] && u->status_text[0] ? "  " : "", u->status_text);
            else snprintf(sub, sizeof sub, "%s", ol);
        }
        else if (u->status_text[0])
            snprintf(sub, sizeof sub, "%s%s%s", u->status_emoji,
                     u->status_emoji[0] ? "  " : "", u->status_text);
        else snprintf(sub, sizeof sub, "%s", u->title);
        /* With nothing underneath it the name CENTRES on the avatar; two lines
         * sit either side of it. A name pinned to the top of a 56px row with an
         * empty half beneath reads as a missing ocg_field rather than as a person
         * who has not set one. */
        float ny = sub[0] ? y + 8 : y + 16;
        ocg_draw_text(rt, u->name[0] ? u->name : "user", ocg_draw_ui_b(),
                  ocg_draw_rf(row.left + 56, ny, row.right - OCG_UIS(200), ny + 20), OCG_COL_TEXT);
        if (sub[0])
            ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(row.left + 56, y + 27, row.right - OCG_UIS(200), y + 47),
                      OCG_COL_MUTED);

        if (u->timezone[0]) {
            ocg_draw_meta()->align = ST_ALIGN_RIGHT;
            ocg_draw_text(rt, u->timezone, ocg_draw_meta(), ocg_draw_rf(row.right - OCG_UIS(190), y + 18, row.right - OCG_UIS(16), y + 38),
                      OCG_COL_FAINT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        }
        if (ocg_activity_n_listrows() < OCG_ACTIVITY_LISTROWS_MAX) {
            ocg_activity_listrows()[ocg_activity_n_listrows()].row = row;
            ocg_activity_listrows()[ocg_activity_n_listrows()].act = ocg_draw_rf(0, 0, 0, 0);
            ocg_activity_listrows()[ocg_activity_n_listrows()].mid = u->user_id;
            ocg_activity_listrows()[ocg_activity_n_listrows()].cid = 0;
            ocg_activity_n_listrows_set(ocg_activity_n_listrows() + 1);
        }
        {
            char aid[48];
            snprintf(aid, sizeof aid, "dir.person.%llu", (unsigned long long)u->user_id);
            ocg_draw_control(aid, u->name[0] ? u->name : "user", row);
        }
        y += ROWH2;
    }
    ocg_draw_ovl_end(rt, body);
}

static void draw_channels(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    float x = body.left + 24, y = body.top;
    static const char *const VIS[] = { "Any", "Public", "Private, you're in" };
    static const char *const MEM[] = { "Any", "Member", "Not a member" };
    static const char *const ARC[] = { "Not archived", "Archived", "Either" };
    static const char *const SRT[] = { "Name", "Latest activity", "Members" };
    x += dir_button(rt, x, y, "dir.channels.vis", "Visibility", VIS[g_dir_vis], DB_VIS);
    x += dir_button(rt, x, y, "dir.channels.member", "Membership", MEM[g_dir_member], DB_MEMBER);
    x += dir_button(rt, x, y, "dir.channels.archived", "Archived", ARC[g_dir_arch], DB_ARCH);
    dir_button(rt, x, y, "dir.channels.sort", "Sort", SRT[g_dir_csort], DB_CSORT);
    body.top += 38;
    oca_dir_channels f = { g_dir_vis, g_dir_member, g_dir_arch, g_dir_filter, g_dir_csort };
    static uint64_t ids[1024];
    size_t n = oca_dir_filter_channels(m, &f, ids, sizeof ids / sizeof ids[0]);
    if (!n) {
        ocg_draw_text(rt, "No channel matches these filters.", ocg_draw_meta(),
                      ocg_draw_rf(body.left + 24, body.top + 8, body.right - 24, body.top + 30), OCG_COL_FAINT);
        return;
    }
    float rowh = OCG_UIS(54.0f);
    ocg_draw_ovl_use(OCG_OVL_BROWSE);
    y = ocg_draw_ovl_begin(rt, body, (float)n * rowh + 12);
    for (size_t i = 0; i < n; i++) {
        const oca_channel *c = oca_model_channel((oca_model *)m, ids[i]);
        if (!c) continue;
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        char nm[128], sub[256];
        snprintf(nm, sizeof nm, "%s%s%s", c->is_public ? "#" : "\xF0\x9F\x94\x92 ", c->name ? c->name : "channel",
                 c->archived ? "  (archived)" : "");
        snprintf(sub, sizeof sub, "%u member%s%s%s", (unsigned)c->member_count, c->member_count == 1 ? "" : "s",
                 c->topic && c->topic[0] ? " \xC2\xB7 " : "", c->topic && c->topic[0] ? c->topic : "");
        ocg_draw_text(rt, nm, ocg_draw_ui_b(), ocg_draw_rf(body.left + 24, y + 6, body.right - 130, y + 26), OCG_COL_TEXT);
        ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(body.left + 24, y + 26, body.right - 130, y + 46), OCG_COL_FAINT);
        {
            char aid[48];
            snprintf(aid, sizeof aid, "dir.channel.%llu", (unsigned long long)c->channel_id);
            char an[400];
            snprintf(an, sizeof an, "%s, %s", nm, sub);
            ocg_draw_control(aid, an, ocg_draw_rf(body.left + 24, y + 6, body.right - 130, y + 46));
        }
        ocg_rectf b = ocg_draw_rf(body.right - 110, y + 12, body.right - 24, y + 40);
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
        {
            char aid[48], bn[160];
            snprintf(aid, sizeof aid, "dir.channel.%llu.open", (unsigned long long)c->channel_id);
            snprintf(bn, sizeof bn, "%s %s", c->joined ? "Open" : "Join", nm);
            ocg_draw_control(aid, bn, b);
        }
        if (g_n_dir_chan_btns < 64) { g_dir_chan_btns[g_n_dir_chan_btns].r = b; g_dir_chan_btns[g_n_dir_chan_btns].cid = c->channel_id; g_n_dir_chan_btns++; }
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 24, y + rowh - 1, body.right - 24, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

static void draw_groups(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    dir_button(rt, body.left + 24, body.top, "dir.groups.sort", "Sort", g_dir_gsort == OCA_DIR_BY_MEMBERS ? "Size" : "Name", DB_GSORT);
    body.top += 38;
    static size_t ix[512];
    size_t n = oca_dir_filter_groups(m, g_dir_filter, g_dir_gsort, ix, sizeof ix / sizeof ix[0]);
    if (!n) {
        ocg_draw_text(rt, "No group matches.", ocg_draw_meta(),
                      ocg_draw_rf(body.left + 24, body.top + 8, body.right - 24, body.top + 30), OCG_COL_FAINT);
        return;
    }
    float rowh = OCG_UIS(48.0f);
    ocg_draw_ovl_use(OCG_OVL_GROUPS);
    float y = ocg_draw_ovl_begin(rt, body, (float)n * rowh + 12);
    for (size_t i = 0; i < n; i++) {
        const oca_group_view *g = m->groups[ix[i]];
        if (y + rowh < body.top) { y += rowh; continue; }
        if (y > body.bottom) break;
        char nm[160], sub[96];
        snprintf(nm, sizeof nm, "@%s", g->handle);
        snprintf(sub, sizeof sub, "%s \xC2\xB7 %u member%s", g->name, (unsigned)g->n_members, g->n_members == 1 ? "" : "s");
        ocg_draw_text(rt, nm, ocg_draw_ui_b(), ocg_draw_rf(body.left + 24, y + 4, body.right - 24, y + 24), OCG_COL_TEXT);
        ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(body.left + 24, y + 24, body.right - 24, y + 42), OCG_COL_FAINT);
        char aid[48], an[300];
        snprintf(aid, sizeof aid, "dir.group.%llu", (unsigned long long)g->id);
        snprintf(an, sizeof an, "%s, %s", nm, sub);
        ocg_draw_control(aid, an, ocg_draw_rf(body.left + 24, y + 4, body.right - 24, y + 42));
        y += rowh;
    }
    ocg_draw_ovl_end(rt, body);
}

void ocg_members_draw_directory(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    ocg_rectf body = ocg_msgtext_view_header(rt, reg, "Directory",
                                   "Everyone, every channel and every group in this workspace.");
    ocg_activity_n_listrows_set(0);
    g_n_dir_btns = 0;
    g_n_dir_chan_btns = 0;
    /* The tabs. */
    static const char *const TAB[3] = { "People", "Channels", "Groups" };
    static const char *const TID[3] = { "dir.tab.people", "dir.tab.channels", "dir.tab.groups" };
    float x = body.left + 24;
    for (int t = 0; t < 3; t++) {
        float w = ocg_draw_text_width(TAB[t], ocg_draw_ui()) + 28;
        g_dir_tabs[t] = ocg_draw_rf(x, body.top + 4, x + w, body.top + 34);
        if (t == g_dir_tab) ocg_draw_fill(rt, ocg_draw_rf(g_dir_tabs[t].left, g_dir_tabs[t].bottom - 2, g_dir_tabs[t].right, g_dir_tabs[t].bottom), OCG_COL_ACCENT);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, TAB[t], t == g_dir_tab ? ocg_draw_ui_b() : ocg_draw_ui(), g_dir_tabs[t],
                      t == g_dir_tab ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        char an[48];
        snprintf(an, sizeof an, "%s%s", TAB[t], t == g_dir_tab ? ", selected" : "");
        ocg_draw_control(TID[t], an, g_dir_tabs[t]);
        x = g_dir_tabs[t].right + 6;
    }
    ocg_draw_fill(rt, ocg_draw_rf(body.left + 24, body.top + 34, body.right - 24, body.top + 35), OCG_COL_BORDER);
    body.top += 46;
    if (g_dir_tab == OCG_DIR_CHANNELS) draw_channels(rt, m, body);
    else if (g_dir_tab == OCG_DIR_GROUPS) draw_groups(rt, m, body);
    else draw_people(rt, m, body);
}

void ocg_members_dir_tab_set(int tab) { g_dir_tab = tab >= 0 && tab <= OCG_DIR_GROUPS ? tab : OCG_DIR_PEOPLE; }
int  ocg_members_dir_tab(void) { return g_dir_tab; }

int ocg_members_dir_click(ocg_window *hwnd, float x, float y) {
    for (int t = 0; t < 3; t++)
        if (ocg_draw_in_rect(g_dir_tabs[t], x, y)) { g_dir_tab = t; ocg_ui_invalidate(); return 1; }
    const oca_model *m = ocg_ui_model();
    for (int i = 0; m && i < g_n_dir_btns; i++) {
        if (!ocg_draw_in_rect(g_dir_btns[i].r, x, y)) continue;
        const char *vals[32];
        switch (g_dir_btns[i].which) {
        case DB_ROLE: {
            static const int ROLE_V[] = { -1, OCW_ROLE_OWNER, OCW_ROLE_ADMIN, OCW_ROLE_MEMBER };
            int k = 0;
            for (int q = 0; q < 4; q++) if (ROLE_V[q] == g_dir_role) k = q;
            g_dir_role = ROLE_V[(k + 1) % 4];
            break; }
        case DB_STATE: g_dir_state = (g_dir_state + 1) % 3; break;
        case DB_TITLE: { int n = distinct_of(m, 0, vals, 32); g_dir_title = g_dir_title + 1 >= n ? -1 : g_dir_title + 1; break; }
        case DB_TZ:    { int n = distinct_of(m, 1, vals, 32); g_dir_tz = g_dir_tz + 1 >= n ? -1 : g_dir_tz + 1; break; }
        case DB_PSORT: g_dir_psort = g_dir_psort == OCA_DIR_BY_ACTIVE ? OCA_DIR_BY_NAME : OCA_DIR_BY_ACTIVE; break;
        case DB_VIS:    g_dir_vis = (g_dir_vis + 1) % 3; break;
        case DB_MEMBER: g_dir_member = (g_dir_member + 1) % 3; break;
        case DB_ARCH:   g_dir_arch = (g_dir_arch + 1) % 3; break;
        case DB_CSORT:  g_dir_csort = (g_dir_csort + 1) % 3; break;
        case DB_GSORT:  g_dir_gsort = g_dir_gsort == OCA_DIR_BY_MEMBERS ? OCA_DIR_BY_NAME : OCA_DIR_BY_MEMBERS; break;
        default: break;
        }
        ocg_ui_invalidate();
        return 1;
    }
    for (int i = 0; m && i < g_n_dir_chan_btns; i++) {
        if (!ocg_draw_in_rect(g_dir_chan_btns[i].r, x, y)) continue;
        uint64_t cid = g_dir_chan_btns[i].cid;
        const oca_channel *c = oca_model_channel((oca_model *)m, cid);
        if (c && !c->joined) {
            oca_client_join_channel(ocg_ui_client(), cid);   /* join and stay: the directory is for browsing */
        } else {
            ocg_ui_view_set(OCG_VIEW_HOME);
            ocg_ui_select_channel(cid);
            ocg_composer_layout_composer(hwnd);
        }
        return 1;
    }
    return 0;
}

void ocg_members_profile_close(void) {
    if (ocg_ui_rp_mode() == OCG_RP_PROFILE) ocg_ui_rp_pop();
    ocg_ui_profile_uid_set(0);
}

int ocg_members_profile_open(uint64_t uid) {
    const oca_model *m = ocg_ui_model();
    /* The workspace's own sender is not a person: it has no card. */
    if (m && oca_model_is_workspace_sender(m, uid)) return 0;
    const char *nm = (m && uid) ? oca_model_user_name((oca_model *)m, uid) : NULL;
    if (!nm || !nm[0]) {
        ocg_feedback_failed("That person is not in this workspace.");
        return 0;
    }
    ocg_ui_profile_uid_set(uid);
    ocg_ui_rp_push(OCG_RP_PROFILE);
    /* The phone number and the workspace's own fields ride only the whole
     * profile, so the card asks for it; they appear when it lands. */
    if (ocg_ui_client()) oca_client_get_profile(ocg_ui_client(), uid);
    return 1;
}

void ocg_members_mem_hits_clear(void) {
    g_n_memrows = 0;
    g_n_memgrprows = 0;
    g_memrm.rm = g_grp_plus = g_mem_addppl = ocg_draw_rf(0, 0, 0, 0);
    ocg_composer_mem_pick_add_set(ocg_draw_rf(0, 0, 0, 0)); ocg_composer_mem_pick_cancel_set(ocg_draw_rf(0, 0, 0, 0));
    g_mem_agents_label = ocg_draw_rf(0, 0, 0, 0);
    g_memrm.uid = 0;
}

void ocg_members_draw_members(ocg_gfx *rt, const oca_model *m, float W, float H) {
    float x0 = W - OCG_MEMBERS_W;
    ocg_draw_fill(rt, ocg_draw_rf(x0, 0, W, H), OCG_COL_SIDEBAR);
    ocg_draw_fill(rt, ocg_draw_rf(x0, 0, x0 + 1, H), OCG_COL_BORDER);

    /* One header for every mode: a title, a back arrow when there is somewhere
     * to go back to, and a close. Without the back arrow, opening a person's
     * card stranded you — the list you came from was gone. */
    /* A summary is of the conversation it was asked in, only while you are in
     * it (as Slack's are). */
    if (m->summary_open && m->summary_channel != ocg_ui_sel() && ocg_ui_client()) {
        if (ocg_ui_rp_mode() == OCG_RP_SUMMARY) ocg_ui_rp_pop();
        else oca_client_close_summary(ocg_ui_client());
    }
    if (ocg_ui_rp_mode() == OCG_RP_SUMMARY && !m->summary_open) ocg_ui_rp_pop();
    ocg_summary_n_sumhits_set(0);
    const char *title = ocg_ui_rp_mode() == OCG_RP_PROFILE  ? "PROFILE"
                      : ocg_ui_rp_mode() == OCG_RP_REACTORS ? "REACTIONS"
                      : ocg_ui_rp_mode() == OCG_RP_VOTERS   ? "VOTES"
                      : ocg_ui_rp_mode() == OCG_RP_SUMMARY  ? "SUMMARY" : "MEMBERS";
    g_rp_back = ocg_ui_rp_mode() == OCG_RP_MEMBERS ? ocg_draw_rf(0, 0, 0, 0) : ocg_draw_rf(x0 + 8, 8, x0 + 30, 30);
    if (ocg_ui_rp_mode() != OCG_RP_MEMBERS) {
        if (g_chrome_hover == 5) ocg_draw_fill_round(rt, g_rp_back, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "\xE2\x80\xB9", ocg_draw_ui(), g_rp_back,
                  g_chrome_hover == 5 ? OCG_COL_TEXT : OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
    }
    const oca_channel *mch = oca_model_channel((oca_model *)m, ocg_ui_sel());
    int named = mch && mch->kind != OCW_CHANNEL_KIND_DM;
    /* Members mode in a channel that takes people: Add person and Add group sit
     * in this row, left of the close, so what changes the list is beside its
     * title. A DM's are added from its header and menu, and the other modes are
     * about something else. */
    int head_btns = ocg_ui_rp_mode() == OCG_RP_MEMBERS && named;
    g_rp_close = ocg_draw_rf(W - 30, 8, W - 8, 30);
    float hb = OCG_UIS(22), hcy = (g_rp_close.top + g_rp_close.bottom) / 2;
    ocg_rectf grp_btn = ocg_draw_rf(g_rp_close.left - 4 - hb, hcy - hb / 2, g_rp_close.left - 4, hcy + hb / 2);
    ocg_rectf ppl_btn = ocg_draw_rf(grp_btn.left - 4 - hb, hcy - hb / 2, grp_btn.left - 4, hcy + hb / 2);
    ocg_draw_text(rt, title, ocg_draw_meta(),
              ocg_draw_rf(x0 + (ocg_ui_rp_mode() == OCG_RP_MEMBERS ? 16 : 34), 10,
                 head_btns ? ppl_btn.left - 4 : W - 34, 34), OCG_COL_FAINT);
    /* Hover on the pane's close — ocg_draw_pane_header's X already has one; this one
     * lacked it only because the context pane draws its own header. */
    if (g_chrome_hover == 4) ocg_draw_fill_round(rt, g_rp_close, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, "\xC3\x97", ocg_draw_meta(), g_rp_close,
              g_chrome_hover == 4 ? OCG_COL_TEXT : OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;

    /* The card is for someone this workspace knows, or it is not drawn: the
     * same rule ocg_members_profile_open enforces at the door, held here too so no path
     * that sets the pane can draw a person who does not exist. */
    if (ocg_ui_rp_mode() == OCG_RP_PROFILE) {
        const char *pn = ocg_ui_profile_uid() ? oca_model_user_name((oca_model *)m, ocg_ui_profile_uid()) : NULL;
        if (!pn || !pn[0]) ocg_ui_rp_pop();
    }
    if (ocg_ui_rp_mode() == OCG_RP_PROFILE)  { ocg_members_mem_hits_clear(); draw_profile_card(rt, m, ocg_draw_rf(x0, 40, W, H)); return; }
    if (ocg_ui_rp_mode() == OCG_RP_REACTORS) { ocg_members_mem_hits_clear(); ocg_reactions_draw_reactors_list(rt, m, ocg_draw_rf(x0, 40, W, H)); return; }
    if (ocg_ui_rp_mode() == OCG_RP_VOTERS)   { ocg_members_mem_hits_clear(); ocg_thread_draw_voters_list(rt, m, ocg_draw_rf(x0, 40, W, H)); return; }
    if (ocg_ui_rp_mode() == OCG_RP_SUMMARY)  { ocg_members_mem_hits_clear(); ocg_summary_draw_summary_pane(rt, m, ocg_draw_rf(x0, 40, W, H)); return; }

    float y = 40;
    ocg_members_mem_hits_clear();
    if (head_btns) {
        g_mem_addppl = ppl_btn;
        g_grp_plus = grp_btn;
        ocg_draw_mem_head_button(rt, g_mem_addppl, OCP_ICON_PERSON_ADD);
        ocg_draw_mem_head_button(rt, g_grp_plus, OCP_ICON_GROUP_ADD);
    }
    /* This channel's members (REQ-031) — NOT the tenant roster, which is what
     * this pane used to list. With two users the two are the same set, which is
     * exactly why the bug survived: in any real workspace it showed people who
     * cannot read the channel they were listed beside. */
    if (m->chanmem_channel != ocg_ui_sel() || m->chanmem_loading) {
        ocg_draw_text(rt, m->chanmem_loading ? "Loading\u2026" : "", ocg_draw_meta(),
                  ocg_draw_rf(x0 + 16, 44, W - 12, 68), OCG_COL_FAINT);
        return;
    }
    /* Scroll first, so the rows below know where they are. The offset is clamped
     * to the content every paint rather than when the wheel turns: the roster
     * arrives after the pane opens and shrinks when somebody leaves, and a clamp
     * that only ran on the wheel would leave the pane scrolled past its end with
     * nothing in it. */
    /* One list under the pane's one heading: the channel's groups (REQ-309)
     * first, one row each with its own Remove, then its people, those a group
     * brings marked. No subheadings -- a group row and a person row already look
     * different -- and a rule between the two parts when there are groups. Every
     * action is beside what it acts on: Add person and Add group are in the
     * heading row; a person's Remove is on their row. */
    uint16_t n_cg = mch ? mch->n_groups : 0;
    /* A mode is the channel's it was started for, and adding is the picker's
     * while the picker is the channel's: New message taking it back ends it. */
    int takes = named || oca_model_dm_room(m, mch) > 0;
    if (ocg_composer_mem_mode() && (ocg_composer_mem_mode_cid() != ocg_ui_sel() || !takes ||
                       (ocg_composer_mem_mode() == OCG_MEM_ADDING && ocg_composer_tgt_host() != OCG_TGT_HOST_CHANNEL)))
        ocg_composer_mem_mode_set(OCG_MEM_NORMAL, 0);
    float top = 40, pick_bottom = 0;
    /* Adding: the people picker (REQ-229), the full width of the pane, with Add
     * (dimmed until someone is chosen) and Cancel under it. Its list floats over
     * the roster, so it is drawn after it. */
    if (takes && ocg_composer_mem_mode() == OCG_MEM_ADDING) {
        float bw = (W - x0 - 40) / 2;
        float ph = ocg_composer_tgt_draw(rt, ocg_draw_rf(x0 + 16, top + 4, W - 16, top + 4 + OCG_UIS(38)), ocg_composer_chan_pick_focus());
        pick_bottom = top + 4 + ph;
        ocg_composer_mem_pick_add_set(ocg_draw_rf(x0 + 16, pick_bottom + 6, x0 + 16 + bw, pick_bottom + 32));
        ocg_draw_mem_button(rt, ocg_composer_mem_pick_add(), "Add", 0, ocg_composer_tgt_n_chosen() == 0);
        ocg_composer_mem_pick_cancel_set(ocg_draw_rf(x0 + 24 + bw, pick_bottom + 6, x0 + 24 + 2 * bw, pick_bottom + 32));
        ocg_draw_mem_button(rt, ocg_composer_mem_pick_cancel(), ocg_members_add_skips() ? "Skip" : "Cancel", 0, 0);
        top = pick_bottom + 38;
    }
    /* The rule between groups and people: a gap above and below a 1px line,
     * and no space at all when there are no groups. */
    float div_gap = OCG_UIS(8), div_h = n_cg > 0 ? 2 * div_gap + 1 : 0;
    /* A channel's agents are a group of their own, below its people, under a
     * label (docs/details/MCP.md §7): who can read the channel through a token
     * is plain at a glance. */
    size_t n_agents = 0;
    for (size_t i = 0; i < m->n_chanmem; i++) if (oca_model_user_is_agent(m, m->chanmem[i].user_id)) n_agents++;
    float agents_h = n_agents ? OCG_ROW_H : 0;
    y = top;
    float view = H - top;
    float content = (float)(m->n_chanmem + n_cg) * OCG_ROW_H + div_h + agents_h;
    g_mem_max = content > view ? content - view : 0;
    if (g_mem_scroll > g_mem_max) g_mem_scroll = g_mem_max;
    if (g_mem_scroll < 0) g_mem_scroll = 0;
    y -= g_mem_scroll;
    /* Clipped to the body, so a row scrolled half under the header is cut off by
     * it rather than drawn over it. */
    ocg_gfx_clip_push(rt, ocg_draw_gr(ocg_draw_rf(x0, top, W, H)));
    for (uint16_t gi = 0; gi < n_cg; gi++) {
        const oca_group_view *cgv = oca_model_group(m, mch->groups[gi]);
        if (cgv && y + OCG_ROW_H > top && y < H) {
            ocg_draw_lucide(rt, OCP_ICON_USER, ocg_draw_rf(x0 + 16, y + OCG_ROW_H / 2 - 7, x0 + 30, y + OCG_ROW_H / 2 + 7), OCG_COL_MUTED);
            /* Remove at the row's end, the count to its left. */
            ocg_rectf rm = ocg_draw_rf(W - 76, y + 4, W - 14, y + OCG_ROW_H - 4);
            char gl[96];
            snprintf(gl, sizeof gl, "@%s", cgv->handle);
            ocg_draw_text(rt, gl, ocg_draw_ui(), ocg_draw_rf(x0 + 34, y, rm.left - 4, y + OCG_ROW_H), OCG_COL_TEXT);
            char gn[32];
            snprintf(gn, sizeof gn, "%u %s", (unsigned)cgv->n_members, cgv->n_members == 1 ? "person" : "people");
            ocg_draw_meta()->align = ST_ALIGN_RIGHT;
            ocg_draw_text(rt, gn, ocg_draw_meta(), ocg_draw_rf(x0 + 34, y, rm.left - 6, y + OCG_ROW_H), OCG_COL_FAINT);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            ocg_draw_mem_button(rt, rm, "Remove", 1, 0);
            if (g_n_memgrprows < (int)(sizeof g_memgrprows / sizeof g_memgrprows[0])) {
                g_memgrprows[g_n_memgrprows].r = ocg_draw_rf(x0, y < top ? top : y, W, y + OCG_ROW_H);
                g_memgrprows[g_n_memgrprows].rm = y < top ? ocg_draw_rf(0, 0, 0, 0) : rm;
                g_memgrprows[g_n_memgrprows].gid = cgv->id;
                g_n_memgrprows++;
                if (y >= top) {
                    char aid[48], nm[120];
                    snprintf(aid, sizeof aid, "members.group.%llu.remove", (unsigned long long)cgv->id);
                    snprintf(nm, sizeof nm, "Remove @%s from the channel", cgv->handle);
                    ocg_draw_control(aid, nm, rm);
                }
            }
        }
        y += OCG_ROW_H;
    }
    if (div_h > 0) {
        float ly = y + div_gap;
        if (ly >= top && ly < H) ocg_draw_fill(rt, ocg_draw_rf(x0 + 16, ly, W - 14, ly + 1), OCG_COL_BORDER);
        y += div_h;
    }
    g_mem_agents_label = ocg_draw_rf(0, 0, 0, 0);
    for (int pass = 0; pass < 2; pass++)
    for (size_t i = 0; i < m->n_chanmem; i++) {
        const oca_chan_member *cm = &m->chanmem[i];
        int cm_agent = oca_model_user_is_agent(m, cm->user_id);
        if (cm_agent != pass) continue;
        if (pass == 1 && g_mem_agents_label.right <= g_mem_agents_label.left) {
            /* The agents' label, once, above the first of them. */
            g_mem_agents_label = ocg_draw_rf(x0 + 16, y, W - 14, y + OCG_ROW_H);
            if (y + OCG_ROW_H > top && y < H) ocg_draw_text(rt, "AGENTS", ocg_draw_meta(), ocg_draw_rf(x0 + 16, y + 6, W - 14, y + OCG_ROW_H), OCG_COL_FAINT);
            y += OCG_ROW_H;
        }
        if (y > H) break;
        if (y + OCG_ROW_H <= top) { y += OCG_ROW_H; continue; }   /* scrolled above the header */
        const char *nm = oca_model_user_name((oca_model *)m, cm->user_id);
        /* A member row opens the profile — say so on the way in, as every other
         * clickable row in the app does. */
        int lit = (g_mem_hover && cm->user_id == g_mem_hover) || ocg_menu_about(OCG_MENU_MEMBER, cm->user_id);
        if (lit)
            ocg_draw_fill_round(rt, ocg_draw_rf(x0 + 4, y + 1, W - 4, y + OCG_ROW_H - 1), OCG_R_CONTROL, OCG_COL_HOVER);
        /* The primitive rather than the composite: this row has no avatar, so
         * the dot is chrome in its own right and has no tile to be sized by. */
        if (!cm_agent)
            ocg_draw_presence_dot_dnd(rt, x0 + 22, y + OCG_ROW_H / 2, 4.5f,
                                  oca_model_presence_of(m, cm->user_id),
                                  lit ? OCG_COL_HOVER : OCG_COL_SIDEBAR,
                                  oca_model_dnd_of(m, cm->user_id), 2.0f);
        const char *disp = (nm && nm[0]) ? nm : "user";
        ocg_draw_text(rt, disp, ocg_draw_ui(), ocg_draw_rf(x0 + 34, y, W - 14, y + OCG_ROW_H), OCG_COL_TEXT);
        if (cm_agent) ocg_draw_agent_tag(rt, x0 + 34 + ocg_draw_text_width(disp, ocg_draw_ui()) + 6, ocg_draw_rf(x0 + 34, y, W - 76, y + OCG_ROW_H));
        /* Role glyph INLINE, immediately after the name — not in a column of its
         * own. Almost nobody is an owner or an admin, so a reserved column spends
         * horizontal space on every row to serve the rare one, in a pane only
         * 220px wide. Owner gets a crown, admin a shield, member nothing: a
         * marker on every row is noise, and "member" is the default that needs no
         * saying. The glyph is an at-a-glance hint; the profile pane
         * remains the answer, in words. */
        if (cm->role >= OCW_ROLE_ADMIN) {
            float gx = x0 + 34 + ocg_draw_text_width(disp, ocg_draw_ui()) + 6;
            if (gx + 14 < W - 14)          /* skip it rather than collide with a long name */
                ocg_draw_lucide(rt, cm->role == OCW_ROLE_OWNER ? OCP_ICON_CROWN : OCP_ICON_SHIELD,
                            ocg_draw_rf(gx, y + OCG_ROW_H / 2 - 7, gx + 14, y + OCG_ROW_H / 2 + 7), OCG_COL_FAINT);
        }
        /* A custom status (REQ-241) sits after the name and role, dimmed —
         * it is what somebody is DOING, so it must not compete with who they are.
         * An expired one never arrives: the daemon suppresses it on read, so this
         * needs no clock of its own. */
        {
            const oca_member *mu = NULL;
            for (size_t k = 0; k < m->n_users; k++)
                if (m->users[k].user_id == cm->user_id) { mu = &m->users[k]; break; }
            /* Out of office (REQ-122) comes first: it says who will not answer. */
            char oo[96] = "";
            if (mu && oca_model_ooo_active(m, mu->user_id, ocg_ui_wall_ms())) oca_model_ooo_label(mu, oo, sizeof oo);
            if (mu && !cm_agent && (mu->status_emoji[0] || mu->status_text[0] || oo[0])) {
                float sx = x0 + 34 + ocg_draw_text_width(disp, ocg_draw_ui()) + 8;
                if (cm->role >= OCW_ROLE_ADMIN) sx += 18;
                char st[220];
                snprintf(st, sizeof st, "%s%s%s%s%s", oo, oo[0] && (mu->status_emoji[0] || mu->status_text[0]) ? " \xC2\xB7 " : "",
                         mu->status_emoji,
                         mu->status_emoji[0] && mu->status_text[0] ? " " : "",
                         mu->status_text);
                if (sx + 20 < W - 14)
                    ocg_draw_text(rt, st, ocg_draw_meta(),
                              ocg_draw_baseline_align(ocg_draw_rf(x0 + 34, y, W - 14, y + OCG_ROW_H),
                                             ocg_draw_ui(), ocg_draw_meta(), sx, W - 14),
                              OCG_COL_FAINT);
            }
        }
        /* In through a group (REQ-309): said, since it is why they cannot be
         * removed from the channel alone. Hovered, the row offers Remove in the
         * label's place -- dimmed for such a member, and a click says why. */
        ocg_rectf row_rm = ocg_draw_rf(0, 0, 0, 0);
        int row_via = 0;
        {
            const oca_group_view *vg = oca_model_group(m, oca_model_via_group(m, ocg_ui_sel(), cm->user_id));
            int removable = named && cm->user_id != m->user_id && y >= top;
            int can_rm = removable && g_mem_hover == cm->user_id;
            if (removable) {
                /* Where its Remove is, hovered or not: a screen reader presses
                 * it without hovering, and it was there for the pointer alone. */
                ocg_rectf rm = ocg_draw_rf(W - 76, y + 4, W - 14, y + OCG_ROW_H - 4);
                row_rm = rm; row_via = !!vg;
                char aid[56], rn[200];
                snprintf(aid, sizeof aid, "members.row.%llu.remove", (unsigned long long)cm->user_id);
                if (vg) snprintf(rn, sizeof rn, "Remove %s: in through @%.40s, not alone", disp, vg->handle);
                else    snprintf(rn, sizeof rn, "Remove %s from the channel", disp);
                ocg_draw_control(aid, rn, rm);
            }
            if (can_rm) {
                ocg_rectf rm = row_rm;
                ocg_draw_mem_button(rt, rm, "Remove", !vg, !!vg);
                if (g_mem_hover == cm->user_id) { g_memrm.rm = rm; g_memrm.uid = cm->user_id; }
            } else if (vg) {
                char via[64];
                snprintf(via, sizeof via, "via @%.40s", vg->handle);
                ocg_draw_meta()->align = ST_ALIGN_RIGHT;
                ocg_draw_text(rt, via, ocg_draw_meta(), ocg_draw_rf(x0 + 34, y, W - 14, y + OCG_ROW_H), OCG_COL_FAINT);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
        }
        if (g_n_memrows < (int)(sizeof g_memrows / sizeof g_memrows[0])) {
            /* Clipped to the body: a row half under the header must not take a
             * click aimed at the header. */
            g_memrows[g_n_memrows].r = ocg_draw_rf(x0, y < top ? top : y, W, y + OCG_ROW_H);
            g_memrows[g_n_memrows].uid = cm->user_id;
            g_memrows[g_n_memrows].rm = row_rm;
            g_memrows[g_n_memrows].via = row_via;
            g_n_memrows++;
            if (y >= top) {   /* the row a screen reader reaches: who, their role, and why they are here */
                const oca_group_view *vg = oca_model_group(m, oca_model_via_group(m, ocg_ui_sel(), cm->user_id));
                char aid[48], nm[200];
                snprintf(aid, sizeof aid, "members.row.%llu", (unsigned long long)cm->user_id);
                snprintf(nm, sizeof nm, "%s%s%s%s%.40s", disp, cm_agent ? ", agent" : "",   /* the tag, said as it is shown */
                         cm->role == OCW_ROLE_OWNER ? ", owner" : cm->role == OCW_ROLE_ADMIN ? ", admin" : "",
                         vg ? ", via @" : "", vg ? vg->handle : "");
                ocg_draw_control(aid, nm, g_memrows[g_n_memrows - 1].r);
            }
        }
        y += OCG_ROW_H;
    }
    ocg_gfx_clip_pop(rt);
    if (ocg_composer_mem_mode() == OCG_MEM_ADDING) ocg_composer_tgt_list_draw(rt, m, pick_bottom, H, ocg_composer_chan_pick_focus());
    /* A thumb, in the style the overlay panes use: without one there is nothing
     * on screen to say the list continues. */
    if (g_mem_max > 0.5f) {
        float track = view - 8, thumb = view / (view + g_mem_max) * track;
        if (thumb < 30) thumb = 30;
        float ty = top + 4 + (g_mem_scroll / g_mem_max) * (track - thumb);
        ocg_draw_fill_round(rt, ocg_draw_rf(W - 10, ty, W - 4, ty + thumb), OCG_R_PILL, OCG_COL_FAINT);
    }
}

/* A person's card, in the context pane (right). Laid out VERTICALLY: the old
 * version was a wide avatar-beside-text block built for the full middle column,
 * which does not fit 300px and would fit less as REQ-240/241 add fields. */
static void draw_profile_card(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    g_n_selfcard_btn = 0;
    g_n_prof_link = 0;
    g_prof_preview_btn = g_prof_preview_close = ocg_draw_rf(0, 0, 0, 0);
    if (ocg_ui_profile_uid() != g_prof_drawn_uid || ocg_ui_profile_uid() != m->user_id) g_prof_preview = 0;
    g_prof_drawn_uid = ocg_ui_profile_uid();
    if (g_prof_preview) {
        /* The bar, at the top, with its way out. The pane is narrow, so the
         * sentence wraps, and the bar is as tall as it needs. */
        static const char said[] = "This is how others see your profile";
        float cw = ocg_draw_text_width("Close", ocg_draw_meta()) + 20;
        float tl = reg.left + 22, tr = reg.right - 18 - cw - 8;
        float th = ocg_draw_text_height(said, ocg_draw_meta_w(), tr - tl);
        float bh = th + 16 > 32 ? th + 16 : 32;
        ocg_rectf bar = ocg_draw_rf(reg.left + 12, reg.top + 8, reg.right - 12, reg.top + 8 + bh);
        ocg_draw_fill_round(rt, bar, OCG_R_CONTROL, OCG_COL_INPUT);
        float cy = (bar.top + bar.bottom) / 2;
        g_prof_preview_close = ocg_draw_rf(bar.right - 6 - cw, cy - 11, bar.right - 6, cy + 11);
        ocg_draw_stroke_round(rt, g_prof_preview_close, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Close", ocg_draw_meta(), g_prof_preview_close, OCG_COL_TEXT);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        ocg_draw_control("profile.preview.close", "Close", g_prof_preview_close);
        ocg_draw_text(rt, said, ocg_draw_meta_w(), ocg_draw_rf(tl, cy - th / 2, tr, cy + th / 2), OCG_COL_MUTED);
        reg.top += 8 + bh;
    }
    g_prof_files_btn = ocg_draw_rf(0, 0, 0, 0);
    g_prof_say_btn = ocg_draw_rf(0, 0, 0, 0);
    const char *nm = oca_model_user_name(m, ocg_ui_profile_uid());
    if (!nm || !nm[0]) nm = "user";
    float cx = (reg.left + reg.right) / 2, y = reg.top + 18;

    ocg_draw_user_avatar(rt, m, ocg_ui_profile_uid(), nm, ocg_draw_rf(cx - 36, y, cx + 36, y + 72),
                     ocg_draw_display());
    y += 84;

    ocg_draw_text(rt, nm, ocg_draw_display(), ocg_draw_rf(reg.left + 12, y, reg.right - 12, y + 28), OCG_COL_TEXT);
    ocg_draw_display()->align = ST_ALIGN_LEFT;
    y += 30;

    int is_agent = oca_model_user_is_agent(m, ocg_ui_profile_uid());
    if (is_agent) {
        /* An agent: the tag where a person's presence and role would be, and
         * nothing it does not have -- no presence, no status, no local time, no
         * conversation of its own (docs/details/MCP.md §7). */
        float tw = ocg_draw_text_width("Agent", ocg_draw_meta()) + OCG_UIS(16);
        ocg_draw_agent_tag(rt, cx - tw / 2, ocg_draw_rf(reg.left + 12, y, reg.right - 12, y + 20));
        y += 34;
    } else {
    uint8_t pres = oca_model_presence_of(m, ocg_ui_profile_uid());
    const char *pl = pres == OCW_PRESENCE_ONLINE ? "Active"
                   : pres == OCW_PRESENCE_AWAY   ? "Away" : "Offline";
    uint8_t role = OCW_ROLE_MEMBER;
    int known = 0;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == ocg_ui_profile_uid()) { role = m->users[i].role; known = 1; break; }
    char sub[96];
    const char *rl = ocg_ui_role_label(role);
    if (known && rl[0]) snprintf(sub, sizeof sub, "%s \u00B7 %s", pl, rl);
    else                snprintf(sub, sizeof sub, "%s", pl);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(reg.left + 12, y, reg.right - 12, y + 20), OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    y += 34;
    }

    if (is_agent) {
        g_prof_dm_btn = ocg_draw_rf(0, 0, 0, 0);
        g_prof_mute_btn = ocg_draw_rf(0, 0, 0, 0);
        g_prof_block_btn = ocg_draw_rf(0, 0, 0, 0);
    } else if (ocg_ui_profile_uid() != m->user_id) {
        g_prof_dm_btn = ocg_draw_rf(reg.left + 24, y, reg.right - 24, y + 32);
        ocg_draw_fill_round(rt, g_prof_dm_btn, OCG_R_CONTROL, OCG_COL_ACCENT);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Message", ocg_draw_ui(), g_prof_dm_btn, OCG_COL_ON_ACCENT);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        ocg_draw_control("profile.message", "Message", g_prof_dm_btn);   /* as a control (REQ-290) */
        y += 40;
        /* The files they shared, in the Files view: what you can read of them. */
        if (!oca_model_is_workspace_sender(m, ocg_ui_profile_uid())) {
            g_prof_files_btn = ocg_draw_rf(reg.left + 24, y, reg.right - 24, y + 30);
            ocg_draw_fill_round(rt, g_prof_files_btn, OCG_R_CONTROL, OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, g_prof_files_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "View files", ocg_draw_ui(), g_prof_files_btn, OCG_COL_TEXT);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            ocg_draw_control("profile.files", "View files", g_prof_files_btn);
            y += 38;
        }
        /* Mute them, for me alone; the button says which way it goes. */
        if (!oca_model_is_workspace_sender(m, ocg_ui_profile_uid())) {
            g_prof_mute_btn = ocg_draw_rf(reg.left + 24, y, reg.right - 24, y + 30);
            ocg_draw_fill_round(rt, g_prof_mute_btn, OCG_R_CONTROL, OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, g_prof_mute_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, oca_model_is_muted_user(m, ocg_ui_profile_uid()) ? "Unmute" : "Mute", ocg_draw_ui(), g_prof_mute_btn,
                      OCG_COL_TEXT);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            ocg_draw_control("profile.mute", oca_model_is_muted_user(m, ocg_ui_profile_uid()) ? "Unmute" : "Mute", g_prof_mute_btn);
            y += 38;
        } else g_prof_mute_btn = ocg_draw_rf(0, 0, 0, 0);
        /* Block them, for me alone; the button says which way it goes. */
        if (!oca_model_is_workspace_sender(m, ocg_ui_profile_uid())) {
            g_prof_block_btn = ocg_draw_rf(reg.left + 24, y, reg.right - 24, y + 30);
            ocg_draw_fill_round(rt, g_prof_block_btn, OCG_R_CONTROL, OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, g_prof_block_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_ui()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, oca_model_is_blocked(m, ocg_ui_profile_uid()) ? "Unblock" : "Block", ocg_draw_ui(), g_prof_block_btn,
                      OCG_COL_TEXT);
            ocg_draw_ui()->align = ST_ALIGN_LEFT;
            ocg_draw_control("profile.block", oca_model_is_blocked(m, ocg_ui_profile_uid()) ? "Unblock" : "Block", g_prof_block_btn);
            y += 38;
        } else g_prof_block_btn = ocg_draw_rf(0, 0, 0, 0);
    } else if (g_prof_preview) {
        /* Previewing: none of your own buttons, as nobody else has them. */
        g_prof_dm_btn = ocg_draw_rf(0, 0, 0, 0);
        g_prof_mute_btn = ocg_draw_rf(0, 0, 0, 0);
        g_prof_block_btn = ocg_draw_rf(0, 0, 0, 0);
    } else {
        g_prof_dm_btn = ocg_draw_rf(0, 0, 0, 0);
        g_prof_mute_btn = ocg_draw_rf(0, 0, 0, 0);
        g_prof_block_btn = ocg_draw_rf(0, 0, 0, 0);
        /* Your own card is where the profile-shaped ACTIONS live — the popover
         * points here with "Profile", and photo/name/password/sessions moved
         * off its top level. Two labelled groups of stacked bordered buttons,
         * the About-tab admin idiom. */
        /* Neither the display name nor the photo has a button here: both are on
         * the Edit profile screen (cmd 53), which is the whole point of
         * consolidating identity onto one card. Three slots per group; an
         * unshown slot is skipped. */
        struct { const char *label; int cmd; int show; } B[8] = {
            { "Edit profile",        53, 1 },
            { NULL,                   0, 0 },
            { NULL,                   0, 0 },
            { NULL,                   0, 0 },
            { "Change password",     31, 1 },
            { "Active sessions",     54, 1 },
            { "Two-step sign-in",    32, 1 },
            { "Deactivate account",  34, 1 },   /* REQ-033: one's own, behind a confirmation */
        };
        for (int gi = 0; gi < 2; gi++) {
            ocg_draw_text(rt, gi == 0 ? "PROFILE" : "ACCOUNT", ocg_draw_meta(),
                      ocg_draw_rf(reg.left + 24, y, reg.right - 12, y + 18), OCG_COL_FAINT);
            y += 22;
            for (int bi = gi * 4; bi < gi * 4 + 4; bi++) {
                if (!B[bi].show) continue;
                ocg_rectf b = ocg_draw_rf(reg.left + 24, y, reg.right - 24, y + 28);
                int hov = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
                if (hov) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
                ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, B[bi].label, ocg_draw_meta(), b,
                          hov ? OCG_COL_TEXT : OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                {
                    char aid[32];
                    snprintf(aid, sizeof aid, "selfcard.%d", B[bi].cmd);
                    ocg_draw_control(aid, B[bi].label, b);
                }
                if (g_n_selfcard_btn < (int)(sizeof g_selfcard_btn / sizeof g_selfcard_btn[0])) {
                    g_selfcard_btn[g_n_selfcard_btn].r = b;
                    g_selfcard_btn[g_n_selfcard_btn].cmd = B[bi].cmd;
                    g_n_selfcard_btn++;
                }
                y += 34;
            }
            if (gi == 0) {
                /* What the others see: this card without these buttons. */
                ocg_rectf b = ocg_draw_rf(reg.left + 24, y, reg.right - 24, y + 28);
                int hov = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
                if (hov) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
                ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "Preview as others see it", ocg_draw_meta(), b, hov ? OCG_COL_TEXT : OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                ocg_draw_control("profile.preview", "Preview as others see it", b);
                g_prof_preview_btn = b;
                y += 34;
            }
            y += 8;
        }
    }
    /* The profile fields (REQ-240/241). They reach a client for EVERYONE as of
     * REQ-289 — before that only PROFILE_INFO carried them and it never left the
     * person who set them, so this card had to say they were not built. */
    {
        const oca_member *pm = NULL;
        for (size_t i = 0; i < m->n_users; i++)
            if (m->users[i].user_id == ocg_ui_profile_uid()) { pm = &m->users[i]; break; }
        int any = 0;
        /* Out of office (REQ-122): its end, then the message, above the status. */
        if (pm && oca_model_ooo_active(m, pm->user_id, ocg_ui_wall_ms())) {
            char oo[96];
            oca_model_ooo_label(pm, oo, sizeof oo);
            ocg_draw_text(rt, oo, ocg_draw_ui_b(), ocg_draw_rf(reg.left + 16, y + 4, reg.right - 16, y + 26), OCG_COL_TEXT);
            y += 26; any = 1;
            if (pm->ooo_message[0]) {
                float mh = ocg_draw_text_height(pm->ooo_message, ocg_draw_meta_w(), reg.right - reg.left - 32);
                ocg_draw_text(rt, pm->ooo_message, ocg_draw_meta_w(), ocg_draw_rf(reg.left + 16, y + 2, reg.right - 16, y + 2 + mh),
                          OCG_COL_MUTED);
                y += mh + 8;
            }
        }
        if (pm && pm->status_text[0]) {
            char st[128];
            snprintf(st, sizeof st, "%s%s%s", pm->status_emoji,
                     pm->status_emoji[0] ? "  " : "", pm->status_text);
            ocg_draw_text(rt, st, ocg_draw_ui(), ocg_draw_rf(reg.left + 16, y + 4, reg.right - 16, y + 26), OCG_COL_TEXT);
            y += 26; any = 1;
        }
        if (pm && pm->title[0]) {
            ocg_draw_text(rt, pm->title, ocg_draw_meta(), ocg_draw_rf(reg.left + 16, y + 4, reg.right - 16, y + 26),
                      OCG_COL_MUTED);
            y += 24; any = 1;
        }
        /* How the name is said (REQ-240), and where the workspace reads aloud,
         * Play: it in their voice. */
        if (pm && pm->pronunciation[0]) {
            char pl[140];
            snprintf(pl, sizeof pl, "Pronounced %s", pm->pronunciation);
            int say = oca_model_tts_available(m) != 0;
            float right = say ? reg.right - 72 : reg.right - 16;
            ocg_draw_text(rt, pl, ocg_draw_meta(), ocg_draw_rf(reg.left + 16, y + 4, right, y + 26), OCG_COL_MUTED);
            if (say) {
                g_prof_say_btn = ocg_draw_rf(reg.right - 64, y + 3, reg.right - 16, y + 25);
                ocg_draw_stroke_round(rt, g_prof_say_btn, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, "Play", ocg_draw_meta(), g_prof_say_btn, OCG_COL_TEXT);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                char an[160];
                snprintf(an, sizeof an, "Hear how %s is said", nm);
                ocg_draw_control("profile.say_name", an, g_prof_say_btn);
            }
            y += 26; any = 1;
        }
        if (pm && pm->phone[0]) {
            char ph[64];
            snprintf(ph, sizeof ph, "Phone  %s", pm->phone);
            ocg_rectf pr = ocg_draw_rf(reg.left + 16, y + 4, reg.right - 16, y + 26);
            ocg_draw_text(rt, ph, ocg_draw_meta(), pr, OCG_COL_TEXT);
            y += 24; any = 1;
        }
        if (pm && pm->timezone[0]) {
            ocg_draw_text(rt, pm->timezone, ocg_draw_meta(), ocg_draw_rf(reg.left + 16, y + 4, reg.right - 16, y + 26),
                      OCG_COL_FAINT);
            y += 24; any = 1;
        }
        /* The workspace's own fields, in its order: a label, then what they
         * gave it. A link shows its real address (MARKDOWN.md), never a name. */
        /* Grouped under their sections (REQ-240): a heading when it changes,
         * the fields in position order; a date in the reader's own format, a
         * person by name, opening their profile. */
        const char *sec_shown = NULL;
        for (uint8_t k = 0; k < m->n_pfields; k++) {
            const char *raw = oca_model_profile_value(m, ocg_ui_profile_uid(), m->pfields[k].id);
            if (!raw[0]) continue;
            const char *sec = m->pfields[k].section;
            if (sec[0] && (!sec_shown || strcmp(sec_shown, sec))) {
                ocg_draw_text(rt, sec, ocg_draw_ui_b(), ocg_draw_rf(reg.left + 16, y + 6, reg.right - 16, y + 28), OCG_COL_TEXT);
                char aid[80];
                snprintf(aid, sizeof aid, "profile.section.%s", sec);
                ocg_draw_control(aid, sec, ocg_draw_rf(reg.left + 16, y + 6, reg.right - 16, y + 28));
                y += 28;
            }
            sec_shown = sec;
            char shown[OCW_PROFILE_FIELD_VALUE_MAX + 64];
            const char *v = raw;
            uint64_t person = 0;
            if (m->pfields[k].kind == OCW_PROFILE_FIELD_DATE && strlen(raw) == 10) {
                struct tm tv;
                memset(&tv, 0, sizeof tv);
                tv.tm_year = atoi(raw) - 1900; tv.tm_mon = atoi(raw + 5) - 1; tv.tm_mday = atoi(raw + 8);
                if (strftime(shown, sizeof shown, "%x", &tv) > 0) v = shown;   /* the reader's own way of writing a date */
            } else if (m->pfields[k].kind == OCW_PROFILE_FIELD_PERSON) {
                person = strtoull(raw, NULL, 10);
                const oca_member *pm = NULL;
                for (size_t u = 0; person && u < m->n_users; u++) if (m->users[u].user_id == person) pm = &m->users[u];
                if (pm && !pm->disabled) snprintf(shown, sizeof shown, "%s", pm->full_name[0] ? pm->full_name : pm->name);
                else { snprintf(shown, sizeof shown, "Former member"); person = 0; }
                v = shown;
            }
            ocg_draw_text(rt, m->pfields[k].label, ocg_draw_meta(), ocg_draw_rf(reg.left + 16, y + 4, reg.right - 16, y + 22),
                      OCG_COL_FAINT);
            float vh = ocg_draw_text_height(v, ocg_draw_meta_w(), reg.right - reg.left - 32);
            ocg_rectf vr = ocg_draw_rf(reg.left + 16, y + 22, reg.right - 16, y + 22 + vh);
            int link = m->pfields[k].kind == OCW_PROFILE_FIELD_LINK || person;
            ocg_draw_text(rt, v, ocg_draw_meta_w(), vr, link ? OCG_COL_ACCENT : OCG_COL_TEXT);
            if (link && g_n_prof_link < (int)OCW_MAX_PROFILE_FIELDS) {
                g_prof_link[g_n_prof_link].r = vr;
                g_prof_link[g_n_prof_link].field_id = m->pfields[k].id;
                g_prof_link[g_n_prof_link].uid = person;
                g_n_prof_link++;
                {   /* the link, as a control (REQ-290) */
                    char aid[48], an[300];
                    snprintf(aid, sizeof aid, "profile.field.%llu", (unsigned long long)m->pfields[k].id);
                    snprintf(an, sizeof an, "%s: %s, open", m->pfields[k].label, v);
                    ocg_draw_control(aid, an, vr);
                }
            }
            y += 26 + vh; any = 1;
        }
        if (!any) {
            ocg_draw_text(rt, "No title, timezone or status set.", ocg_draw_meta_w(),
                      ocg_draw_rf(reg.left + 16, y + 6, reg.right - 16, y + 46), OCG_COL_FAINT);
            y += 44;
        }
        /* The groups they are in (REQ-307): what an @handle of theirs reaches. */
        char gl[256] = "";
        size_t used = 0;
        for (size_t i = 0; i < m->n_groups && used < sizeof gl - 1; i++)
            if (oca_model_in_group(m->groups[i], ocg_ui_profile_uid())) {
                int w = snprintf(gl + used, sizeof gl - used, "%s@%s", used ? "  " : "", m->groups[i]->handle);
                if (w < 0) break;
                used += (size_t)w;
            }
        if (gl[0]) {
            ocg_draw_text(rt, "GROUPS", ocg_draw_meta(), ocg_draw_rf(reg.left + 16, y + 6, reg.right - 16, y + 24), OCG_COL_FAINT);
            ocg_draw_text(rt, gl, ocg_draw_meta_w(), ocg_draw_rf(reg.left + 16, y + 24, reg.right - 16, y + 64), OCG_COL_MUTED);
        }
    }
}

/* This component's state, as the other components reach it. */
int  ocg_members_chrome_hover(void) { return g_chrome_hover; }
void ocg_members_chrome_hover_set(int which) { g_chrome_hover = which; }
uint64_t ocg_members_mem_hover(void) { return g_mem_hover; }
void     ocg_members_mem_hover_set(uint64_t uid) { g_mem_hover = uid; }
ocg_rectf ocg_members_prof_dm_btn(void) { return g_prof_dm_btn; }
ocg_rectf ocg_members_prof_files_btn(void) { return g_prof_files_btn; }
ocg_rectf ocg_members_prof_say_btn(void) { return g_prof_say_btn; }
ocg_rectf ocg_members_prof_mute_btn(void) { return g_prof_mute_btn; }
ocg_rectf ocg_members_prof_block_btn(void) { return g_prof_block_btn; }
const ocg_prof_link *ocg_members_prof_link(void) { return g_prof_link; }
int ocg_members_n_prof_link(void) { return g_n_prof_link; }
const ocg_selfcard_btn *ocg_members_selfcard_btn(void) { return g_selfcard_btn; }
ocg_rectf ocg_members_prof_preview_btn(void) { return g_prof_preview_btn; }
ocg_rectf ocg_members_prof_preview_close(void) { return g_prof_preview_close; }
void ocg_members_prof_preview_set(int on) { g_prof_preview = on ? 1 : 0; }
int ocg_members_n_selfcard_btn(void) { return g_n_selfcard_btn; }
int  ocg_members_await_invite(void) { return g_await_invite; }
void ocg_members_await_invite_set(int on) { g_await_invite = on; }
ocg_rectf ocg_members_rp_back(void) { return g_rp_back; }
ocg_rectf ocg_members_rp_close(void) { return g_rp_close; }
const ocg_memrows *ocg_members_memrows(void) { return g_memrows; }
int ocg_members_n_memrows(void) { return g_n_memrows; }
const ocg_memgrprows *ocg_members_memgrprows(void) { return g_memgrprows; }
int ocg_members_n_memgrprows(void) { return g_n_memgrprows; }
float ocg_members_mem_scroll(void) { return g_mem_scroll; }
void  ocg_members_mem_scroll_set(float y) { g_mem_scroll = y; }
float ocg_members_mem_max(void) { return g_mem_max; }
int  ocg_members_await_reset(void) { return g_await_reset; }
void ocg_members_await_reset_set(int on) { g_await_reset = on; }
char *ocg_members_dir_filter(void) { return g_dir_filter; }
ocg_rectf ocg_members_mem_addppl(void) { return g_mem_addppl; }
ocg_rectf ocg_members_grp_plus(void) { return g_grp_plus; }
