/* Admin > Apps (apps.h). The list is the model's (oca_app_view); what each
 * asks for is its `words`, written by the app-core from its manifest, so the
 * two clients say the same. Secrets are taken from the model into this page
 * and wiped on Done. */

#include "ocg/apps.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/modal.h"
#include "ocg/platform.h"
#include "ocg/ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { APB_UPLOAD = 1, APB_APPROVE, APB_DECLINE, APB_UNINSTALL, APB_RUNTIME_ON, APB_RUNTIME_OFF, APB_DETAILS,
       APB_KEY_ADD, APB_KEY_REMOVE, APB_COPY_BOT, APB_COPY_LEVEL, APB_COPY_SIGNING, APB_DONE, APB_CODE, APB_CODE_APPROVE,
       APB_CODE_DECLINE, APB_CODE_BACK, APB_SECRET, APB_HOOK, APB_COPY_HOOK, APB_LINK_END,
       APB_CLIENT_SECRET, APB_COPY_CLIENT };

static ocg_appbtn g_btns[160];
static int        g_n_btns;
static char       g_note[OCW_MANIFEST_ERR_MAX + 128];   /* what the last upload or approval came to */
static int        g_note_bad;
static uint64_t   g_open;                                /* the install whose details are shown */
static char       g_bot[96], g_level[96], g_signing[96], g_client[96]; /* an install's secrets, until Done */
static uint64_t   g_secrets_for;
static char       g_secrets_name[64];
static char       g_hook[300];                           /* an inbound webhook address, until Done */

const ocg_appbtn *ocg_apps_btns(void) { return g_btns; }
int ocg_apps_n_btns(void) { return g_n_btns; }

static void btn(ocg_gfx *rt, ocg_rectf r, const char *label, int danger, int kind, uint64_t id, const char *aid, const char *name) {
    ocg_draw_mem_button(rt, r, label, danger, 0);
    if (g_n_btns >= (int)(sizeof g_btns / sizeof g_btns[0])) return;
    g_btns[g_n_btns] = (ocg_appbtn){ r, kind, id, "", "" };
    snprintf(g_btns[g_n_btns].aid, sizeof g_btns[0].aid, "%s", aid);
    snprintf(g_btns[g_n_btns].name, sizeof g_btns[0].name, "%s", name);
    g_n_btns++;
}

static void wipe(char *s, size_t n) { for (volatile char *z = s; z < s + n; z++) *z = 0; }

void ocg_apps_enter(void) {
    g_note[0] = '\0';
    g_open = 0;
    oca_client_list_apps(ocg_ui_client());
    oca_client_app_delegate(ocg_ui_client(), OCW_APP_DELEGATE_LIST, NULL);
    oca_client_app_links(ocg_ui_client(), 1);   /* everyone's accounts connected to apps */
}

void ocg_apps_tick(void) {
    oca_model *m = (oca_model *)ocg_ui_model();
    if (!m) return;
    if (m->app_secrets_install) {
        oca_model_take_app_secrets(m, g_bot, g_level, g_signing, g_client, sizeof g_bot, &g_secrets_for);
        ocg_ui_invalidate();
    }
    if (m->app_hook_install) {
        oca_model_take_app_hook(m, g_hook, sizeof g_hook, &g_secrets_for);
        ocg_ui_invalidate();
    }
    if (m->app_refusal[0]) {
        char why[sizeof m->app_refusal];
        oca_model_take_app_refusal(m, why, sizeof why);
        snprintf(g_note, sizeof g_note, "Refused: %s", why);
        g_note_bad = 1;
        ocg_ui_invalidate();
    }
}

static const oca_app_view *find(const oca_model *m, uint64_t id, int pending) {
    for (size_t i = 0; m && i < m->n_apps; i++)
        if (m->apps[i].id == id && m->apps[i].pending == pending) return &m->apps[i];
    return NULL;
}

