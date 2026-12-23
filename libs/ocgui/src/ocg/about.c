/* About OpenChime and what is new. */

#include "ocg/about.h"
#include "ocg/draw.h"
#include "ocg/help.h"
#include "ocg/msgtext.h"
#include "ocg/composer.h"
#include "ocg/modal.h"
#include "ocg/ui.h"
#include "ocg/feedback.h"
#include "ocg/platform.h"

/* A help article in the card instead (help.h), or -1. */
static int g_article = -1;

/* What's new: the notes, and what each item links to, drawn this frame. */
static oca_releasenotes g_wn;

static ocg_wn_links g_wn_links[64];

static int g_n_wn_links;

static int g_whatsnew;                 /* the About card shows What's new */

static int g_wn_state;

static float g_scroll;

static float g_about_h;

static float g_max;

static ocg_rectf g_topic;

static ocg_rectf g_rename;

static ocg_rectf g_archive;
static ocg_rectf g_postpol;   /* who may post: the button that changes it */

static ocg_rectf g_hooks;
static ocg_rectf g_callpol;   /* who may start calls: the button that changes it (REQ-301) */

static ocg_rectf g_desc;       /* "Edit description" (REQ-034) */

/* The channel's feeds (REQ-403): "Add a feed", and each feed's "Remove", for
 * those who may change them; the channel they were last asked for. */
static ocg_rectf g_feed_add;
static ocg_rectf g_feed_rm[OCW_MAX_CHANNEL_FEEDS];
static uint64_t  g_feed_rm_id[OCW_MAX_CHANNEL_FEEDS];
static int       g_n_feed_rm;
static uint64_t  g_about_feeds_asked;

/* The channel's email address (REQ-177): its buttons, what each does, and the
 * channel it was last asked for. */
enum { MAIL_ON = 1, MAIL_COPY, MAIL_FROM };
typedef struct { ocg_rectf r; int kind; uint64_t arg; } mail_hit_t;
static mail_hit_t g_mail_hits[8];
static int        g_n_mail_hits;
static uint64_t   g_about_mail_asked;

static void mail_hit(ocg_rectf r, int kind, uint64_t arg, const char *aid, const char *name) {
    if (g_n_mail_hits < (int)(sizeof g_mail_hits / sizeof g_mail_hits[0])) g_mail_hits[g_n_mail_hits++] = (mail_hit_t){ r, kind, arg };
    ocg_draw_control(aid, name, r);
}

/* A bordered button sized to its label at (x, y), as the tab's others are. */
static ocg_rectf mail_button(ocg_gfx *rt, float x, float y, const char *label) {
    float bw = ocg_draw_text_width(label, ocg_draw_meta()) + 32;
    ocg_rectf b = ocg_draw_rf(x, y, x + bw, y + 28);
    if (ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
    ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), b, OCG_COL_MUTED);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    return b;
}

/* The channel the description was last ASKED for, so the About asks once per
 * channel rather than once per frame. */
static uint64_t g_about_desc_asked;
static uint64_t g_about_info_asked;   /* the channel whose CHANNEL_INFO was asked for */

static ocg_rectf g_visibility;

static ocg_rectf g_props;      /* "Channel properties…" */

/* About OpenChime: the client's build, the daemon's, and the protocol between
 * them -- what a person reporting a problem is asked for first. A build is the
 * short commit it was compiled from (build_id.h); a release number is a label
 * on a build and is in no binary, so the build is what is shown. */
static const char *about_server(const oca_model *m) {
    if (!m || !m->authed) return "not connected";
    return m->server_build[0] ? m->server_build : "not reported (an older daemon)";
}

void ocg_about_text(const oca_model *m, char *out, size_t cap) {
    snprintf(out, cap, "OpenChime client %s (%s), server %s, protocol %u",
             OCW_BUILD_ID, ocg_plat_name(), about_server(m), (unsigned)OCW_PROTOCOL_VERSION);
}

