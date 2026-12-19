/* Interactions with an app's blocks, and its views (docs/details/APPS.md §7.2):
 * see appviews.h. What a click does is decided by the element: a button acts
 * (after its confirmation, when it has one); a checkbox or a radio button
 * takes its option; a menu asks which in a form; a picker or an input asks for
 * its value in words, checked as the shared parser checks it. In an input
 * block the value is only kept, for the modal's Submit; anywhere else it is
 * sent to the app at once. */
#include "ocg/appviews.h"

#include "oca/client.h"
#include "oct/blocks.h"
#include "ocg/blocks.h"
#include "ocg/composer.h"
#include "ocg/feedback.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/platform.h"
#include "ocs/port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the views, parsed ---------------------------------------------------------- */

enum { VIEW_CACHE = 4 };
typedef struct { uint64_t id, sig; oct_bk_view v; int ok; unsigned stamp; } view_ent;
static view_ent g_views[VIEW_CACHE];
static unsigned g_view_stamp;

static uint64_t sig_of(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) h = (h ^ *p) * 1099511628211ull;
    return h;
}

static const oct_bk_view *view_parsed(const oca_appview *av) {
    if (!av || !av->json || !av->json[0]) return NULL;
    uint64_t sig = sig_of(av->json);
    view_ent *old = &g_views[0];
    for (int i = 0; i < VIEW_CACHE; i++) {
        view_ent *e = &g_views[i];
        if (e->stamp && e->id == av->id && e->sig == sig) { e->stamp = ++g_view_stamp; return e->ok ? &e->v : NULL; }
        if (e->stamp < old->stamp) old = e;
    }
    if (old->stamp && old->ok) oct_blocks_view_free(&old->v);
    memset(old, 0, sizeof *old);
    char err[160];
    old->id = av->id; old->sig = sig; old->stamp = ++g_view_stamp;
    old->ok = oct_blocks_view_parse(av->json, strlen(av->json), 0, &old->v, err, sizeof err) == 0;
    return old->ok ? &old->v : NULL;
}

/* ---- which view the pane shows ------------------------------------------------------ */

static uint64_t g_home_bot;            /* the Home tab of this bot; 0 the modal */
static uint32_t g_seen_seq;
static uint64_t g_modal_ids[OCA_MODALS_MAX];
static size_t   g_n_modal_ids;
static ocg_rectf g_submit, g_cancel;

static const oca_appview *shown(const oca_model *m) {
    if (!m) return NULL;
    return g_home_bot ? oca_model_home(m, g_home_bot) : oca_model_modal(m);
}

void ocg_appviews_watch(const oca_model *m) {
    if (!m || m->views_seq == g_seen_seq) return;
    g_seen_seq = m->views_seq;
    /* A view no longer held: what was typed in it goes too. */
    for (size_t i = 0; i < g_n_modal_ids; i++) {
        int kept = 0;
        for (size_t k = 0; k < m->n_modals; k++) kept |= m->modals[k].id == g_modal_ids[i];
        if (!kept) ocg_blocks_values_drop(OCG_AV_OWNER(g_modal_ids[i]));
    }
    int opened = m->n_modals > 0 && (g_n_modal_ids == 0 || g_modal_ids[g_n_modal_ids - 1] != m->modals[m->n_modals - 1].id);
    g_n_modal_ids = m->n_modals;
    for (size_t k = 0; k < m->n_modals; k++) g_modal_ids[k] = m->modals[k].id;
    if (opened) {
        g_home_bot = 0;
        ocg_ui_rp_push(OCG_RP_APPVIEW);
    } else if (!m->n_modals && !g_home_bot && ocg_ui_rp_mode() == OCG_RP_APPVIEW) {
        ocg_ui_rp_pop();
    }
    ocg_ui_invalidate();
}