/* A package chosen and sent; what came of it arrives as the list, or a refusal. */
static void upload(ocg_window *hwnd) {
    char path[4096];
    if (!ocg_plat_pick_files(hwnd->sdl, "App packages|*.tar.gz;*.tgz;*.json", 0, path, sizeof path)) return;
    FILE *f = fopen(path, "rb");
    uint8_t *buf = NULL;
    long n = -1;
    if (f && fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0 &&
        n > 0 && (unsigned long)n <= OCW_APP_PACKAGE_MAX && (buf = malloc((size_t)n)) && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf); buf = NULL;
    }
    if (f) fclose(f);
    g_note_bad = !buf;
    if (!buf) snprintf(g_note, sizeof g_note, n > (long)OCW_APP_PACKAGE_MAX ? "That file is larger than a package may be (16 MB)."
                                                                             : "That file could not be read.");
    else if (oca_client_upload_app(ocg_ui_client(), buf, (size_t)n) != 0) { g_note_bad = 1; snprintf(g_note, sizeof g_note, "It could not be sent."); }
    else snprintf(g_note, sizeof g_note, "Uploaded: it waits below for your approval.");
    free(buf);
}

static void key_add(ocg_window *hwnd) {
    ocg_text_field f[1];
    memset(f, 0, sizeof f);
    f[0].kind = OCG_FF_TEXT; f[0].label = "Public key";
    f[0].hint = "The developer's P-256 public key, as PEM or base64. It is trusted from the server's next start.";
    if (!ocg_modal_form_dialog(hwnd, "Add a delegate key", f, 1) || !f[0].value[0]) return;
    oca_client_app_delegate(ocg_ui_client(), OCW_APP_DELEGATE_ADD, f[0].value);
    g_note_bad = 0;
    snprintf(g_note, sizeof g_note, "Key added: packages it signs are trusted once the server restarts.");
}

/* An install by OAuth: the code the app's page shows, looked up; the app and
 * what it asks for arrive in the model (app_code_have). */
static void code_enter(ocg_window *hwnd) {
    ocg_text_field f[1];
    memset(f, 0, sizeof f);
    f[0].kind = OCG_FF_TEXT; f[0].label = "Code";
    f[0].hint = "The eight letters the app's page shows.";
    if (!ocg_modal_form_dialog(hwnd, "Approve an app by code", f, 1) || !f[0].value[0]) return;
    oca_client_app_code(ocg_ui_client(), OCW_APP_CODE_FIND, f[0].value);
    g_note[0] = '\0';
}

/* A secret the app declares, set or removed; the list comes back with its names. */
static void secret_set(ocg_window *hwnd, const oca_app_view *a) {
    ocg_text_field f[2];
    memset(f, 0, sizeof f);
    f[0].kind = OCG_FF_TEXT; f[0].label = "Name";
    f[0].hint = a->secrets_set[0] ? a->secrets_set : "One the app declares, such as API_KEY.";
    f[1].kind = OCG_FF_PASSWORD; f[1].label = "Value";
    f[1].hint = "Empty removes it. Only the app reads it; it is never shown again.";
    if (!ocg_modal_form_dialog(hwnd, "Set a secret", f, 2) || !f[0].value[0]) { wipe(f[1].value, sizeof f[1].value); return; }
    int rc = oca_client_set_app_secret(ocg_ui_client(), a->id, f[0].value, f[1].value);
    wipe(f[1].value, sizeof f[1].value);
    g_note_bad = rc != 0;
    snprintf(g_note, sizeof g_note, rc ? "That name or value is too long." : "Secret saved.");
}