static void whatsnew_draw(ocg_gfx *rt, ocg_rectf reg) {
    g_n_wn_links = 0;
    float x = reg.left + 24, w = reg.right - reg.left - 48, y = reg.top + 8;
    if (g_wn_state == OCG_WN_LOADING) {
        ocg_draw_text(rt, "Loading…", ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(28)), OCG_COL_MUTED);
        return;
    }
    if (g_wn_state == OCG_WN_NOTRELEASE || g_wn_state == OCG_WN_FAILED) {
        ocg_draw_text(rt, g_wn_state == OCG_WN_NOTRELEASE ? "This build is not a release." : "Could not load the release notes.",
                  ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(28)), OCG_COL_TEXT);
        y += OCG_UIS(32);
        const char *lk = g_wn_state == OCG_WN_NOTRELEASE ? "See every release on openchime.io" : "Open them on openchime.io";
        ocg_rectf lr = ocg_draw_rf(x, y, x + ocg_draw_text_width(lk, ocg_draw_ui()) + 4, y + OCG_UIS(26));
        ocg_draw_text(rt, lk, ocg_draw_ui(), lr, OCG_COL_ACCENT);
        ocg_draw_fill(rt, ocg_draw_rf(lr.left, lr.bottom - 4, lr.right - 4, lr.bottom - 3), OCG_COL_ACCENT);
        snprintf(g_wn_links[0].url, sizeof g_wn_links[0].url, "%s",
                 g_wn_state == OCG_WN_NOTRELEASE ? OCA_RN_INDEX_URL : "");
        if (g_wn_state == OCG_WN_FAILED)
            snprintf(g_wn_links[0].url, sizeof g_wn_links[0].url, "%s%s", OCA_RN_PAGE_URL, OCW_BUILD_ID);
        g_wn_links[0].r = lr;
        g_n_wn_links = 1;
        return;
    }
    char head[96];
    snprintf(head, sizeof head, "What's new in release %d", g_wn.release);
    ocg_draw_text(rt, head, ocg_draw_ui_b(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(28)), OCG_COL_TEXT);
    y += OCG_UIS(26);
    if (g_wn.date[0]) { ocg_draw_text(rt, g_wn.date, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(22)), OCG_COL_MUTED); y += OCG_UIS(26); }
    for (int s = 0; s < g_wn.n_sections && y < reg.bottom; s++) {
        y += OCG_UIS(6);
        ocg_draw_text(rt, g_wn.sections[s].title, ocg_draw_ui_b(), ocg_draw_rf(x, y, x + w, y + OCG_UIS(26)), OCG_COL_TEXT);
        y += OCG_UIS(26);
        for (int k = 0; k < g_wn.sections[s].n_items && y < reg.bottom; k++) {
            const oca_rn_item *it = &g_wn.sections[s].items[k];
            float th = ocg_draw_text_height(it->title, ocg_draw_ui(), w - OCG_UIS(18));
            if (th < OCG_UIS(22)) th = OCG_UIS(22);
            ocg_draw_text(rt, "•", ocg_draw_ui(), ocg_draw_rf(x, y, x + OCG_UIS(14), y + OCG_UIS(22)), OCG_COL_MUTED);
            ocg_rectf tr = ocg_draw_rf(x + OCG_UIS(18), y, x + w, y + th);
            /* An item with a link opens it in the browser. */
            ocg_draw_text(rt, it->title, ocg_draw_ui(), tr, it->url[0] ? OCG_COL_ACCENT : OCG_COL_TEXT);
            if (it->url[0] && g_n_wn_links < (int)(sizeof g_wn_links / sizeof g_wn_links[0])) {
                g_wn_links[g_n_wn_links].r = tr;
                snprintf(g_wn_links[g_n_wn_links].url, sizeof g_wn_links[0].url, "%s", it->url);
                g_n_wn_links++;
            }
            y += th + OCG_UIS(4);
        }
    }
}

void ocg_about_whatsnew_tick(void) {
    if (g_wn_state != OCG_WN_LOADING) return;
    int rc = ocg_ui_client() ? oca_model_take_release_notes((oca_model *)oca_client_model(ocg_ui_client()), &g_wn) : -1;
    if (rc < 0) return;
    g_wn_state = rc == OCA_RN_OK ? OCG_WN_SHOWN : rc == OCA_RN_NOT_RELEASE ? OCG_WN_NOTRELEASE : OCG_WN_FAILED;
    ocg_ui_invalidate();
}

/* A help article: its text in the message format, drawn by the transcript's own
 * renderer as the composer's Preview is (the title is the card's). */
static void article_draw(ocg_gfx *rt, ocg_rectf reg) {
    g_n_wn_links = 0;
    if (g_article < 0 || (size_t)g_article >= ocg_help_n) return;
    static oca_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.message_id = ~0ull - 1 - (uint64_t)g_article;   /* no message has it: its own cache slot */
    msg.body = (char *)ocg_help_articles[g_article].body;
    float x = reg.left + 24, w = reg.right - reg.left - 48;
    ocg_gfx_clip_push(rt, ocg_draw_gr(reg));
    ocg_mlay_ent *e = ocg_msgtext_body_layout(&msg, w);
    if (e) ocg_msgtext_body_draw(rt, &msg, e, x, reg.top + 8, w, x + w);
    ocg_gfx_clip_pop(rt);
    msg.body = NULL;
    /* Its words for a screen reader, without the marks that format them. */
    static char plain[4096];
    size_t o = 0;
    for (const char *c = ocg_help_articles[g_article].body; *c && o + 1 < sizeof plain; c++) {
        if (*c == '*' || *c == '`') continue;
        plain[o++] = *c == '\n' ? ' ' : *c;
    }
    plain[o] = '\0';
    ocg_draw_control("help.article", plain, reg);
}

int  ocg_about_article(void) { return g_article; }
void ocg_about_article_set(int i) { g_article = i; }

void ocg_about_draw_about_app(ocg_gfx *rt, ocg_rectf reg) {
    if (g_article >= 0) { article_draw(rt, reg); return; }
    if (g_whatsnew) { whatsnew_draw(rt, reg); return; }
    g_n_wn_links = 0;
    const oca_model *m = ocg_ui_model();
    char client[64], proto[16];
    /* The platform it runs on, by name: everything but the web was called
     * Windows, a Linux build included. */
    const char *pn = ocg_plat_name();
    snprintf(client, sizeof client, "%s (%s)", OCW_BUILD_ID,
             !strcmp(pn, "web") ? "web" : !strcmp(pn, "linux") ? "Linux" : "Windows");
    snprintf(proto, sizeof proto, "%u", (unsigned)OCW_PROTOCOL_VERSION);
    const struct { const char *k, *v; } ROWS[OCG_ABOUT_ROWS] = {
        { "Client",   client },
        { "Server",   about_server(m) },
        { "Protocol", proto },
    };
    /* The value column starts past the widest label, at whatever the text size. */
    float kw = 0;
    for (int i = 0; i < OCG_ABOUT_ROWS; i++) { float t = ocg_draw_text_width(ROWS[i].k, ocg_draw_ui_b()); if (t > kw) kw = t; }
    float rowh = OCG_UIS(32), y = reg.top + 8, vx = reg.left + 24 + kw + OCG_UIS(24);
    for (int i = 0; i < OCG_ABOUT_ROWS; i++) {
        ocg_draw_text(rt, ROWS[i].k, ocg_draw_ui_b(), ocg_draw_rf(reg.left + 24, y, vx, y + rowh), OCG_COL_TEXT);
        ocg_draw_text(rt, ROWS[i].v, ocg_draw_ui(),   ocg_draw_rf(vx, y, reg.right - 24, y + rowh), OCG_COL_MUTED);
        y += rowh;
    }
}