void ocg_appviews_home_open(uint64_t bot) {
    if (!bot || !ocg_ui_client()) return;
    g_home_bot = bot;
    oca_client_app_home(ocg_ui_client(), bot);
    ocg_ui_rp_push(OCG_RP_APPVIEW);
    ocg_ui_invalidate();
}

const char *ocg_appviews_title(const oca_model *m) {
    static char t[128];
    const oca_appview *av = shown(m);
    const oct_bk_view *v = view_parsed(av);
    if (g_home_bot) snprintf(t, sizeof t, "%s", av && av->app_name[0] ? av->app_name : "HOME");
    else snprintf(t, sizeof t, "%s", v && v->title ? v->title : av ? av->app_name : "");
    return t;
}

void ocg_appviews_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    const oca_appview *av = shown(m);
    const oct_bk_view *v = view_parsed(av);
    ocg_blocks_set_rich(ocg_msgtext_blocks_rich);   /* mrkdwn as a message shows it, whether or not one has been drawn yet */
    g_submit = g_cancel = ocg_draw_rf(0, 0, 0, 0);
    float x = reg.left + 14, w = reg.right - reg.left - 26, y = reg.top + 6;
    if (!av || !v) {
        ocg_draw_text(rt, av && av->json && av->json[0] ? "This app's view could not be read." : av ? "Nothing here yet."
                                     : g_home_bot ? "Loading\xE2\x80\xA6" : "Nothing open.",
                      ocg_draw_meta(), ocg_draw_rf(x, y, x + w, y + 22), OCG_COL_FAINT);
        return;
    }
    int modal = !g_home_bot;
    float foot = modal ? OCG_UIS(48.0f) : 0;
    /* What is wrong with it, said first. */
    char lines[8][200];
    int n = oct_blocks_errors(av->errors, &v->doc, lines, 8);
    for (int i = 0; i < n; i++) {
        float h = ocg_draw_text_height(lines[i], ocg_draw_ui(), w);
        ocg_draw_text(rt, lines[i], ocg_draw_ui(), ocg_draw_rf(x, y, x + w, y + h), OCG_COL_DANGER);
        y += h + 4;
    }
    if (n) y += 6;
    ocg_rectf seen = ocg_draw_rf(reg.left, reg.top, reg.right, reg.bottom - foot);
    ocg_blocks_set_clip(&seen);
    ocg_blocks_layout(rt, &v->doc, OCG_AV_OWNER(av->id), x, y, w);
    ocg_blocks_set_clip(NULL);
    if (!modal) return;
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.bottom - foot, reg.right, reg.bottom), OCG_COL_SIDEBAR);
    ocg_draw_fill(rt, ocg_draw_rf(reg.left, reg.bottom - foot, reg.right, reg.bottom - foot + 1), OCG_COL_BORDER);
    float bh = OCG_UIS(30.0f), bw = OCG_UIS(96.0f), by = reg.bottom - foot + (foot - bh) / 2;
    int inputs = 0;
    for (size_t b = 0; b < v->doc.n; b++) inputs |= v->doc.b[b].type == OCT_BK_INPUT;
    if (v->submit || inputs) {
        g_submit = ocg_draw_rf(reg.right - 12 - bw, by, reg.right - 12, by + bh);
        ocg_modal_button(rt, g_submit, v->submit ? v->submit : "Submit", OCG_MB_PRIMARY);
        ocg_draw_control("appview.submit", v->submit ? v->submit : "Submit", g_submit);
    }
    float cr = g_submit.right > 0 ? g_submit.left - 8 : reg.right - 12;
    g_cancel = ocg_draw_rf(cr - bw, by, cr, by + bh);
    ocg_modal_button(rt, g_cancel, v->close ? v->close : "Cancel", OCG_MB_NORMAL);
    ocg_draw_control("appview.cancel", v->close ? v->close : "Cancel", g_cancel);
}

/* ---- submitting --------------------------------------------------------------------- */