void ocg_apps_press(ocg_window *hwnd, int kind, uint64_t id) {
    const oca_model *m = ocg_ui_model();
    if (!m || !ocg_ui_client()) return;
    const oca_app_view *a = NULL;
    char title[160];
    switch (kind) {
    case APB_UPLOAD: upload(hwnd); break;
    case APB_APPROVE:
        if ((a = find(m, id, 1))) snprintf(g_secrets_name, sizeof g_secrets_name, "%s", a->name);
        oca_client_decide_app(ocg_ui_client(), id, 1);
        g_note[0] = '\0';
        break;
    case APB_DECLINE: oca_client_decide_app(ocg_ui_client(), id, 0); g_note[0] = '\0'; break;
    case APB_UNINSTALL:
        a = find(m, id, 0);
        snprintf(title, sizeof title, "Uninstall %s?", a ? a->name : "this app");
        ocg_modal_confirm_open(hwnd, OCG_CONF_APP_UNINSTALL, id, title,
                               "Its tokens, its connections and its data are deleted, and its bot leaves every conversation. "
                               "What it posted stays.", "Uninstall");
        break;
    case APB_RUNTIME_ON:  oca_client_set_app_runtime(ocg_ui_client(), id, 1); break;
    case APB_RUNTIME_OFF: oca_client_set_app_runtime(ocg_ui_client(), id, 0); break;
    case APB_DETAILS: g_open = g_open == id ? 0 : id; break;
    case APB_KEY_ADD: key_add(hwnd); break;
    case APB_CODE: code_enter(hwnd); break;
    case APB_CODE_APPROVE:
    case APB_CODE_DECLINE:
    case APB_CODE_BACK: {
        oca_model *mm = (oca_model *)m;
        if (kind != APB_CODE_BACK && mm->app_code_have) {
            oca_client_app_code(ocg_ui_client(), kind == APB_CODE_APPROVE ? OCW_APP_CODE_APPROVE : OCW_APP_CODE_DECLINE, mm->app_code);
            if (kind == APB_CODE_APPROVE) snprintf(g_secrets_name, sizeof g_secrets_name, "%s", mm->app_code_app.name);
            g_note_bad = 0;
            snprintf(g_note, sizeof g_note, kind == APB_CODE_APPROVE ? "Approved: the app's page goes on by itself."
                                                                      : "Declined: the app's page says so.");
        }
        oca_model_clear_app_code(mm);
        break;
    }
    case APB_KEY_REMOVE:
        if (id < m->n_app_dels)
            ocg_modal_confirm_open(hwnd, OCG_CONF_APP_KEY_REMOVE, id, "Remove this delegate key?",
                                   "Packages it signs are refused from the server's next start. Apps installed stay.", "Remove");
        break;
    case APB_COPY_BOT:     ocg_plat_clipboard_set_text(g_bot); break;
    case APB_COPY_LEVEL:   ocg_plat_clipboard_set_text(g_level); break;
    case APB_COPY_SIGNING: ocg_plat_clipboard_set_text(g_signing); break;
    case APB_COPY_HOOK:    ocg_plat_clipboard_set_text(g_hook); break;
    case APB_COPY_CLIENT:  ocg_plat_clipboard_set_text(g_client); break;
    case APB_CLIENT_SECRET:
        if ((a = find(m, id, 0))) snprintf(g_secrets_name, sizeof g_secrets_name, "%s", a->name);
        oca_client_rotate_app_client_secret(ocg_ui_client(), id);
        g_note[0] = '\0';
        break;
    case APB_SECRET: if ((a = find(m, id, 0))) secret_set(hwnd, a); break;
    case APB_HOOK:   oca_client_rotate_app_hook(ocg_ui_client(), id); g_note[0] = '\0'; break;
    case APB_LINK_END:
        if (id < m->n_app_links) {
            snprintf(title, sizeof title, "End %.60s's connection for %.60s?", m->app_links[id].app_name, m->app_links[id].user_name);
            ocg_modal_confirm_open(hwnd, OCG_CONF_APP_LINK_END, id, title,
                                   "The app can no longer act on that account. They are not told; the audit log records it.", "End it");
        }
        break;
    case APB_DONE:
        wipe(g_bot, sizeof g_bot); wipe(g_level, sizeof g_level); wipe(g_signing, sizeof g_signing); wipe(g_hook, sizeof g_hook);
        wipe(g_client, sizeof g_client);
        g_secrets_for = 0;
        g_secrets_name[0] = '\0';
        oca_client_list_apps(ocg_ui_client());
        break;
    }
    ocg_ui_invalidate();
}

void ocg_apps_confirmed(int act, uint64_t id) {
    const oca_model *m = ocg_ui_model();
    if (act == OCG_CONF_APP_UNINSTALL) oca_client_uninstall_app(ocg_ui_client(), id);
    else if (act == OCG_CONF_APP_KEY_REMOVE && m && id < m->n_app_dels) {
        oca_client_app_delegate(ocg_ui_client(), OCW_APP_DELEGATE_REMOVE, m->app_dels[id].fingerprint);
        g_note_bad = 0;
        snprintf(g_note, sizeof g_note, "Key removed: packages it signs are refused once the server restarts.");
    } else if (act == OCG_CONF_APP_LINK_END && m && id < m->n_app_links) {
        const oca_app_link_view *l = &m->app_links[id];
        (void)oca_client_app_link_revoke(ocg_ui_client(), l->install_id, l->user_id, l->provider);
    }
}