void ocg_about_draw_about(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    g_topic = g_rename = g_archive = g_hooks = g_postpol = g_callpol = ocg_draw_rf(0, 0, 0, 0);
    g_desc = ocg_draw_rf(0, 0, 0, 0);
    g_props = ocg_draw_rf(0, 0, 0, 0);
    g_visibility = ocg_draw_rf(0, 0, 0, 0);
    const oca_channel *c = oca_model_channel((oca_model *)m, ocg_ui_sel());
    if (!c) { ocg_draw_overlay_empty(rt, reg, "No channel."); return; }

    /* THE PANE SCROLLS, AND IS CLIPPED TO ITSELF. Its content is prose and
     * buttons whose height follows the text scale, and at the larger sizes it
     * is taller than the pane -- so the tail of it was drawn below the bottom
     * of the window, where it could be neither read nor clicked, and there was
     * no way to bring it up.
     *
     * Clipping alone would have been cosmetic: the content is equally
     * unreachable clipped or not, and only a check could tell the difference.
     * What was actually missing is a way to reach it, so the pane takes the
     * wheel and offsets its content, and the clip is what keeps that honest. */
    ocg_gfx_clip_push(rt, ocg_draw_gr(reg));
    float x = reg.left + 24, w = reg.right - reg.left - 48;
    float y = reg.top + 20 - g_scroll;
    char line[320];

    snprintf(line, sizeof line, "%s%s", c->kind == OCW_CHANNEL_KIND_DM ? "@ " :
             (c->kind == OCW_CHANNEL_KIND_SEARCH ? "\U0001F50D " : c->is_public ? "# " : "\U0001F512 "), c->name ? c->name : "");
    /* Channel properties, where all of this is in one place (chprops.h). */
    g_props = ocg_draw_rf(0, 0, 0, 0);
    if (c->kind != OCW_CHANNEL_KIND_DM) {
        const char *pl = "Channel properties\xE2\x80\xA6";
        float pw = ocg_draw_text_width(pl, ocg_draw_meta()) + 32;
        g_props = ocg_draw_rf(x + w - pw, y + 1, x + w, y + 29);
        if (ocg_draw_in_rect(g_props, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, g_props, OCG_R_CONTROL, OCG_COL_HOVER);
        ocg_draw_stroke_round(rt, g_props, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, pl, ocg_draw_meta(), g_props, OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        ocg_draw_control("about.properties", "Channel properties", g_props);
    }
    ocg_draw_text(rt, line, ocg_draw_display(), ocg_draw_rf(x, y, x + w - (g_props.right > g_props.left ? g_props.right - g_props.left + 8 : 0), y + 30), OCG_COL_TEXT);
    y += 34;

    if (c->archived) {
        ocg_rectf badge = ocg_draw_rf(x, y, x + ocg_draw_text_width("Archived \u00B7 read-only", ocg_draw_meta()) + 22, y + 24);
        ocg_draw_fill_round(rt, badge, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, badge, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Archived \u00B7 read-only", ocg_draw_meta(), badge, OCG_COL_AWAY);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        y += 32;
    }

    ocg_draw_text(rt, "TOPIC", ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
    y += 22;
    /* The button is MEASURED and the topic gets what is left -- and when what is
     * left is not enough to read, the button drops to its own line instead.
     * Both used to be fixed: the button 110 DIP at a fixed inset, the topic
     * given `w - 120` whatever w was. At the largest scales that left the topic
     * 48 device pixels and "No topic set." was ellipsized to "N...", which
     * says nothing at all while still occupying a row. */
    {
        float bw = ocg_draw_text_width("Set topic", ocg_draw_meta()) + 32;
        float avail = w - bw - 16;
        const char *topic = (c->topic && c->topic[0]) ? c->topic : "No topic set.";
        /* Enough for a few characters, or the row is not worth splitting. */
        int inline_btn = avail >= ocg_draw_text_width("No topic set.", ocg_draw_ui());
        ocg_draw_text(rt, topic, ocg_draw_ui(),
                  ocg_draw_rf(x, y, x + (inline_btn ? avail : w), y + 44),
                  (c->topic && c->topic[0]) ? OCG_COL_TEXT : OCG_COL_FAINT);
        float by = inline_btn ? y - 4 : y + 30;
        g_topic = ocg_draw_rf(reg.right - 24 - bw, by, reg.right - 24, by + 28);
        ocg_draw_stroke_round(rt, g_topic, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Set topic", ocg_draw_meta(), g_topic, OCG_COL_MUTED);
        ocg_draw_control("about.topic", "Set topic", g_topic);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        y += inline_btn ? 56 : 90;
    }

    /* DESCRIPTION (REQ-034): the long-form half, beside the topic rather than in
     * it. It is not on the channel list (ARCH-93), so the About ASKS -- here,
     * where every way of arriving at it passes (the tab, a channel switch with the
     * tab open, a reconnect), rather than at one of those and missing the rest.
     * The guard makes it once per channel; description_known makes it once ever
     * until a change is pushed. */
    if (c->kind != OCW_CHANNEL_KIND_DM) {
        if (!c->description_known && g_about_desc_asked != ocg_ui_sel() && ocg_ui_client()) {
            oca_client_get_channel_description(ocg_ui_client(), ocg_ui_sel());
            g_about_desc_asked = ocg_ui_sel();
        }
        ocg_draw_text(rt, "DESCRIPTION", ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
        y += 22;
        const char *d = c->description;
        const char *shown = d ? d : c->description_known ? "No description yet." : "Loading\u2026";
        float dh = d ? ocg_draw_text_height(d, ocg_draw_body(), w) : 22.0f;
        if (dh < 22.0f) dh = 22.0f;
        ocg_draw_text(rt, shown, d ? ocg_draw_body() : ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + dh),
                  d ? OCG_COL_TEXT : OCG_COL_FAINT);
        y += dh + 8;
        const char *lbl = d ? "Edit description" : "Add a description";
        float bw = ocg_draw_text_width(lbl, ocg_draw_meta()) + 32;
        g_desc = ocg_draw_rf(x, y, x + bw, y + 28);
        ocg_draw_stroke_round(rt, g_desc, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, lbl, ocg_draw_meta(), g_desc, OCG_COL_MUTED);
        ocg_draw_control("about.description", lbl, g_desc);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        y += 44;
    }

    /* Who may post here, and for those who may change it, the button. */
    if (c->kind == OCW_CHANNEL_KIND) {
        int kept = c->post_policy == OCW_POST_MANAGERS;
        const char *pl = kept ? "Only its managers and admins can post here." : "Everyone in it can post here.";
        ocg_draw_text(rt, pl, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_MUTED);
        ocg_draw_control("about.post_policy.state", pl, ocg_draw_rf(x, y, x + w, y + 20));
        y += 24;
        int may = ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
        for (uint16_t k = 0; k < c->n_managers && !may; k++) if (c->managers[k] == m->user_id) may = 1;
        if (may) {
            const char *bl = kept ? "Let everyone post" : "Let only managers and admins post";
            float bw = ocg_draw_text_width(bl, ocg_draw_meta()) + 32;
            g_postpol = ocg_draw_rf(x, y, x + bw, y + 28);
            if (ocg_draw_in_rect(g_postpol, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, g_postpol, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_stroke_round(rt, g_postpol, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, bl, ocg_draw_meta(), g_postpol, OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            ocg_draw_control("about.post_policy", bl, g_postpol);
            y += 36;
        }
    }

    /* Facts worth having in one place, none of which needed a new query. */
    const char *nm = oca_model_user_name((oca_model *)m, 0);
    (void)nm;
    if (m->chanmem_channel == ocg_ui_sel() && !m->chanmem_loading) {
        snprintf(line, sizeof line, "%zu member%s", m->n_chanmem, m->n_chanmem == 1 ? "" : "s");
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_MUTED);
        y += 22;
    }
    /* Who made it and who manages it are not on the channel list: asked for
     * here, once per channel, as the description is (GET_CHANNEL_INFO). */
    if (c->kind != OCW_CHANNEL_KIND_DM && !c->managers_known && g_about_info_asked != ocg_ui_sel() && ocg_ui_client()) {
        oca_client_get_channel_info(ocg_ui_client(), ocg_ui_sel());
        g_about_info_asked = ocg_ui_sel();
    }
    if (c->created_at) {
        time_t t = (time_t)(c->created_at / 1000);
        struct tm tv; char when[40] = "";
        if (ocs_localtime_r(&t, &tv)) strftime(when, sizeof when, "%d %b %Y", &tv);
        const char *by = (c->managers_known && c->creator_id) ? oca_model_user_name((oca_model *)m, c->creator_id) : NULL;
        if (by && by[0]) snprintf(line, sizeof line, "Created by %s, %s", by, when);
        else             snprintf(line, sizeof line, "Created %s", when);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_MUTED);
        y += 22;
    }
    /* Who can start calls here (REQ-301), and for those who may change it,
     * the button. Only where the daemon carries calls. */
    if (c->kind == OCW_CHANNEL_KIND && oca_model_calls_available(m)) {
        const char *who = c->call_policy == OCW_CALLS_NOBODY ? "nobody"
                        : c->call_policy == OCW_CALLS_MANAGERS ? "its managers and admins" : "everyone in it";
        snprintf(line, sizeof line, "Who can start calls here: %s.", who);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_MUTED);
        ocg_draw_control("about.call_policy.state", line, ocg_draw_rf(x, y, x + w, y + 20));
        y += 24;
        int may = ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
        for (uint16_t k = 0; k < c->n_managers && !may; k++) if (c->managers[k] == m->user_id) may = 1;
        if (may) {
            const char *bl = "Change who can start calls";
            float bw = ocg_draw_text_width(bl, ocg_draw_meta()) + 32;
            g_callpol = ocg_draw_rf(x, y, x + bw, y + 28);
            if (ocg_draw_in_rect(g_callpol, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, g_callpol, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_stroke_round(rt, g_callpol, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, bl, ocg_draw_meta(), g_callpol, OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            ocg_draw_control("about.call_policy", bl, g_callpol);
            y += 36;
        }
    }
    /* FEEDS (REQ-403): the RSS and Atom feeds it follows, asked for once per
     * channel; its managers, admins and owners add and remove them. */
    g_feed_add = ocg_draw_rf(0, 0, 0, 0);
    g_n_feed_rm = 0;
    if (c->kind == OCW_CHANNEL_KIND && !c->e2e) {
        if (!c->feeds_known && g_about_feeds_asked != ocg_ui_sel() && ocg_ui_client()) {
            oca_client_list_channel_feeds(ocg_ui_client(), ocg_ui_sel());
            g_about_feeds_asked = ocg_ui_sel();
        }
        int may = ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
        for (uint16_t k = 0; k < c->n_managers && !may; k++) if (c->managers[k] == m->user_id) may = 1;
        y += 8;
        ocg_draw_text(rt, "FEEDS", ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
        y += 22;
        if (!c->n_feeds) {
            const char *none = c->feeds_known ? "This channel follows no RSS or Atom feeds." : "Loading\u2026";
            ocg_draw_text(rt, none, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
            ocg_draw_control("about.feeds.none", none, ocg_draw_rf(x, y, x + w, y + 20));
            y += 24;
        }
        for (uint16_t i = 0; i < c->n_feeds && i < OCW_MAX_CHANNEL_FEEDS; i++) {
            const oca_feed *f = &c->feeds[i];
            const char *rl = "Remove";
            float rw = may ? ocg_draw_text_width(rl, ocg_draw_meta()) + 24 : 0;
            float tw = w - (may ? rw + 12 : 0);
            char name[OCW_FEED_TITLE_MAX + 16];
            snprintf(name, sizeof name, "%s%s", f->title[0] ? f->title : (f->url ? f->url : ""), f->paused ? " (paused)" : "");
            ocg_draw_text(rt, name, ocg_draw_ui(), ocg_draw_rf(x, y, x + tw, y + 22), f->paused ? OCG_COL_NOTICE : OCG_COL_TEXT);
            ocg_draw_text(rt, f->url ? f->url : "", ocg_draw_meta(), ocg_draw_rf(x, y + 22, x + tw, y + 42), OCG_COL_FAINT);
            {
                char aid[32];
                snprintf(aid, sizeof aid, "about.feed.%u", (unsigned)i);
                ocg_draw_control(aid, name, ocg_draw_rf(x, y, x + tw, y + 42));
            }
            if (may) {
                ocg_rectf b = ocg_draw_rf(x + tw + 12, y + 6, x + w, y + 34);
                if (ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
                ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                ocg_draw_text(rt, rl, ocg_draw_meta(), b, OCG_COL_MUTED);
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
                char aid[40];
                snprintf(aid, sizeof aid, "about.feed.%u.remove", (unsigned)i);
                ocg_draw_control(aid, rl, b);
                g_feed_rm[g_n_feed_rm] = b;
                g_feed_rm_id[g_n_feed_rm++] = f->id;
            }
            y += 48;
        }
        if (may && c->n_feeds < OCW_MAX_CHANNEL_FEEDS) {
            const char *bl = "Add a feed";
            float bw = ocg_draw_text_width(bl, ocg_draw_meta()) + 32;
            g_feed_add = ocg_draw_rf(x, y, x + bw, y + 28);
            if (ocg_draw_in_rect(g_feed_add, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, g_feed_add, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_stroke_round(rt, g_feed_add, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, bl, ocg_draw_meta(), g_feed_add, OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            ocg_draw_control("about.feeds.add", bl, g_feed_add);
            y += 36;
        }
    }

    /* EMAIL (REQ-177): the channel's address, a manager's, an admin's or an
     * owner's to see and change, for whoever has it can post here. Asked for
     * once per channel, as the feeds are. */
    g_n_mail_hits = 0;
    if (c->kind == OCW_CHANNEL_KIND && c->joined && !c->archived) {
        int may = ocg_ui_self_role(m) >= OCW_ROLE_ADMIN;
        for (uint16_t k = 0; k < c->n_managers && !may; k++) if (c->managers[k] == m->user_id) may = 1;
        const struct oca_mail_address *a = &m->mail_channel;
        if (may && g_about_mail_asked != ocg_ui_sel() && ocg_ui_client()) {
            oca_client_mail_address(ocg_ui_client(), OCW_MAIL_SHOW, ocg_ui_sel(), 0, NULL);
            g_about_mail_asked = ocg_ui_sel();
        }
        /* Nothing said where the workspace receives no email. */
        if (may && a->known && a->channel_id == c->channel_id && a->sources) {
            y += 8;
            ocg_draw_text(rt, "EMAIL", ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
            y += 22;
            if (!a->on) {
                const char *say = "An address for this channel: email sent to it is posted here, with its attachments.";
                ocg_draw_text(rt, say, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_MUTED);
                y += 24;
                ocg_rectf b = mail_button(rt, x, y, "Turn on");
                mail_hit(b, MAIL_ON, OCW_MAIL_ON, "about.email.on", "Turn on this channel's email address");
                y += 36;
            } else {
                ocg_draw_text(rt, a->address, ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + 22), OCG_COL_TEXT);
                ocg_draw_control("about.email.address", a->address, ocg_draw_rf(x, y, x + w, y + 22));
                y += 26;
                ocg_rectf b = mail_button(rt, x, y, "Copy");
                mail_hit(b, MAIL_COPY, 0, "about.email.copy", "Copy the address");
                b = mail_button(rt, b.right + 6, y, "Make a new address");
                mail_hit(b, MAIL_ON, OCW_MAIL_RENEW, "about.email.renew", "Make a new address; this one is good for a day more");
                b = mail_button(rt, b.right + 6, y, "Turn off");
                mail_hit(b, MAIL_ON, OCW_MAIL_OFF, "about.email.off", "Turn off the address");
                y += 36;
                ocg_draw_text(rt, "Who may write", ocg_draw_meta(), ocg_draw_rf(x, y + 6, x + w, y + 26), OCG_COL_MUTED);
                float bx = x + ocg_draw_text_width("Who may write", ocg_draw_meta()) + 10;
                static const char *const FL[3] = { "Anyone", "Members", "A list" };
                static const char *const FI[3] = { "about.email.from.anyone", "about.email.from.members", "about.email.from.list" };
                for (int k = 0; k < 3; k++) {
                    char nm[64];
                    snprintf(nm, sizeof nm, "%s%s", FL[k], a->policy == k ? ", chosen" : "");
                    b = mail_button(rt, bx, y, FL[k]);
                    if (a->policy == k) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_ACCENT, 2.0f);
                    mail_hit(b, MAIL_FROM, (uint64_t)k, FI[k], nm);
                    bx = b.right + 6;
                }
                y += 36;
                if (a->policy == OCW_MAIL_LIST && a->allow) {
                    ocg_draw_text(rt, a->allow, ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
                    y += 24;
                }
            }
        }
    }
    y += 16;

    /* A search channel (SEARCH-CHANNELS.md): what it searches and where, and
     * for its creator, the search to change; nothing else of a channel's. */
    if (c->kind == OCW_CHANNEL_KIND_SEARCH) {
        g_rename = g_visibility = g_archive = g_hooks = ocg_draw_rf(0, 0, 0, 0);
        snprintf(line, sizeof line, "Shows what \u201c%s\u201d finds in %s.", c->sc_query,
                 c->sc_scope == OCW_SEARCH_SCOPE_PERSONAL ? "everything its maker can read" : "public channels");
        ocg_draw_text(rt, line, ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + 22), OCG_COL_TEXT);
        y += 30;
        if (c->sc_creator == m->user_id) {
            float bw = ocg_draw_text_width("Edit search", ocg_draw_meta()) + 32;
            ocg_rectf b = ocg_draw_rf(x, y, x + bw, y + 28);
            if (ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y())) ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Edit search", ocg_draw_meta(), b, OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            ocg_draw_control("about.search.edit", "Edit search", b);
            g_rename = b;
            y += 36;
        }
    } else if (c->kind != OCW_CHANNEL_KIND_DM && ocg_ui_self_role(m) >= OCW_ROLE_ADMIN) {
        ocg_draw_fill(rt, ocg_draw_rf(x, y, x + w, y + 1), OCG_COL_BORDER);
        y += 18;
        ocg_draw_text(rt, "ADMIN", ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 20), OCG_COL_FAINT);
        y += 24;
        /* THE ROW MEASURES ITS BUTTONS AND WRAPS. Each of these used to be a
         * fixed 150 DIP wide at a fixed offset -- 0, 160, 320, 480 -- adding up
         * to 600 DIP of row in a pane that is not always 600 DIP wide. Past
         * 125% the last of them was laid out beyond the window edge and drawn
         * there: present, clickable in principle, and unreachable. Archiving a
         * channel is not an action to leave in that state.
         *
         * Nothing is dropped, because all four are distinct destructive-ish
         * actions and none is decoration. They wrap instead, which costs a row
         * of height and keeps every one of them on screen at any width.
         *
         * Webhooks are channel-scoped admin, so the channel's own settings page
         * is where they belong -- they were reachable only from a right-click
         * menu, which is not somewhere anyone looks for configuration. */
        {
            struct { const char *label; uint32_t col; ocg_rectf *out; } BTN[] = {
                { "Rename channel", OCG_COL_MUTED, &g_rename },
                { c->is_public ? "Make private" : "Make public",
                  OCG_COL_MUTED, &g_visibility },
                { c->archived ? "Unarchive" : "Archive channel",
                  c->archived ? OCG_COL_NOTICE : OCG_COL_DANGER, &g_archive },
                { "Webhooks", OCG_COL_MUTED, &g_hooks },
            };
            const int NBTN = (int)(sizeof BTN / sizeof BTN[0]);
            float bx = x, by = y;
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            for (int i = 0; i < NBTN; i++) {
                float bw = ocg_draw_text_width(BTN[i].label, ocg_draw_meta()) + 32;
                if (bx > x && bx + bw > x + w) { bx = x; by += 36; }   /* wrap */
                ocg_rectf b = ocg_draw_rf(bx, by, bx + bw, by + 28);
                if (ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y()))
                    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, OCG_COL_HOVER);
                ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
                ocg_draw_text(rt, BTN[i].label, ocg_draw_meta(), b, BTN[i].col);
                *BTN[i].out = b;
                {   /* each a control a screen reader presses */
                    static const char *const AID[] = { "about.rename", "about.visibility", "about.archive", "about.webhooks" };
                    ocg_draw_control(AID[i], BTN[i].label, b);
                }
                bx = b.right + 10;
            }
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
            y = by + 36;
        }
        /* The visibility line says what the NEXT click would do, and says the
         * dangerous direction plainly: going public is not "a setting", it is
         * publishing everything already said in here. */
        /* MEASURED, not assumed. Both of these are wrapping prose in boxes that
         * were a fixed 40 and 56 DIP tall, which held while the text fitted two
         * lines and stopped holding the moment the text size grew it to three:
         * the first paragraph was cut mid-sentence and the second began
         * immediately under the cut, so the two read as one mangled block. The
         * sentences say what publishing a channel's whole history does, which
         * is not a sentence to deliver half of. */
        const char *vis_s = c->is_public
                ? "Making it private keeps its history for members only; people who never "
                  "joined lose access."
                : "Making it public shows this channel AND ITS WHOLE HISTORY to everyone in "
                  "the workspace. Flipping it back does not un-show it.";
        const char *arc_s = c->archived
                ? "Unarchiving makes the channel writable again."
                : "Archiving makes it read-only and hides it from people who are not in it. "
                  "History stays searchable, and it can be undone.";
        float vh = ocg_draw_text_height(vis_s, ocg_draw_meta_w(), w);
        ocg_draw_text(rt, vis_s, ocg_draw_meta_w(), ocg_draw_rf(x, y, x + w, y + vh),
                  c->is_public ? OCG_COL_FAINT : OCG_COL_NOTICE);
        y += vh + 8;
        float ah = ocg_draw_text_height(arc_s, ocg_draw_meta_w(), w);
        ocg_draw_text(rt, arc_s, ocg_draw_meta_w(), ocg_draw_rf(x, y, x + w, y + ah), OCG_COL_FAINT);
        y += ah + 8;
    }
    /* What the wheel is allowed to move, measured from what was just laid out
     * rather than guessed -- the content's height changes with the text size,
     * the role and whether the channel is archived. */
    g_about_h = (y + g_scroll) - reg.top + 20;
    float over = g_about_h - (reg.bottom - reg.top);
    g_max = over > 0 ? over : 0;
    if (g_scroll > g_max) {
        g_scroll = g_max;
        ocg_ui_invalidate();
    }
    ocg_gfx_clip_pop(rt);
}

/* The About tab's actions, which Channel properties uses too (chprops.h). */
void ocg_about_act(ocg_window *hwnd, const oca_channel *ac, int act) {
    if (!ac || !ocg_ui_client()) return;
    switch (act) {
    case OCG_ABOUT_ACT_TOPIC: {
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Topic", "Shown in the channel header. Leave empty to clear it.", "" } };
        if (ac->topic) snprintf(f[0].value, sizeof f[0].value, "%s", ac->topic);
        if (ocg_modal_form_dialog(hwnd, "Set channel topic", f, 1))
            oca_client_update_channel(ocg_ui_client(), ac->channel_id, OCW_CHUP_TOPIC, f[0].value);
        break;
    }
    case OCG_ABOUT_ACT_DESC: {
        /* Enter is a new line here; Ctrl+Enter saves (OCG_FF_MULTILINE). */
        ocg_text_field f[1] = { { OCG_FF_MULTILINE, "Description",
                            "Enter for a new line, Ctrl+Enter to save.", "" } };
        if (ac->description) snprintf(f[0].value, sizeof f[0].value, "%s", ac->description);
        if (ocg_modal_form_dialog(hwnd, "Channel description", f, 1))
            oca_client_update_channel(ocg_ui_client(), ac->channel_id, OCW_CHUP_DESCRIPTION, f[0].value);
        break;
    }
    case OCG_ABOUT_ACT_RENAME: {
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Channel name", "Lowercase, no spaces. The id does not change, so history and membership follow.", "" } };
        snprintf(f[0].value, sizeof f[0].value, "%s", ac->name ? ac->name : "");
        static char prefixes[1024];   /* the workspace's name prefixes, suggested */
        if (oca_model_workspace_setting(ocg_ui_model(), "channel_prefixes", prefixes, sizeof prefixes)) ocg_modal_form_suggest_arm(0, prefixes);
        if (ocg_modal_form_dialog(hwnd, "Rename channel", f, 1))
            oca_client_update_channel(ocg_ui_client(), ac->channel_id, OCW_CHUP_RENAME, f[0].value);
        break;
    }
    case OCG_ABOUT_ACT_HOOKS: {
        ocg_ui_close_overlays();
        /* The list draws where the transcript does; on the About tab the
         * page would be drawn over it, and the list never seen. */
        ocg_ui_tab_set(OCG_TAB_MESSAGES);
        oca_client_webhooks(ocg_ui_client(), ac->channel_id);
        break;
    }
    case OCG_ABOUT_ACT_VISIBILITY: {
        char t[400];
        if (ac->is_public) {
            snprintf(t, sizeof t,
                     "Make #%s private?\n\nOnly its members will be able to read it. Anyone "
                     "who was browsing it without joining loses access, and it disappears "
                     "from the channel directory. Nothing is deleted, and you can make it "
                     "public again.", ac->name ? ac->name : "");
            ocg_modal_confirm_open(hwnd, OCG_CONF_CHANNEL_PRIVATE, ac->channel_id, "Make private?", t, "Make private");
        } else {
            /* The dangerous direction gets the danger wording. "You can change it
             * back" is true and irrelevant: the history has been read by then. */
            snprintf(t, sizeof t,
                     "Make #%s public?\n\nEveryone in this workspace will be able to read it, "
                     "INCLUDING EVERYTHING ALREADY SAID IN IT, from before it was "
                     "public. Making it private again does not undo that.",
                     ac->name ? ac->name : "");
            ocg_modal_confirm_open(hwnd, OCG_CONF_CHANNEL_PUBLIC, ac->channel_id, "Make public?", t, "Make public");
        }
        break;
    }
    case OCG_ABOUT_ACT_ARCHIVE: {
        if (ac->archived) {
            oca_client_update_channel(ocg_ui_client(), ac->channel_id, OCW_CHUP_UNARCHIVE, "");
        } else {
            /* Reversible, but it changes the channel for everyone — worth a
             * confirm, unlike the topic. */
            char t[240];
            snprintf(t, sizeof t,
                     "Archive #%s?\n\nIt becomes read-only and disappears from the sidebar of "
                     "anyone who is not a member. History stays searchable, and you can "
                     "unarchive it later.", ac->name ? ac->name : "");
            ocg_modal_confirm_open(hwnd, OCG_CONF_CHANNEL_ARCHIVE, ac->channel_id, "Archive channel?", t, "Archive");
        }
        break;
    }
    case OCG_ABOUT_ACT_POST_POLICY:   /* who may post: everyone, or its managers and admins (REQ-398) */
        oca_client_update_channel(ocg_ui_client(), ac->channel_id,
                                  ac->post_policy == OCW_POST_MANAGERS ? OCW_CHUP_POST_EVERYONE : OCW_CHUP_POST_MANAGERS, "");
        break;
    case OCG_ABOUT_ACT_CALL_POLICY: {   /* who can start calls here (REQ-301): one of three */
        ocg_text_field f[1] = { { OCG_FF_CHOICE, "Who can start calls here",
                                  "Everyone in it|Its managers and admins|Nobody", "0" } };
        snprintf(f[0].value, sizeof f[0].value, "%u", (unsigned)(ac->call_policy <= OCW_CALLS_NOBODY ? ac->call_policy : 0));
        if (ocg_modal_form_dialog(hwnd, "Calls in this channel", f, 1)) {
            static const uint8_t OP[3] = { OCW_CHUP_CALLS_EVERYONE, OCW_CHUP_CALLS_MANAGERS, OCW_CHUP_CALLS_NOBODY };
            int k = atoi(f[0].value);
            if (k >= 0 && k < 3) oca_client_update_channel(ocg_ui_client(), ac->channel_id, OP[k], "");
        }
        break;
    }
    case OCG_ABOUT_ACT_FEED_ADD: {   /* a feed to follow (REQ-403) */
        ocg_text_field f[1] = { { OCG_FF_TEXT, "Feed address",
                                  "An RSS or Atom feed's address, starting https:// or http://. New items are posted here.", "" } };
        if (ocg_modal_form_dialog(hwnd, "Add a feed", f, 1) && f[0].value[0])
            oca_client_add_channel_feed(ocg_ui_client(), ac->channel_id, f[0].value);
        break;
    }
    default: break;
    }
}

int ocg_about_feed_remove_at(const oca_channel *ac, float x, float y) {
    if (!ac || !ocg_ui_client()) return 0;
    for (int i = 0; i < g_n_feed_rm; i++)
        if (ocg_draw_in_rect(g_feed_rm[i], x, y)) {
            oca_client_remove_channel_feed(ocg_ui_client(), ac->channel_id, g_feed_rm_id[i]);
            return 1;
        }
    return 0;
}
ocg_rectf ocg_about_feed_add(void) { return g_feed_add; }

int ocg_about_mail_at(ocg_window *hwnd, const oca_channel *ac, float x, float y) {
    if (!ac || !ocg_ui_client()) return 0;
    const struct oca_mail_address *a = &ocg_ui_model()->mail_channel;
    for (int i = 0; i < g_n_mail_hits; i++) {
        const mail_hit_t *h = &g_mail_hits[i];
        if (!ocg_draw_in_rect(h->r, x, y)) continue;
        if (h->kind == MAIL_COPY) { ocg_plat_clipboard_set_text(a->address); ocg_feedback_confirm("Address copied."); }
        else if (h->kind == MAIL_ON) {
            oca_client_mail_address(ocg_ui_client(), (uint8_t)h->arg, ac->channel_id, a->policy, a->allow);
            if (h->arg == OCW_MAIL_RENEW) ocg_feedback_confirm("A new address. The one before works for a day more.");
        } else if (h->arg == OCW_MAIL_LIST) {
            uint64_t cid = ac->channel_id;
            ocg_text_field f[1] = { { OCG_FF_TEXT, "Who may email this channel", "Addresses, or whole domains as @example.com, with commas between.", "" } };
            snprintf(f[0].value, sizeof f[0].value, "%s", a->allow ? a->allow : "");
            if (ocg_modal_form_dialog(hwnd, "Channel email", f, 1) && f[0].value[0]) oca_client_mail_address(ocg_ui_client(), OCW_MAIL_ON, cid, OCW_MAIL_LIST, f[0].value);
        } else oca_client_mail_address(ocg_ui_client(), OCW_MAIL_ON, ac->channel_id, (uint8_t)h->arg, NULL);
        return 1;
    }
    return 0;
}

/* This component's state, as the other components reach it. */
const ocg_wn_links *ocg_about_wn_links(void) { return g_wn_links; }
int ocg_about_n_wn_links(void) { return g_n_wn_links; }
int  ocg_about_whatsnew(void) { return g_whatsnew; }
void ocg_about_whatsnew_set(int on) { g_whatsnew = on; }
void ocg_about_wn_set(int state) { g_wn_state = state; }
float ocg_about_scroll(void) { return g_scroll; }
void  ocg_about_scroll_set(float y) { g_scroll = y; }
float ocg_about_max(void) { return g_max; }
ocg_rectf ocg_about_topic(void) { return g_topic; }
ocg_rectf ocg_about_rename(void) { return g_rename; }
ocg_rectf ocg_about_archive(void) { return g_archive; }
ocg_rectf ocg_about_post_policy(void) { return g_postpol; }
ocg_rectf ocg_about_hooks(void) { return g_hooks; }
ocg_rectf ocg_about_call_policy(void) { return g_callpol; }
ocg_rectf ocg_about_desc(void) { return g_desc; }
ocg_rectf ocg_about_visibility(void) { return g_visibility; }
ocg_rectf ocg_about_props(void) { return g_props; }