/* An element's value as the modal sends it: the person's, else its initial ones. */
static char *value_of(uint64_t owner, size_t b, int el, const oct_bk_el *e) {
    const char *v = ocg_blocks_value(owner, b, el);
    if (v) return strdup(v);
    size_t cap = 1;
    for (size_t i = 0; i < e->n_initial; i++) cap += strlen(e->initial[i]) + 1;
    char *o = calloc(1, cap);
    for (size_t i = 0; o && i < e->n_initial; i++) {
        if (i) strcat(o, "\n");
        strcat(o, e->initial[i]);
    }
    return o;
}

static void submit(const oca_model *m, int closed) {
    const oca_appview *av = shown(m);
    const oct_bk_view *v = view_parsed(av);
    if (!av || !ocg_ui_client()) return;
    char *acc = NULL;
    for (size_t b = 0; !closed && v && b < v->doc.n; b++) {
        /* each input's element: a block's own, or one inside a layout, by its count there */
        size_t all = v->doc.b[b].n_kids ? oct_blocks_n_els(&v->doc.b[b]) : 1;
        for (size_t k = 0; k < all; k++) {
            const oct_bk_block *h = NULL;
            const oct_bk_el *e = oct_blocks_el_at(&v->doc, b, (int)k, &h);
            if (!e || h->type != OCT_BK_INPUT || e != &h->els[0]) continue;
            char *val = value_of(OCG_AV_OWNER(av->id), b, (int)k, e);
            if (val && val[0]) (void)oca_views_value_add(&acc, (unsigned)b, (int)k, val);
            free(val);
        }
    }
    (void)oca_client_view_submit(ocg_ui_client(), av->id, closed, acc ? acc : "");
    free(acc);
}

int ocg_appviews_escape(void) {
    const oca_model *m = ocg_ui_model();
    if (ocg_ui_rp_mode() != OCG_RP_APPVIEW || g_home_bot || !oca_model_modal(m)) return 0;
    submit(m, 1);
    return 1;
}

/* ---- acting on an element ------------------------------------------------------------ */

/* Where a hit's blocks are: a view's (its id) or a message's (its channel and id). */
typedef struct {
    uint64_t owner, view, channel, message;
    size_t   block;
    int      el, opt;
} target;

static target g_pending;               /* an action waiting on its confirmation */
static char  *g_pending_value;

static const oct_bk_doc *doc_of(const oca_model *m, uint64_t owner, target *t) {
    memset(t, 0, sizeof *t);
    t->owner = owner;
    if (owner & (1ull << 63)) {
        t->view = owner & ~(1ull << 63);
        const oca_appview *av = NULL;
        for (size_t i = 0; i < m->n_modals && !av; i++) if (m->modals[i].id == t->view) av = &m->modals[i];
        for (size_t i = 0; i < m->n_homes && !av; i++) if (m->homes[i].id == t->view) av = &m->homes[i];
        const oct_bk_view *v = view_parsed(av);
        return v ? &v->doc : NULL;
    }
    t->message = owner;
    t->channel = ocg_ui_msg_channel_of(owner);
    const oca_msg *msg = ocg_ui_find_msg(oca_model_channel((oca_model *)m, t->channel), owner);
    for (size_t i = 0; !msg && i < m->n_thread_msgs; i++)
        if (m->thread_msgs[i].message_id == owner) msg = &m->thread_msgs[i];
    return msg && msg->blocks ? ocg_blocks_doc(owner, msg->blocks) : NULL;
}

static void send(const target *t, const char *value) {
    if (!ocg_ui_client()) return;
    (void)oca_client_app_action(ocg_ui_client(), t->channel, t->message, t->view, (unsigned)t->block, t->el, value ? value : "");
}

/* A value set: kept; and sent at once unless it waits for a modal's Submit. */
static void took(const target *t, const oct_bk_block *b, const char *value) {
    ocg_blocks_value_set(t->owner, t->block, t->el, value);
    if (b->type != OCT_BK_INPUT || b->dispatch_action) send(t, value);
    ocg_ui_invalidate();
}