/* One secret: its name, what it is for, the value and a Copy button. */
static float secret_row(ocg_gfx *rt, float x, float right, float y, const char *label, const char *what, const char *v,
                        int kind, const char *aid) {
    ocg_draw_text(rt, label, ocg_draw_ui_b(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_TEXT);
    ocg_draw_text(rt, what, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right, y + 40), OCG_COL_MUTED);
    ocg_rectf tb = ocg_draw_rf(x, y + 44, right - 100, y + 76);
    ocg_draw_fill_round(rt, tb, OCG_R_CONTROL, OCG_COL_INPUT);
    ocg_draw_stroke_round(rt, tb, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
    ocg_draw_text(rt, v, ocg_draw_ui(), ocg_draw_rf(tb.left + 10, tb.top + 7, tb.right - 10, tb.bottom), OCG_COL_TEXT);
    char nm[64];
    snprintf(nm, sizeof nm, "Copy the %s", label);
    btn(rt, ocg_draw_rf(right - 90, y + 46, right, y + 74), "Copy", 0, kind, 0, aid, nm);
    return y + 88;
}

static void draw_secrets(ocg_gfx *rt, float x, float right, float y) {
    char line[160];
    if (g_hook[0]) {
        ocg_draw_text(rt, "The app's inbound webhook address", ocg_draw_title(), ocg_draw_rf(x, y, right, y + 24), OCG_COL_TEXT);
        y += 28;
        ocg_draw_text(rt, "Copy it into the service that calls the app now: it is not shown again, and the old one has stopped.",
                      ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED);
        y += 30;
        y = secret_row(rt, x, right, y, "address", "Whatever is posted to it is handed to the app.", g_hook, APB_COPY_HOOK,
                       "admin.apps.secret.hook");
        btn(rt, ocg_draw_rf(x, y + 4, x + 90, y + 32), "Done", 0, APB_DONE, 0, "admin.apps.secret.done", "Done");
        return;
    }
    /* Only a client secret: an external app's first upload, or one made anew. */
    if (g_client[0] && !g_bot[0] && !g_level[0] && !g_signing[0])
        snprintf(line, sizeof line, "%s's client secret", g_secrets_name[0] ? g_secrets_name : "The app");
    else snprintf(line, sizeof line, "%s is installed", g_secrets_name[0] ? g_secrets_name : "The app");
    ocg_draw_text(rt, line, ocg_draw_title(), ocg_draw_rf(x, y, right, y + 24), OCG_COL_TEXT);
    y += 28;
    ocg_draw_text(rt, "Copy these into the app's settings now: they are not shown again.", ocg_draw_meta(),
                  ocg_draw_rf(x, y, right, y + 20), OCG_COL_MUTED);
    y += 30;
    if (g_bot[0]) y = secret_row(rt, x, right, y, "bot token", "What it calls the API with, as its bot.", g_bot, APB_COPY_BOT, "admin.apps.secret.bot");
    if (g_level[0]) y = secret_row(rt, x, right, y, "app-level token", "What it opens its socket with.", g_level, APB_COPY_LEVEL, "admin.apps.secret.level");
    if (g_signing[0]) y = secret_row(rt, x, right, y, "signing secret", "What it checks each request's signature with.", g_signing,
                                     APB_COPY_SIGNING, "admin.apps.secret.signing");
    if (g_client[0]) y = secret_row(rt, x, right, y, "client secret", "What its own install page exchanges a code with, by OAuth.",
                                    g_client, APB_COPY_CLIENT, "admin.apps.secret.client");
    btn(rt, ocg_draw_rf(x, y + 4, x + 90, y + 32), "Done", 0, APB_DONE, 0, "admin.apps.secret.done", "Done");
}

/* An install by OAuth, its code entered: the app, what it asks for and where
 * it returns, to approve or decline. */
static void draw_code(ocg_gfx *rt, const oca_model *m, float x, float right, float y) {
    const oca_app_view *a = &m->app_code_app;
    char line[400];
    if (m->app_code_as_me) snprintf(line, sizeof line, "Let %s act as you?", a->name);
    else snprintf(line, sizeof line, "Install %s %s?", a->name, a->version);
    ocg_draw_text(rt, line, ocg_draw_title(), ocg_draw_rf(x, y, right, y + 24), OCG_COL_TEXT);
    y += 28;
    snprintf(line, sizeof line, m->app_code_as_me ? "It asked from its own page to act as you, and returns to %.300s once you decide."
                                                  : "It asked to be installed from its own page, and returns to %.300s once you decide.",
             m->app_code_redirect);
    float lh = ocg_draw_text_height(line, ocg_draw_meta(), right - x);
    ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y, right, y + lh), OCG_COL_MUTED);
    y += lh + 10;
    float wh = ocg_draw_text_height(a->words, ocg_draw_meta(), right - x - 12);
    ocg_draw_text(rt, a->words, ocg_draw_meta(), ocg_draw_rf(x + 12, y, right, y + wh), OCG_COL_TEXT);
    y += wh + 14;
    btn(rt, ocg_draw_rf(x, y, x + 100, y + 28), "Approve", 0, APB_CODE_APPROVE, 0, "admin.apps.code.approve", "Approve the app");
    btn(rt, ocg_draw_rf(x + 110, y, x + 210, y + 28), "Decline", 1, APB_CODE_DECLINE, 0, "admin.apps.code.decline", "Decline the app");
    btn(rt, ocg_draw_rf(x + 220, y, x + 320, y + 28), "Back", 0, APB_CODE_BACK, 0, "admin.apps.code.back", "Back to the apps");
}