/* One field's form, asked until it is answered right or put away. */
static int ask(ocg_window *hwnd, const char *title, ocg_text_field *f, int n) {
    return ocg_modal_form_dialog(hwnd, title, f, n);
}

static void act_select(ocg_window *hwnd, const target *t, const oct_bk_block *b, const oct_bk_el *e, const char *cur) {
    if (!e->n_opts) return;
    const char *title = e->text && e->text[0] ? e->text : b->label ? b->label : "Choose";
    if (e->multi) {
        static ocg_text_field f[OCG_FORM_MAX_FIELDS];
        int n = (int)(e->n_opts < (size_t)OCG_FORM_MAX_FIELDS ? e->n_opts : (size_t)OCG_FORM_MAX_FIELDS);
        memset(f, 0, sizeof f);
        for (int k = 0; k < n; k++) {
            f[k].kind = OCG_FF_CHECK;
            f[k].label = e->opts[k].text ? e->opts[k].text : "";
            snprintf(f[k].value, sizeof f[k].value, "%d", oct_blocks_chosen(e, cur, (size_t)k));
        }
        if (!ask(hwnd, title, f, n)) return;
        char *v = strdup("");
        for (int k = 0; v && k < n; k++) {
            if (f[k].value[0] != '1' || !e->opts[k].value) continue;
            char *g = realloc(v, strlen(v) + strlen(e->opts[k].value) + 2);
            if (!g) break;
            v = g;
            if (v[0]) strcat(v, "\n");
            strcat(v, e->opts[k].value);
        }
        if (v) took(t, b, v);
        free(v);
        return;
    }
    static char hint[4096];
    size_t h = 0;
    int at = 0;
    hint[0] = '\0';
    for (size_t k = 0; k < e->n_opts; k++) {
        char o[160];
        snprintf(o, sizeof o, "%s", e->opts[k].text ? e->opts[k].text : "");
        for (char *p = o; *p; p++) if (*p == '|') *p = '/';
        int w = snprintf(hint + h, sizeof hint - h, "%s%s", k ? "|" : "", o);
        if (w < 0 || (size_t)w >= sizeof hint - h) break;
        h += (size_t)w;
        if (oct_blocks_chosen(e, cur, k)) at = (int)k;
    }
    ocg_text_field f;
    memset(&f, 0, sizeof f);
    f.kind = OCG_FF_SELECT;
    f.label = title;
    f.hint = hint;
    snprintf(f.value, sizeof f.value, "%d", at);
    if (!ask(hwnd, title, &f, 1)) return;
    int k = atoi(f.value);
    if (k < 0 || (size_t)k >= e->n_opts) return;
    if (e->type == OCT_EL_OVERFLOW && e->opts[k].url) (void)ocg_plat_open_link(e->opts[k].url);
    took(t, b, e->opts[k].value ? e->opts[k].value : "");
}

static void act_typed(ocg_window *hwnd, const target *t, const oct_bk_block *b, const oct_bk_el *e, const char *cur) {
    const oca_model *m = ocg_ui_model();
    int pick = e->type == OCT_EL_USERS_SELECT || e->type == OCT_EL_CONVERSATIONS_SELECT || e->type == OCT_EL_CHANNELS_SELECT;
    ocg_text_field f;
    memset(&f, 0, sizeof f);
    f.kind = (e->type == OCT_EL_PLAIN_TEXT_INPUT || e->type == OCT_EL_RICH_TEXT_INPUT) && e->multiline ? OCG_FF_MULTILINE : OCG_FF_TEXT;
    f.label = oct_blocks_prompt(e);
    char why[200] = "";
    /* What it holds now, in the words it is typed in: never an id. */
    if (!pick && e->type != OCT_EL_DATETIMEPICKER) snprintf(f.value, sizeof f.value, "%s", cur ? cur : e->n_initial ? e->initial[0] : "");
    const char *title = b->label ? b->label : e->text ? e->text : f.label;
    static char out[OCT_BK_JSON_MAX / 16];
    for (;;) {
        f.hint = why[0] ? why : (pick && e->multi ? "Several, separated by commas" : NULL);
        if (!ask(hwnd, title, &f, 1)) return;
        int ok = pick ? oca_views_pick(m, e->type, e->multi, f.value, out, sizeof out, why, sizeof why)
                      : oct_blocks_answer(e, f.value, ocs_utc_offset_min(), out, sizeof out, why, sizeof why);
        if (ok == 0) break;
        ocg_modal_form_err_field_set(0);
    }
    took(t, b, out);
}

/* An external select (APPS.md §7.4): what to search for, asked; the app
 * asked for options for it; its answer, when it comes (ocg_appviews_tick),
 * chosen from as a static select's. */
static target   g_opt_target;
static uint32_t g_opt_req;

static void act_external(ocg_window *hwnd, const target *t, const oct_bk_block *b, const oct_bk_el *e) {
    ocg_text_field f;
    memset(&f, 0, sizeof f);
    f.kind = OCG_FF_TEXT;
    f.label = "Search";
    char need[80] = "";
    if (e->min_length) snprintf(need, sizeof need, "Type at least %u character%s", e->min_length, e->min_length == 1 ? "" : "s");
    const char *title = e->text && e->text[0] ? e->text : b->label ? b->label : "Search";
    for (;;) {
        f.hint = need[0] ? need : NULL;
        if (!ask(hwnd, title, &f, 1)) return;
        if (strlen(f.value) >= e->min_length) break;
        ocg_modal_form_err_field_set(0);
    }
    uint32_t req = ocg_ui_client() ? oca_client_app_options(ocg_ui_client(), t->channel, t->message, t->view, (unsigned)t->block,
                                                            t->el, f.value) : 0;
    if (!req) return;
    g_opt_target = *t;
    g_opt_req = req;
}

void ocg_appviews_tick(ocg_window *hwnd) {
    oca_model *m = (oca_model *)ocg_ui_model();
    if (!g_opt_req || !m || ocg_ui_form_open()) return;
    char *json = NULL, why[200];
    if (!oca_model_take_app_options(m, g_opt_req, &json, why, sizeof why)) return;
    g_opt_req = 0;
    target t;
    const oct_bk_doc *d = doc_of(m, g_opt_target.owner, &t);
    t.block = g_opt_target.block; t.el = g_opt_target.el;
    const oct_bk_block *hb = NULL;
    const oct_bk_el *e = d ? ocg_blocks_el(d, t.block, t.el, &hb) : NULL;
    oct_bk_el opts;
    char err[160];
    if (!e || !json || oct_blocks_options_parse(json, strlen(json), 0, &opts, err, sizeof err) != 0) {
        free(json);
        if (e && why[0]) (void)ocg_feedback_failed(why);
        return;
    }
    free(json);
    if (!opts.n_opts) (void)ocg_feedback_failed("Nothing matches that.");
    else {
        opts.multi = e->multi;
        opts.text = e->text ? strdup(e->text) : NULL;
        act_select(hwnd, &t, hb, &opts, ocg_blocks_value(t.owner, t.block, t.el));
    }
    oct_blocks_el_free(&opts);
}