void ocg_apps_draw(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_btns = 0;
    float x = body.left + 20, right = body.right - 20, y = body.top + 14;
    char aid[OCG_ACC_AID_MAX], nm[96], line[512];
    if (g_secrets_for) { draw_secrets(rt, x, right, y); return; }
    if (m->app_code_have) { draw_code(rt, m, x, right, y); return; }
    btn(rt, ocg_draw_rf(x, y, x + 150, y + 28), "Upload package", 0, APB_UPLOAD, 0, "admin.apps.upload", "Upload an app package");
    btn(rt, ocg_draw_rf(x + 160, y, x + 330, y + 28), "Add delegate key", 0, APB_KEY_ADD, 0, "admin.apps.key.add", "Add a delegate key");
    btn(rt, ocg_draw_rf(x + 340, y, x + 490, y + 28), "Approve by code", 0, APB_CODE, 0, "admin.apps.code", "Approve an app by code");
    if (g_note[0]) ocg_draw_text(rt, g_note, ocg_draw_meta(), ocg_draw_rf(x + 504, y + 4, right, y + 26), g_note_bad ? OCG_COL_DANGER : OCG_COL_MUTED);
    y += 42;
    if (!m->apps_have) { ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom), "Loading apps."); return; }

    /* Each row's height first, so every one can be scrolled to: an upload out
     * of reach could not be approved or declined. */
    float wtext = right - x - 230;
    float all = 0;
    for (size_t i = 0; i < m->n_apps; i++) {
        const oca_app_view *a = &m->apps[i];
        all += 52 + (a->pending || g_open == a->id ? ocg_draw_text_height(a->words, ocg_draw_meta(), wtext) + 10 : 0);
        if (!a->pending && g_open == a->id) all += 40;
    }
    all += 70 + 40 * (float)m->n_app_dels;
    all += 70 + 48 * (float)(m->app_links_all ? m->n_app_links : 0);
    ocg_rectf list = ocg_draw_rf(body.left, y - 6, body.right, body.bottom);
    ocg_draw_ovl_use(OCG_OVL_APPS);
    y = ocg_draw_ovl_begin(rt, list, all + 12);
    if (!m->n_apps)
        ocg_draw_text(rt, "No apps yet. An app is installed from a package signed with this workspace's key "
                          "(openchimed --sign-app on the server) or with a delegate key below.",
                      ocg_draw_meta(), ocg_draw_rf(x, y, right, y + 40), OCG_COL_MUTED), y += 52;
    for (size_t i = 0; i < m->n_apps; i++) {
        const oca_app_view *a = &m->apps[i];
        int open = a->pending || g_open == a->id;
        float wh = open ? ocg_draw_text_height(a->words, ocg_draw_meta(), wtext) + 10 : 0, rowh = 52 + wh;
        /* Under its details: an in-workspace app's secrets and webhook; an
         * external app's OAuth client secret, made anew. */
        int services = !a->pending && g_open == a->id;
        if (services) rowh += 40;
        char when[24] = "";
        ocg_ui_rel_time(a->at_ms, when, sizeof when);
        if (a->pending && a->update) snprintf(line, sizeof line, "%s: an update from %s to %s, waiting for approval", a->name, a->installed_version, a->version);
        else if (a->pending) snprintf(line, sizeof line, "%s %s: waiting for approval", a->name, a->version);
        else snprintf(line, sizeof line, "%s %s", a->name, a->version);
        ocg_draw_text(rt, line, ocg_draw_ui_b(), ocg_draw_rf(x, y, right - 230, y + 20), OCG_COL_TEXT);
        if (a->pending) snprintf(line, sizeof line, "uploaded %s  \xC2\xB7  signed by %.40s", when, a->signer);
        else if (a->quarantined_at_ms && !a->runtime_on) snprintf(line, sizeof line, "stopped after running over its limits  \xC2\xB7  installed %s", when);
        else snprintf(line, sizeof line, "%s  \xC2\xB7  installed %s", a->in_workspace ? (a->runtime_on ? "runs here" : "runs here, turned off")
                                                                                     : "runs elsewhere", when);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 20, right - 230, y + 40),
                      a->quarantined_at_ms && !a->runtime_on ? OCG_COL_DANGER : OCG_COL_MUTED);
        if (open) ocg_draw_text(rt, a->words, ocg_draw_meta(), ocg_draw_rf(x + 12, y + 44, x + 12 + wtext, y + 44 + wh), OCG_COL_TEXT);
        if (y + 6 >= list.top && y + 32 <= list.bottom) {
            const char *k = a->pending ? "upload" : "app";
            if (a->pending) {
                snprintf(aid, sizeof aid, "admin.%s.%llu.approve", k, (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "Approve %.60s", a->name);
                btn(rt, ocg_draw_rf(right - 210, y + 6, right - 110, y + 32), a->update ? "Update" : "Install", 0, APB_APPROVE, a->id, aid, nm);
                snprintf(aid, sizeof aid, "admin.%s.%llu.decline", k, (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "Decline %.60s", a->name);
                btn(rt, ocg_draw_rf(right - 100, y + 6, right, y + 32), "Decline", 1, APB_DECLINE, a->id, aid, nm);
            } else {
                snprintf(aid, sizeof aid, "admin.app.%llu.details", (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "%s what %.60s may do", open ? "Hide" : "Show", a->name);
                btn(rt, ocg_draw_rf(right - 320, y + 6, right - 220, y + 32), open ? "Hide" : "Details", 0, APB_DETAILS, a->id, aid, nm);
                if (a->in_workspace) {
                    snprintf(aid, sizeof aid, "admin.app.%llu.%s", (unsigned long long)a->id, a->runtime_on ? "off" : "on");
                    snprintf(nm, sizeof nm, "%s %.60s", a->runtime_on ? "Turn off" : "Turn on", a->name);
                    btn(rt, ocg_draw_rf(right - 210, y + 6, right - 110, y + 32), a->runtime_on ? "Turn off" : "Turn on", 0,
                        a->runtime_on ? APB_RUNTIME_OFF : APB_RUNTIME_ON, a->id, aid, nm);
                }
                snprintf(aid, sizeof aid, "admin.app.%llu.uninstall", (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "Uninstall %.60s", a->name);
                btn(rt, ocg_draw_rf(right - 100, y + 6, right, y + 32), "Uninstall", 1, APB_UNINSTALL, a->id, aid, nm);
            }
        }
        if (services && !a->in_workspace) {
            float sy = y + 52 + wh;
            ocg_draw_text(rt, "Its client secret is what its own install page exchanges a code with.", ocg_draw_meta(),
                          ocg_draw_rf(x + 12, sy + 6, right - 260, sy + 26), OCG_COL_MUTED);
            if (sy + 4 >= list.top && sy + 30 <= list.bottom) {
                snprintf(aid, sizeof aid, "admin.app.%llu.client_secret", (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "Make a new client secret for %.60s", a->name);
                btn(rt, ocg_draw_rf(right - 250, sy + 2, right, sy + 28), "New client secret", 0, APB_CLIENT_SECRET, a->id, aid, nm);
            }
        } else if (services) {
            float sy = y + 52 + wh;
            snprintf(line, sizeof line, "Secrets set: %s", a->secrets_set[0] ? a->secrets_set : "none");
            ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x + 12, sy + 6, right - 400, sy + 26), OCG_COL_MUTED);
            if (sy + 4 >= list.top && sy + 30 <= list.bottom) {
                snprintf(aid, sizeof aid, "admin.app.%llu.secret", (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "Set a secret of %.60s", a->name);
                btn(rt, ocg_draw_rf(right - 390, sy + 2, right - 260, sy + 28), "Set a secret", 0, APB_SECRET, a->id, aid, nm);
                snprintf(aid, sizeof aid, "admin.app.%llu.hook", (unsigned long long)a->id);
                snprintf(nm, sizeof nm, "%s an inbound webhook address for %.60s", a->hook_set ? "Replace" : "Make", a->name);
                btn(rt, ocg_draw_rf(right - 250, sy + 2, right, sy + 28), a->hook_set ? "New webhook address" : "Make a webhook address", 0,
                    APB_HOOK, a->id, aid, nm);
            }
        }
        y += rowh;
    }
    /* The delegate keys: whose packages are trusted besides the workspace's own. */
    y += 10;
    ocg_draw_text(rt, "Delegate keys", ocg_draw_ui_b(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_TEXT);
    ocg_draw_text(rt, m->n_app_dels ? "Packages signed with these keys can be installed, as well as those signed with this workspace's own."
                                    : "None: only packages signed with this workspace's own key can be installed.",
                  ocg_draw_meta(), ocg_draw_rf(x, y + 20, right, y + 40), OCG_COL_MUTED);
    y += 48;
    for (uint16_t i = 0; i < m->n_app_dels; i++) {
        const oca_app_delegate_view *d = &m->app_dels[i];
        snprintf(line, sizeof line, "%s  \xC2\xB7  %s", d->fingerprint, d->trusted ? "trusted" : "trusted from the server's next start");
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 6, right - 110, y + 26), OCG_COL_TEXT);
        if (y + 4 >= list.top && y + 30 <= list.bottom) {
            snprintf(aid, sizeof aid, "admin.apps.key.%u.remove", (unsigned)i);
            snprintf(nm, sizeof nm, "Remove the key %.60s", d->fingerprint);
            btn(rt, ocg_draw_rf(right - 100, y + 2, right, y + 28), "Remove", 1, APB_KEY_REMOVE, i, aid, nm);
        }
        y += 40;
    }
    /* Everyone's accounts connected to apps (APPS.md §10.4), each ended here. */
    y += 10;
    ocg_draw_text(rt, "Accounts connected to apps", ocg_draw_ui_b(), ocg_draw_rf(x, y, right, y + 20), OCG_COL_TEXT);
    ocg_draw_text(rt, m->app_links_all && m->n_app_links ? "What people let apps act on for them." : "None connected.",
                  ocg_draw_meta(), ocg_draw_rf(x, y + 20, right, y + 40), OCG_COL_MUTED);
    y += 48;
    for (uint16_t i = 0; m->app_links_all && i < m->n_app_links; i++) {
        const oca_app_link_view *l = &m->app_links[i];
        char when[24] = "";
        ocg_ui_rel_time(l->at_ms, when, sizeof when);
        snprintf(line, sizeof line, "%s  \xC2\xB7  %s  \xC2\xB7  %s  \xC2\xB7  connected %s", l->user_name, l->app_name, l->provider, when);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(x, y + 6, right - 110, y + 26), OCG_COL_TEXT);
        if (y + 4 >= list.top && y + 30 <= list.bottom) {
            snprintf(aid, sizeof aid, "admin.apps.link.%u.end", (unsigned)i);
            snprintf(nm, sizeof nm, "End %.40s's %.40s connection for %.40s", l->app_name, l->provider, l->user_name);
            btn(rt, ocg_draw_rf(right - 100, y + 2, right, y + 28), "End", 1, APB_LINK_END, i, aid, nm);
        }
        y += 48;
    }
    ocg_draw_ovl_end(rt, list);
}