void ocg_appviews_press(ocg_window *hwnd, int i) {
    const oca_model *m = ocg_ui_model();
    if (!m || i < 0 || i >= ocg_blocks_n_hits()) return;
    const ocg_bk_hit h = ocg_blocks_hits()[i];   /* a copy: a form repaints, and the hits with it */
    target t;
    const oct_bk_doc *d = doc_of(m, h.owner, &t);
    if (!d || h.block >= d->n) return;
    t.block = h.block; t.el = h.el; t.opt = h.opt;
    if (h.el <= OCG_BK_STATE_EL) {   /* a block's own view: opened, closed, paged, sorted, filtered */
        if (h.opt == OCG_BK_DO_FILTER) {
            ocg_text_field f;
            memset(&f, 0, sizeof f);
            f.kind = OCG_FF_TEXT;
            f.label = "Rows holding";
            snprintf(f.value, sizeof f.value, "%s", ocg_blocks_state_filter_of(h.owner, h.block, h.el));
            if (ask(hwnd, "Filter the table", &f, 1)) ocg_blocks_state_filter(h.owner, h.block, h.el, f.value);
        } else (void)ocg_blocks_state_press(&h);
        ocg_ui_invalidate();
        return;
    }
    if (h.el == -2) { if (d->b[h.block].url) (void)ocg_plat_open_link(d->b[h.block].url); return; }   /* a video: played where it is */
    const oct_bk_block *b = NULL;
    const oct_bk_el *e = ocg_blocks_el(d, h.block, h.el, &b);
    if (!e) return;
    const char *cur = ocg_blocks_value(t.owner, t.block, t.el);
    switch (e->type) {
    case OCT_EL_FEEDBACK_BUTTONS:
        if (h.opt >= 0 && (size_t)h.opt < e->n_opts) send(&t, e->opts[h.opt].value ? e->opts[h.opt].value : "");
        return;
    case OCT_EL_BUTTON: case OCT_EL_ICON_BUTTON:
        if (e->confirm) {
            free(g_pending_value);
            g_pending = t;
            g_pending_value = NULL;
            ocg_modal_confirm_open(hwnd, OCG_CONF_APP_ACTION, 0, e->confirm->title ? e->confirm->title : "Are you sure?",
                                   e->confirm->text ? e->confirm->text : "", e->confirm->confirm ? e->confirm->confirm : "Confirm");
            return;
        }
        if (e->url) (void)ocg_plat_open_link(e->url);
        send(&t, "");
        return;
    case OCT_EL_CHECKBOXES: case OCT_EL_RADIO_BUTTONS: {
        if (h.opt < 0) return;
        char *v = oct_blocks_toggle(e, cur, h.opt);
        if (v) took(&t, b, v);
        free(v);
        return;
    }
    case OCT_EL_STATIC_SELECT: case OCT_EL_OVERFLOW:
        act_select(hwnd, &t, b, e, cur);
        return;
    case OCT_EL_EXTERNAL_SELECT:
        if (e->n_opts) act_select(hwnd, &t, b, e, cur);
        else act_external(hwnd, &t, b, e);
        return;
    default:
        act_typed(hwnd, &t, b, e, cur);
        return;
    }
}

void ocg_appviews_confirmed(void) {
    if (!g_pending.owner) return;
    const oca_model *m = ocg_ui_model();
    target t;
    const oct_bk_doc *d = m ? doc_of(m, g_pending.owner, &t) : NULL;
    const oct_bk_el *e = d ? ocg_blocks_el(d, g_pending.block, g_pending.el, NULL) : NULL;
    if (e && e->url) (void)ocg_plat_open_link(e->url);
    if (e) send(&g_pending, g_pending_value);
    free(g_pending_value);
    g_pending_value = NULL;
    memset(&g_pending, 0, sizeof g_pending);
}

int ocg_appviews_click(ocg_window *hwnd, float x, float y) {
    const oca_model *m = ocg_ui_model();
    if (ocg_ui_rp_mode() == OCG_RP_APPVIEW && ocg_ui_show_members()) {
        if (ocg_draw_in_rect(g_submit, x, y)) { submit(m, 0); return 1; }
        if (ocg_draw_in_rect(g_cancel, x, y)) { submit(m, 1); return 1; }
    }
    const ocg_bk_hit *h = ocg_blocks_hit_at(x, y);
    if (!h) return 0;
    ocg_appviews_press(hwnd, (int)(h - ocg_blocks_hits()));
    return 1;
}
