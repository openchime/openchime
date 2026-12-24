/* Workspaces: signing in -- the card, its fields and the flow (REQ-263,
 * REQ-020). */

#include "ocg/workspaces.h"
#include "ocg/workspaces.priv.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/prefs.h"
#include "ocg/summary.h"
#include "ocg/feedback.h"
#include "ocg/ui.h"
#include "ocg/voice.h"

#include "oca/lookup.h"

/* ---- sign-in view (REQ-263/020) -------------------------------------
 * Slack signs in in two steps — workspace address first, credentials once the
 * workspace is known — and does it *in the app window*. We match that shape,
 * not Slack's credential mechanism: their email/magic-code/SSO path has no
 * OpenChime equivalent (no mail path; local auth is username+password, ARCH-59;
 * no SAML by design, REQ-027). The step-1 ocg_field is exactly OpenChime's DNS
 * workspace resolution (REQ-010/011), which is why the split fits so naturally.
 *
 * This replaces a pre-window GDI popup that could not show an error, could not
 * retry, and could not be returned to after sign-out. The behaviour mirrors the
 * TUI's proven run_login() loop (libs/octui/src/ocui/main.c) so the two clients agree on
 * wording and on what happens after a failure — but the TUI can block in
 * await_auth() and the GUI's UI thread cannot, so the wait is a state machine
 * driven from the tick (on_tick) instead. */
#define SI_W        380.0f        /* card width */

typedef struct { float x0, y0, w, h, fx, fw, fields_y; } si_geom;

/* Card geometry, derived once so ocg_workspaces_draw_signin() and ocg_ui_layout_signin() cannot drift
 * (they must agree on the ocg_field rects to the pixel — the fields sit on top of the
 * chrome the painter draws). Height grows with the error row and the step, so an
 * error can never overlap the button below it. */
#define SI_NOTE_H 48.0f

static int si_browser_count(void);
static int si_has_local(void);
static void si_get(ocg_field *e, char *out, size_t cap);
static void signin_start(ocg_window *hwnd, const char *source_id, const char *invite, const char *reset);
static void ask_trust_cert(ocg_window *hwnd, const char *ws, const char *fp_hex,
                           const uint8_t *der, size_t der_len, int changed);
static void lookup_start(ocg_window *hwnd, int then, const char *ws, int ask);
static void lookup_drop(void);

static uint32_t g_err_seq;

static int   g_si_overlay;

static char  g_si_invite[OCG_WORKSPACES_SI_INVITE_CAP];

static ocg_rectf g_si_invite_link;

static ocg_rectf g_si_reset_link;  /* "Have a reset code?" */

static char  g_si_sub[300];    /* step 2's subtitle as drawn */

static ocg_rectf g_si_cancel;      /* overlay sign-in: back to the live workspace */

static char  g_si_ws[256];        /* the workspace string as typed */

static char  g_si_host[256];      /* resolved host (step 1 output) */

static char  g_si_fp[96];         /* ... and the fingerprint it published, if any */

static int   g_si_port;

static char  g_si_err[OCG_WORKSPACES_SI_ERR_CAP];       /* inline error under the active field */

static int   g_si_remember = 1;   /* gates whether the session token is persisted */

static int   g_si_advanced;

static ocg_rectf g_si_adv_link;
static ocg_rectf g_si_ws_box;      /* the workspace input as drawn, suffix chip and all */
static oca_client *g_si_cancelled; /* the attempt the person cancelled, until it ends */
static uint64_t   g_si_link_opened_ms; /* when the browser was given the current link */

static int   g_si_connecting;     /* awaiting auth: fields hidden, spinner text */

/* Finding the workspace and asking how it signs people in (lookup.h), off this
 * thread, while the card says "Connecting to <host>" and offers Cancel; then
 * the step that goes on with what it found, and what that step needs. */
enum { SI_THEN_SUBMIT, SI_THEN_KNOWN, SI_THEN_SERVED, SI_THEN_RESUME };
static oca_lookup *g_si_lookup;
static int   g_si_then;
static char  g_si_name[300];      /* the server as the card names it while waiting */
static char  g_si_then_user[128]; /* KNOWN: the account to fill in */
static char  g_si_then_invite[OCG_WORKSPACES_SI_INVITE_CAP];   /* SERVED */
static char *g_si_then_token;     /* RESUME: the browser's result, wiped once used */

static ocg_rectf g_si_btn;   /* hit-boxes */

static ocg_rectf g_si_remember_box;

static ocg_rectf g_si_back;

static oca_signin_source g_si_src[8];

static int      g_si_nsrc;

static int      g_si_browser;        /* the attempt in flight is a browser sign-in */

static uint32_t g_si_opened_seq;     /* the model's signin_seq whose URL was opened */

static ocg_rectf    g_si_browser_btn[8]; /* step 2: one per browser source, as g_si_src */

static ocg_rectf    g_si_wait_cancel;    /* while waiting for the browser */

static ocg_rectf    g_si_wait_copy;      /* ...and the link, for a browser that did not open */

static int      g_si_open_failed;    /* the platform could not open the browser */

static uint64_t g_si_copied_at;      /* when the link was last copied, for the card's note */

/* Show or hide the sign-in fields drawn over the chrome ocg_workspaces_draw_signin() paints
 * (ocg_ui_layout_signin, below). */
/* The managed suffix beside the workspace field: not in advanced mode, and only
 * beside what it would be added to (oca_workspace_takes_suffix). */
static int si_suffix_applies(void) {
    if (g_si_advanced || !ocg_field_si_e_ws()) return 0;
    char typed[320];
    si_get(ocg_field_si_e_ws(), typed, sizeof typed);
    return oca_workspace_takes_suffix(typed, oca_default_suffix());
}

int ocg_workspaces_si_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)f; (void)ctrl; (void)shift;
    if (key == OCG_KEY_RETURN) { ocg_workspaces_signin_submit(ocg_bars_main()); return 1; }
    if (key == OCG_KEY_ESCAPE) {
        /* Esc undoes the last step: the wait for the server or the browser, as
         * its Cancel does; the second step, back to the address; the card
         * itself, over a workspace already open. */
        if (g_si_connecting) ocg_workspaces_si_cancel_wait(ocg_bars_main());
        else if (ocg_workspaces_si_step() == 2) ocg_workspaces_signin_back(ocg_bars_main());
        else ocg_workspaces_signin_cancel(ocg_bars_main());
        return 1;
    }
    return 0;
}

void ocg_workspaces_si_ws_changed(ocg_field *f) { (void)f; ocg_ui_layout_signin(ocg_bars_main()); }

static si_geom si_layout(float W, float H) {
    si_geom g;
    g.w  = SI_W;
    g.x0 = W / 2 - SI_W / 2;
    float pad = 28;
    g.fx = g.x0 + pad;
    g.fw = SI_W - 2 * pad;

    float head = 26 + 52 + 30 + 30;              /* mark + heading + subheading */
    int   nfields = (ocg_workspaces_si_step() == 1) ? 1 : 0;
    /* Waiting on the browser: the message, the link, Copy, its note, Cancel. */
    float body = g_si_connecting ? (g_si_browser ? 196.0f + (g_si_open_failed ? 34.0f : 0.0f) : 110.0f)
               : (float)nfields * 62.0f
                 + (ocg_workspaces_si_step() == 2 ? SI_NOTE_H : 0.0f)   /* where the password goes */
                 + (g_si_err[0] ? 34.0f : 0.0f)
                 + (ocg_workspaces_si_step() == 1 ? 26.0f : 0.0f)   /* advanced-options link */
                 + (ocg_workspaces_si_step() == 2 ? 30.0f : 0.0f)   /* remember-me row */
                 + 40.0f + 24.0f                      /* button + bottom pad */
                 + (ocg_workspaces_si_step() == 2 ? 50.0f * (float)si_browser_count() : 0.0f)   /* browser buttons */
                 + (ocg_workspaces_si_step() == 2 ? 26.0f + 22.0f : 0.0f)   /* back + signup links */
                 + (ocg_workspaces_si_step() == 2 && si_has_local() ? 22.0f : 0.0f)   /* reset-code link */
                 + (g_si_overlay ? 24.0f : 0.0f);            /* cancel row */
    g.h  = head + body;
    g.y0 = (H - g.h) / 2; if (g.y0 < 24) g.y0 = 24;
    g.fields_y = g.y0 + head;
    return g;
}

/* How many browser sources: the relay, and each of the operator's own providers. */
static int si_browser_count(void) {
    int n = 0;
    for (int i = 0; i < g_si_nsrc; i++) n += g_si_src[i].kind != OCW_SOURCE_LOCAL;
    return n;
}

static int si_has_local(void) {
    for (int i = 0; i < g_si_nsrc; i++)
        if (g_si_src[i].kind == OCW_SOURCE_LOCAL) return 1;
    return 0;
}

void ocg_workspaces_draw_signin(ocg_gfx *rt, float W, float H) {
    si_geom g = si_layout(W, H);
    float cx = W / 2, x0 = g.x0, y0 = g.y0;

    ocg_rectf card = ocg_draw_rf(x0, y0, x0 + SI_W, y0 + g.h);
    ocg_draw_fill_round(rt, ocg_draw_rf(card.left + 2, card.top + 4, card.right + 2, card.bottom + 4), OCG_R_OVERLAY, OCG_COL_RAIL);
    ocg_draw_fill_round(rt, card, OCG_R_OVERLAY, OCG_COL_SIDEBAR);
    ocg_draw_stroke_round(rt, card, OCG_R_OVERLAY, OCG_COL_BORDER, 1.0f);

    float fx = g.fx, fw = g.fw, y = y0 + 26;

    /* Mark: the accent rounded square the rail uses for the workspace avatar. */
    ocg_rectf mark = ocg_draw_rf(cx - 18, y, cx + 18, y + 36);
    ocg_draw_fill_round(rt, mark, OCG_R_AVATAR_LG, OCG_COL_ACCENT);
    ocg_draw_text(rt, "O", ocg_draw_avatar(), mark, OCG_COL_ON_ACCENT);
    y += 52;

    ocg_draw_display()->align = ST_ALIGN_CENTER;
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    char head[288];
    if (ocg_workspaces_si_step() == 1) snprintf(head, sizeof head, "Sign in to OpenChime");
    else                snprintf(head, sizeof head, "Sign in to %s", g_si_ws);
    ocg_draw_text(rt, head, ocg_draw_display(), ocg_draw_rf(x0 + 12, y, x0 + SI_W - 12, y + 30), OCG_COL_TEXT);
    y += 30;
    if (ocg_workspaces_si_step() == 2) {
        /* The heading already names the workspace; repeat the endpoint only when
         * it says something the heading does not (a NAMED workspace resolving to
         * a host). "Sign in to 127.0.0.1:8443" over "127.0.0.1:8443" was the same
         * string twice. */
        char sub[300]; oca_hostport(g_si_host, g_si_port, sub, sizeof sub);
        /* Nothing in its place when it would only repeat the heading: the card's
         * buttons and the note below say where the sign-in goes, and a stand-in
         * subtitle said "Continue in your browser" over the relay's button saying
         * the same. */
        snprintf(g_si_sub, sizeof g_si_sub, "%s", strcmp(head + 11, sub) ? sub : "");
        ocg_draw_text(rt, g_si_sub, ocg_draw_meta(), ocg_draw_rf(x0 + 12, y, x0 + SI_W - 12, y + 20), OCG_COL_MUTED);
    } else if (!g_si_connecting) {
        ocg_draw_text(rt, "Enter your workspace address", ocg_draw_meta(),
                  ocg_draw_rf(x0 + 12, y, x0 + SI_W - 12, y + 20), OCG_COL_MUTED);
    }
    ocg_draw_display()->align = ST_ALIGN_LEFT;
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    y += 30;

    /* While connecting the fields are hidden and the card says so — the wait is
     * the whole content, so there is nothing to mis-click. */
    if (g_si_connecting) {
        const oca_model *sm = ocg_workspaces_si_client() ? oca_client_model(ocg_workspaces_si_client()) : NULL;
        int waiting = g_si_browser && sm && sm->signin_url[0];
        char line[340];
        /* Back from the browser, the server is being told who signed in;
         * before that, it has yet to answer. */
        if (g_si_lookup || (g_si_browser && !g_si_opened_seq)) snprintf(line, sizeof line, "Connecting to %s\xE2\x80\xA6", g_si_name);
        else snprintf(line, sizeof line, "Signing in\xE2\x80\xA6");
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, waiting ? (g_si_open_failed ? "Your browser did not open." : "Finish signing in in your browser\xE2\x80\xA6")
                              : line,
                  ocg_draw_ui(), ocg_draw_rf(x0, y + 24, x0 + SI_W, y + 52), OCG_COL_MUTED);
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        g_si_btn = g_si_remember_box = g_si_back = g_si_adv_link = g_si_ws_box = ocg_draw_rf(0, 0, 0, 0);
        memset(g_si_browser_btn, 0, sizeof g_si_browser_btn);
        g_si_wait_copy = ocg_draw_rf(0, 0, 0, 0);
        /* A wait that can last minutes needs a way out that is on the screen,
         * and the link itself: a browser that did not open, or is not the one
         * the person wants, is still a page they can reach by pasting. */
        {
            float cy = y + 64;
            if (waiting) {
                int copied = g_si_copied_at && ocg_ui_now_ms() - g_si_copied_at < 2500;
                ocg_draw_meta()->align = ST_ALIGN_CENTER;
                if (g_si_open_failed)
                    ocg_draw_text(rt, "Open the sign-in link in a browser yourself.", ocg_draw_meta_w(),
                              ocg_draw_rf(fx, cy - 6, fx + fw, cy + 30), OCG_COL_MUTED), cy += 34;
                /* The link itself, so what is copied is in view: its host and
                 * path, the query (nonce, redirect) elided. */
                {
                    char shown[160]; const char *q = strchr(sm->signin_url, '?');
                    size_t n = q ? (size_t)(q - sm->signin_url) : strlen(sm->signin_url);
                    if (n > sizeof shown - 3) n = sizeof shown - 3;
                    snprintf(shown, sizeof shown, "%.*s%s", (int)n, sm->signin_url, q ? "\xE2\x80\xA6" : "");
                    ocg_draw_text(rt, shown, ocg_draw_meta(), ocg_draw_rf(fx, cy, fx + fw, cy + 20), OCG_COL_MUTED);
                    cy += 26;
                }
                /* The button: a clipboard glyph and its label, centred together. */
                g_si_wait_copy = ocg_draw_rf(fx, cy, fx + fw, cy + 22);
                {
                    const char *label = "Copy sign-in link  (Ctrl+C)";
                    float tw = ocg_draw_text_width(label, ocg_draw_meta()), icon = 12.0f, gap = 7.0f;
                    float x = fx + (fw - (icon + gap + tw)) / 2;
                    ocg_composer_draw_clipboard_icon(rt, ocg_draw_rf(x, cy + 3, x + icon, cy + 19), OCG_COL_ACCENT);
                    ocg_draw_meta()->align = ST_ALIGN_LEFT;
                    ocg_draw_text(rt, label, ocg_draw_meta(), ocg_draw_rf(x + icon + gap, cy, fx + fw, cy + 22), OCG_COL_ACCENT);
                    ocg_draw_meta()->align = ST_ALIGN_CENTER;
                }
                cy += 24;
                /* A moment's confirmation under the button; the button itself
                 * does not change. */
                if (copied) ocg_draw_text(rt, "Copied to the clipboard", ocg_draw_meta(), ocg_draw_rf(fx, cy, fx + fw, cy + 20), OCG_COL_MUTED);
                cy += 26;
                ocg_draw_meta()->align = ST_ALIGN_LEFT;
            }
            g_si_wait_cancel = ocg_draw_rf(fx, cy, fx + fw, cy + 22);
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, "Cancel  (Esc)", ocg_draw_meta(), g_si_wait_cancel, OCG_COL_ACCENT);
            ocg_draw_control("signin.cancel", "Cancel", g_si_wait_cancel);
            if (g_si_wait_copy.right > g_si_wait_copy.left) ocg_draw_control("signin.copy", "Copy sign-in link", g_si_wait_copy);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        }
        return;
    }
    g_si_wait_cancel = g_si_wait_copy = ocg_draw_rf(0, 0, 0, 0);

    /* Field chrome. The fields are drawn on these same rects. */
    const char *labels[1] = { "Workspace" }; int nfields = ocg_workspaces_si_step() == 1 ? 1 : 0;
    if (ocg_workspaces_si_step() == 2) {
        ocg_draw_text(rt, "Your username and password go into the workspace's own sign-in page, "
                      "which opens in your browser.", ocg_draw_meta_w(), ocg_draw_rf(fx, y, fx + fw, y + SI_NOTE_H - 6),
                  OCG_COL_MUTED);
        y += SI_NOTE_H;
    }
    for (int i = 0; i < nfields; i++) {
        ocg_draw_text(rt, labels[i], ocg_draw_meta(), ocg_draw_rf(fx, y, fx + fw, y + 18), OCG_COL_MUTED);
        ocg_rectf box = ocg_draw_rf(fx, y + 20, fx + fw, y + 52);
        ocg_draw_control("signin.workspace", labels[i], box);
        g_si_ws_box = box;
        ocg_draw_fill_round(rt, box, OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, box, OCG_R_CONTROL, g_si_err[0] ? OCG_COL_DANGER : ocg_field_focus() == ocg_field_si_e_ws() ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
        {
            /* Room for the ".openchime.io" chip at the right edge, while it is
             * drawn, so typed text can never run under it. */
            float sw = (ocg_workspaces_si_step() == 1 && si_suffix_applies()) ? 8 + 7.0f * (float)(strlen(oca_default_suffix()) + 1) : 0;
            if (ocg_field_si_e_ws()) ocg_field_draw(rt, ocg_field_si_e_ws(), ocg_draw_rf(box.left + 12, box.top, box.right - 12 - sw, box.bottom), OCG_COL_TEXT);
        }
        /* Managed mode: the service suffix is chrome, not something to type --
         * and only beside what it would be added to. An address, a port or a
         * dotted name is reached as typed, and the suffix after it read as part
         * of the name. */
        if (ocg_workspaces_si_step() == 1 && si_suffix_applies()) {
            char suf[80]; snprintf(suf, sizeof suf, ".%s", oca_default_suffix());
            ocg_draw_meta()->align = ST_ALIGN_RIGHT;
            ocg_draw_text(rt, suf, ocg_draw_meta(), ocg_draw_rf(fx, y + 20, fx + fw - 12, y + 52), OCG_COL_MUTED);
            ocg_draw_meta()->align = ST_ALIGN_LEFT;
        }
        y += 62;
    }

    if (g_si_err[0]) {
        char line[208]; snprintf(line, sizeof line, "\xE2\x9A\xA0 %s", g_si_err);
        ocg_draw_text(rt, line, ocg_draw_meta(), ocg_draw_rf(fx, y, fx + fw, y + 34), OCG_COL_DANGER);
        y += 34;
    }

    if (ocg_workspaces_si_step() == 1) {
        g_si_adv_link = ocg_draw_rf(fx, y, fx + fw, y + 20);
        ocg_draw_text(rt, g_si_advanced ? "\xE2\x86\x90 Use a workspace name"
                                    : "Advanced options",
                  ocg_draw_meta(), g_si_adv_link, OCG_COL_ACCENT);
        ocg_draw_control("signin.advanced", g_si_advanced ? "Use a workspace name" : "Advanced options", g_si_adv_link);
        y += 26;
    } else {
        g_si_adv_link = ocg_draw_rf(0, 0, 0, 0);
    }

    if (ocg_workspaces_si_step() == 2) {
        /* Remember me — a drawn checkbox, matching the rest of the shell rather
         * than dropping a native BUTTON into an otherwise drawn card. */
        g_si_remember_box = ocg_draw_rf(fx, y + 2, fx + 16, y + 18);
        ocg_draw_fill_round(rt, g_si_remember_box, OCG_R_CONTROL, g_si_remember ? OCG_COL_ACCENT : OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_si_remember_box, OCG_R_CONTROL,
                     g_si_remember ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
        if (g_si_remember)
            ocg_draw_text(rt, "\xE2\x9C\x93", ocg_draw_meta(), ocg_draw_rf(fx + 2, y, fx + 18, y + 20), OCG_COL_ON_ACCENT);
        ocg_draw_text(rt, "Remember me", ocg_draw_meta(), ocg_draw_rf(fx + 24, y, fx + fw, y + 20), OCG_COL_MUTED);
        ocg_draw_control("signin.remember", g_si_remember ? "Remember me, on" : "Remember me, off", g_si_remember_box);
        y += 30;
    }

    g_si_btn = ocg_draw_rf(fx, y, fx + fw, y + 40);
    ocg_draw_fill_round(rt, g_si_btn, OCG_R_CONTROL, OCG_COL_ACCENT);
    ocg_draw_ui()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, ocg_workspaces_si_step() == 1 ? "Continue" : "Sign in", ocg_draw_ui(), g_si_btn, OCG_COL_ON_ACCENT);
    ocg_draw_control("signin.submit", ocg_workspaces_si_step() == 1 ? "Continue" : "Sign in", g_si_btn);
    ocg_draw_ui()->align = ST_ALIGN_LEFT;
    y += 50;

    /* One control per source the workspace offers: the password form above, and
     * beneath it a quieter button for each browser source -- the relay, and each
     * of the operator's own providers -- labelled in the daemon's words. */
    memset(g_si_browser_btn, 0, sizeof g_si_browser_btn);
    for (int i = 0; ocg_workspaces_si_step() == 2 && i < g_si_nsrc && i < 8; i++) {
        if (g_si_src[i].kind == OCW_SOURCE_LOCAL) continue;
        g_si_browser_btn[i] = ocg_draw_rf(fx, y, fx + fw, y + 40);
        ocg_draw_fill_round(rt, g_si_browser_btn[i], OCG_R_CONTROL, OCG_COL_INPUT);
        ocg_draw_stroke_round(rt, g_si_browser_btn[i], OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
        ocg_draw_ui()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, g_si_src[i].label, ocg_draw_ui(), g_si_browser_btn[i], OCG_COL_TEXT);
        {
            char aid[64];
            snprintf(aid, sizeof aid, "signin.source.%s", g_si_src[i].id);
            ocg_draw_control(aid, g_si_src[i].label, g_si_browser_btn[i]);
        }
        ocg_draw_ui()->align = ST_ALIGN_LEFT;
        y += 50;
    }

    if (ocg_workspaces_si_step() == 2) {
        g_si_back = ocg_draw_rf(fx, y, fx + fw, y + 20);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "\xE2\x86\x90 Use a different workspace", ocg_draw_meta(), g_si_back, OCG_COL_ACCENT);
        ocg_draw_control("signin.back", "Use a different workspace", g_si_back);
        /* the only way to turn an invite into an account used to be the
         * command line. Signup is its own small form rather than three more
         * fields on this card, which would push the layout around for a path
         * most people take once. */
        g_si_invite_link = ocg_draw_rf(fx, y + 22, fx + fw, y + 42);
        ocg_draw_text(rt, "Have an invite? Create an account", ocg_draw_meta(),
                  g_si_invite_link, OCG_COL_MUTED);
        ocg_draw_control("signin.invite", "Create an account", g_si_invite_link);
        /* An administrator's reset is a code, entered here: this app opens the
         * page that takes it through its own connection (AUTH.md §2). */
        g_si_reset_link = si_has_local() ? ocg_draw_rf(fx, y + 44, fx + fw, y + 64) : ocg_draw_rf(0, 0, 0, 0);
        if (si_has_local()) {
            ocg_draw_text(rt, "Have a reset code? Set a new password", ocg_draw_meta(), g_si_reset_link, OCG_COL_MUTED);
            ocg_draw_control("signin.reset", "Set a new password", g_si_reset_link);
        }
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    } else {
        g_si_back = ocg_draw_rf(0, 0, 0, 0);
        g_si_invite_link = ocg_draw_rf(0, 0, 0, 0);
        g_si_reset_link = ocg_draw_rf(0, 0, 0, 0);
    }

    /* A way out, when there is somewhere to go back to. Esc does it too, but a
     * modal card with no visible exit is a trap. Inside the card: below it the
     * text landed on whatever the transcript happened to be showing. */
    if (g_si_overlay) {
        g_si_cancel = ocg_draw_rf(fx, card.bottom - 28, fx + fw, card.bottom - 6);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, "Cancel  (Esc)", ocg_draw_meta(), g_si_cancel, OCG_COL_MUTED);
        ocg_draw_control("signin.close", "Cancel", g_si_cancel);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    } else {
        g_si_cancel = ocg_draw_rf(0, 0, 0, 0);
    }
}

/* Read a sign-in field's text as UTF-8. */
static void si_get(ocg_field *e, char *out, size_t cap) {
    snprintf(out, cap, "%s", e ? e->buf : "");
}

void ocg_workspaces_reset_session(void) {
    if (ocg_ui_client()) {
        /* Retire this workspace's slot as well: leaving it behind would keep a
         * freed client in the array for the switcher and the tick loop. */
        for (int i = 0; i < ocg_workspaces_n_wss(); i++)
            if (ocg_workspaces_wss()[i].client == ocg_ui_client()) {
                for (int k = i; k + 1 < ocg_workspaces_n_wss(); k++) ocg_workspaces_wss()[k] = ocg_workspaces_wss()[k + 1];
                ocg_workspaces_n_wss_set(ocg_workspaces_n_wss() - 1);
                break;
            }
        ocg_composer_ws_active_set(-1);
        ocg_workspaces_n_notify_hw_set(0);      /* slot indices just shifted */
        ocg_voice_listen_drop_player();     /* the player borrows bytes the core is about to free */
        ocg_composer_dict_forget(ocg_ui_client());
        ocg_composer_ftray_forget(ocg_ui_client());
        oca_client_stop(ocg_ui_client());
        ocg_ui_client_set(NULL);
    }
    ocg_ui_sel_set(0); ocg_history_scroll_set(0); ocg_workspaces_post_auth_set(0); ocg_prefs_read_set(0); ocg_msgtext_has_sel_set(0);
    ocg_ui_n_backfilled_set(0); ocg_ui_more_open_set(0); ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_submenu_close();
    ocg_composer_edit_msg_set(0); ocg_feedback_fb()->n = 0; ocg_workspaces_err_seen()[0] = '\0'; g_err_seq = 0;
}

void ocg_workspaces_signin_begin_known(ocg_window *hwnd, const char *ws, const char *user) {
    ocg_ui_close_overlays();
    ocg_workspaces_signin_begin(hwnd, ws, user);
    if (!ws || !ws[0]) return;
    /* Step 1 is skipped, so its question is asked here: a workspace that takes no
     * passwords goes to the browser, not to a password form it cannot use. An
     * unreachable one falls through to the form, which reports it on submit. */
    snprintf(g_si_then_user, sizeof g_si_then_user, "%s", user ? user : "");
    lookup_start(hwnd, SI_THEN_KNOWN, ws, 1);
}

static void known_found(ocg_window *hwnd, int n) {
    const char *user = g_si_then_user;
    g_si_nsrc = n;
    if (g_si_nsrc == OCA_PROBE_UNTRUSTED) {
        /* On the address step while the certificate is put to the person; trusting
         * it comes back here (ocg_workspaces_cert_trust_run). */
        g_si_nsrc = 0;
        snprintf(g_si_err, sizeof g_si_err, "the server's certificate was not trusted");
        ocg_ui_invalidate();
        return;
    }
    if (g_si_nsrc < 0) g_si_nsrc = 0;
    if (g_si_nsrc > 0 && !si_has_local() && si_browser_count() == 1) { ocg_workspaces_signin_start_browser(hwnd, NULL, NULL); return; }
    ocg_workspaces_si_step_set(2);
    ocg_ui_layout_signin(hwnd);
    /* Set the account AFTER the step-2 layout has shown the field. ocg_workspaces_signin_begin
     * fills it while step 1 still has it hidden, which did not stick. */
    if (ocg_field_si_e_user() && user[0]) ocg_field_set(ocg_field_si_e_user(), user);
    if (ocg_field_si_e_pass()) ocg_field_focus_set(ocg_field_si_e_pass());
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_cancel(ocg_window *hwnd) {
    if (!g_si_overlay || !ocg_ui_client()) return;
    lookup_drop();
    if (ocg_workspaces_si_client()) { ocg_composer_dict_forget(ocg_workspaces_si_client()); oca_client_stop(ocg_workspaces_si_client()); ocg_workspaces_si_client_set(NULL); }
    g_si_connecting = 0; g_si_err[0] = '\0'; g_si_invite[0] = '\0';
    g_si_overlay = 0;
    ocg_ui_view_set(OCG_VIEW_HOME);
    ocg_ui_layout_signin(hwnd);
    ocg_composer_layout_composer(hwnd);
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_begin_add(ocg_window *hwnd) {
    ocg_ui_close_overlays();
    /* The current workspace is left completely alone — still connected, still
     * rendered behind the card. It is parked only if the new sign-in succeeds. */
    ocg_workspaces_signin_begin(hwnd, NULL, NULL);
}

void ocg_workspaces_signin_begin(ocg_window *hwnd, const char *ws, const char *user) {
    /* Overlay exactly when there is something worth keeping on screen. Covers
     * every caller: cold start and a last-workspace sign-out have no client and
     * get the full-window card; adding or re-entering a workspace has one and
     * gets the card over the live shell. */
    g_si_overlay = (ocg_ui_client() != NULL);
    lookup_drop();
    ocg_ui_view_set(OCG_VIEW_SIGNIN);
    ocg_workspaces_si_step_set(1); g_si_connecting = 0; g_si_err[0] = '\0';
    snprintf(g_si_ws, sizeof g_si_ws, "%s", ws ? ws : "");
    /* A remembered "chat.acme.com", "127.0.0.1:8443" or "[::1]:8443" is a
     * self-hosted address, so open on the ocg_field that can actually hold it. */
    g_si_advanced = (g_si_ws[0] && (strchr(g_si_ws, '.') || strchr(g_si_ws, ':') ||
                                    strchr(g_si_ws, '['))) ? 1 : 0;
    if (ocg_field_si_e_ws())
        ocg_field_si_e_ws()->placeholder = g_si_advanced ? "chat.example.com or host:port" : "your-workspace";
    if (ocg_field_si_e_ws())   ocg_field_set(ocg_field_si_e_ws(), g_si_ws);
    if (ocg_field_si_e_user()) ocg_field_set(ocg_field_si_e_user(), user ? user : "");
    if (ocg_field_si_e_pass()) ocg_field_set(ocg_field_si_e_pass(), "");
    ocg_ui_layout_signin(hwnd);
    ocg_composer_layout_composer(hwnd);        /* hides the composer + find box for this view */
    if (ocg_field_si_e_ws()) ocg_field_focus_set(ocg_field_si_e_ws());
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_back(ocg_window *hwnd) {
    ocg_workspaces_si_step_set(1); g_si_connecting = 0; g_si_err[0] = '\0';
    ocg_ui_layout_signin(hwnd);
    if (ocg_field_si_e_ws()) ocg_field_focus_set(ocg_field_si_e_ws());
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_set_advanced(ocg_window *hwnd, int on) {
    g_si_advanced = on;
    g_si_err[0] = '\0';
    if (ocg_field_si_e_ws()) ocg_field_si_e_ws()->placeholder = on ? "chat.example.com or host:port" : "your-workspace";
    ocg_ui_layout_signin(hwnd);
    if (ocg_field_si_e_ws()) ocg_field_focus_set(ocg_field_si_e_ws());
    ocg_ui_invalidate();
}

/* Fail the in-flight attempt: drop the client, return to the credential step
 * with `why`, and clear the password — the ocg_field that needs re-entering. */
static void signin_fail(ocg_window *hwnd, const char *why) {
    /* Copy the reason BEFORE stopping the client: callers pass m->last_error,
     * which lives in the model that oca_client_stop() frees (oca_model_free +
     * free(c)). Reading it afterwards is a use-after-free — it silently produced
     * an empty error, which is exactly the silence this item exists to remove. */
    char tmp[192];
    snprintf(tmp, sizeof tmp, "%s", (why && why[0]) ? why : "sign-in failed");
    /* The core reports a rejected credential as the terse "auth failed"; say what
     * the TUI says, since that is the wording a user can act on. */
    if (strstr(tmp, "auth failed"))
        snprintf(tmp, sizeof tmp, g_si_browser ? "sign-in failed: try again"
                                               : "sign-in failed: check your username and password");

    if (ocg_workspaces_si_client()) { ocg_composer_dict_forget(ocg_workspaces_si_client()); oca_client_stop(ocg_workspaces_si_client()); ocg_workspaces_si_client_set(NULL); }
    g_si_connecting = 0; g_si_browser = 0;
    /* Back to the credentials — or, where the workspace takes no passwords, to
     * the step that has something on it. */
    ocg_workspaces_si_step_set((g_si_nsrc > 0 && !si_has_local()) ? 1 : 2);
    snprintf(g_si_err, sizeof g_si_err, "%s", tmp);
    if (ocg_field_si_e_pass()) ocg_field_set(ocg_field_si_e_pass(), "");
    ocg_ui_layout_signin(hwnd);
    if (ocg_field_si_e_pass()) ocg_field_focus_set(ocg_field_si_e_pass());
    ocg_ui_invalidate();
}

/* The address step's answer. */
static void submit_found(ocg_window *hwnd, oca_resolve_status st, int n) {
    /* Same statuses and wording as the TUI's sign-in box, so the two clients
     * describe an unresolvable workspace identically. */
    if (st == OCA_RESOLVE_BAD_WORKSPACE) {
        snprintf(g_si_err, sizeof g_si_err, "invalid workspace '%s'", g_si_ws); goto redraw;
    }
    if (st == OCA_RESOLVE_BAD_METADATA) {
        /* It exists and it answered; what it published is wrong. Saying "not
         * found" here sends an operator to their DNS, which is fine. */
        snprintf(g_si_err, sizeof g_si_err,
                 "'%s' publishes discovery metadata that is not valid", g_si_ws); goto redraw;
    }
    if (st != OCA_RESOLVE_OK) {
        snprintf(g_si_err, sizeof g_si_err,
                 "'%s' not found: does not resolve in DNS", g_si_ws); goto redraw;
    }
    if (n == OCA_PROBE_VERSION) {
        snprintf(g_si_err, sizeof g_si_err, "this app and that server are different versions");
        goto redraw;
    }
    if (n == OCA_PROBE_UNTRUSTED) {
        snprintf(g_si_err, sizeof g_si_err, "the server's certificate was not trusted");
        goto redraw;
    }
    if (n == OCA_PROBE_UNPUBLISHED) {
        snprintf(g_si_err, sizeof g_si_err, "%s", OCA_UNPUBLISHED_SENTENCE);
        goto redraw;
    }
    if (n <= 0) { snprintf(g_si_err, sizeof g_si_err, "could not reach %.200s", g_si_host); goto redraw; }
    g_si_nsrc = n;
    if (!si_has_local() && si_browser_count() == 1) { ocg_workspaces_signin_start_browser(hwnd, NULL, NULL); return; }
    ocg_workspaces_si_step_set(2);
    ocg_ui_layout_signin(hwnd);
    if (ocg_field_si_e_user()) ocg_field_focus_set(ocg_field_si_e_user());
redraw:
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_submit(ocg_window *hwnd) {
    if (g_si_connecting) return;        /* Enter, while it waits: nothing to submit twice */
    g_si_err[0] = '\0';
    if (ocg_workspaces_si_step() == 1) {
        si_get(ocg_field_si_e_ws(), g_si_ws, sizeof g_si_ws);
        if (!g_si_ws[0]) { snprintf(g_si_err, sizeof g_si_err,
                                    "enter a workspace (domain or name)"); goto redraw; }
        lookup_start(hwnd, SI_THEN_SUBMIT, g_si_ws, 1);
        return;
    }

    /* A local account signs in on the workspace's own page, in the browser
     * (AUTH.md §8.10): no password is typed into this app. */
    ocg_workspaces_signin_start_browser(hwnd, OCW_SOURCE_ID_LOCAL, NULL);
    return;
redraw:
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_start_browser(ocg_window *hwnd, const char *source_id, const char *invite) {
    g_si_open_failed = 0; g_si_copied_at = 0;
    signin_start(hwnd, source_id, invite, NULL);
}

void ocg_workspaces_signin_start_reset(ocg_window *hwnd, const char *reset) {
    signin_start(hwnd, OCW_SOURCE_ID_LOCAL, NULL, reset);
}

static void signin_start(ocg_window *hwnd, const char *source_id, const char *invite, const char *reset) {
    g_si_err[0] = '\0';
    snprintf(ocg_ui_host(), OCG_UI_HOST_CAP, "%s", g_si_host);
    ocg_menu_port_set(g_si_port);
    ocg_workspaces_ws_key(g_si_ws, ocg_workspaces_cur_ws(), OCG_WORKSPACES_CUR_WS_CAP);
    ocg_workspaces_cred()[0] = '\0';
    ocg_workspaces_si_client_set(reset ? oca_client_start_reset(ocg_workspaces_cur_ws(), ocg_ui_host(), ocg_menu_port(), reset, ocg_ui_store_path(), ocg_workspaces_secret(),
                                                g_si_remember, g_si_fp)
                        : oca_client_start_signin(ocg_workspaces_cur_ws(), ocg_ui_host(), ocg_menu_port(), "", source_id, invite,
                                                 ocg_ui_store_path(), ocg_workspaces_secret(), g_si_remember, g_si_fp));
    if (!ocg_workspaces_si_client()) {
        snprintf(g_si_err, sizeof g_si_err, "could not start the client");
        ocg_ui_invalidate();
        return;
    }
    g_si_browser = 1;
    g_si_opened_seq = 0;
    g_si_connecting = 1;
    ocg_ui_layout_signin(hwnd);
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_served(ocg_window *hwnd, const char *ws, const char *invite) {
    snprintf(g_si_then_invite, sizeof g_si_then_invite, "%s", invite ? invite : "");
    lookup_start(hwnd, SI_THEN_SERVED, ws, 0);
}

static void served_found(ocg_window *hwnd) {
    char invite[sizeof g_si_then_invite];
    snprintf(invite, sizeof invite, "%s", g_si_then_invite);
    g_si_fp[0] = '\0';
    /* An invitation makes a local account, so it goes to the local source's
     * pages even where the daemon also offers another (a demo workspace's
     * relay, AUTH.md §8.12); without one, the daemon names the way in. */
    ocg_workspaces_signin_start_browser(hwnd, invite[0] ? OCW_SOURCE_ID_LOCAL : NULL, invite[0] ? invite : NULL);
}

void ocg_workspaces_signin_resume(ocg_window *hwnd, const char *ws, const char *token) {
    lookup_start(hwnd, SI_THEN_RESUME, ws, 0);
    if (g_si_lookup) g_si_then_token = strdup(token);
}

static void resume_found(ocg_window *hwnd, const char *token) {
    char source[64] = "", verifier[OCA_SIGNIN_VERIFIER_LEN + 1] = "";
    if (!oca_signin_unstash(source, sizeof source, verifier, sizeof verifier)) {
        snprintf(g_si_err, sizeof g_si_err, "the sign-in did not start in this tab");
        ocg_ui_invalidate();
        return;
    }
    g_si_fp[0] = '\0';
    g_si_err[0] = '\0';
    snprintf(ocg_ui_host(), OCG_UI_HOST_CAP, "%s", g_si_host);
    ocg_menu_port_set(g_si_port);
    ocg_workspaces_ws_key(g_si_ws, ocg_workspaces_cur_ws(), OCG_WORKSPACES_CUR_WS_CAP);
    ocg_workspaces_cred()[0] = '\0';
    oca_signin_result res = { source, verifier, token, NULL };
    ocg_workspaces_si_client_set(oca_client_start_signin_result(ocg_workspaces_cur_ws(), ocg_ui_host(), ocg_menu_port(), &res, ocg_ui_store_path(), ocg_workspaces_secret(),
                                                g_si_remember, g_si_fp));
    oca_signin_wipe(verifier, sizeof verifier);
    if (!ocg_workspaces_si_client()) { snprintf(g_si_err, sizeof g_si_err, "could not start the client"); ocg_ui_invalidate(); return; }
    g_si_browser = 0;
    g_si_opened_seq = 0;
    g_si_connecting = 1;
    ocg_ui_layout_signin(hwnd);
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_open_url(const char *url) {
    if (!url || (SDL_strncasecmp(url, "https://", 8) && SDL_strncasecmp(url, "http://", 7))) return;
    /* A browser that does not open -- none installed, a locked-down desktop, a
     * remote session -- leaves the person a link to copy (the card offers it
     * either way) and is told so rather than left waiting. */
    g_si_open_failed = !ocg_plat_open_signin(url);
    if (g_si_open_failed) ocg_ui_invalidate();
}

void ocg_workspaces_signin_copy_link(void) {
    const oca_model *sm = ocg_workspaces_si_client() ? oca_client_model(ocg_workspaces_si_client()) : NULL;
    if (!sm || !sm->signin_url[0]) return;
    ocg_plat_clipboard_set_text(sm->signin_url);
    g_si_copied_at = ocg_ui_now_ms();
    ocg_ui_invalidate();
}

static void lookup_drop(void) {
    oca_lookup_end(g_si_lookup);
    g_si_lookup = NULL;
    if (g_si_then_token) { oca_signin_wipe(g_si_then_token, strlen(g_si_then_token)); free(g_si_then_token); g_si_then_token = NULL; }
}

/* Look `ws` up and go on with `then`; with `ask`, how it signs people in too.
 * Its certificate is judged first, before anything is typed. */
static void lookup_start(ocg_window *hwnd, int then, const char *ws, int ask) {
    lookup_drop();
    if (ws != g_si_ws) snprintf(g_si_ws, sizeof g_si_ws, "%s", ws);
    oca_lookup_name(g_si_ws, g_si_name, sizeof g_si_name);
    char key[256]; ocg_workspaces_ws_key(g_si_ws, key, sizeof key);
    unsigned char fp[32];
    int have = ocg_workspaces_trust_load(key, fp);
    g_si_then = then;
    g_si_browser = 0; g_si_opened_seq = 0; g_si_nsrc = 0;
    g_si_lookup = oca_lookup_start(g_si_ws, ask, have ? fp : NULL);
    g_si_connecting = g_si_lookup != NULL;
    if (!g_si_lookup) snprintf(g_si_err, sizeof g_si_err, "could not start the client");
    else ocg_field_focus_set(NULL);
    ocg_ui_layout_signin(hwnd);
    ocg_ui_invalidate();
}

/* A certificate nobody vouches for is put to the person; trusting it files the
 * trust and runs the step `resume` again, which looks it up with it. */
static void lookup_ask_trust(ocg_window *hwnd, const oca_cert_seen *seen, int resume) {
    ocg_trust *t = ocg_workspaces_trust();
    unsigned char fp[32];
    memset(t, 0, sizeof *t);
    ocg_workspaces_ws_key(g_si_ws, t->key, sizeof t->key);
    snprintf(t->fp, sizeof t->fp, "%s", seen->fp_hex);
    snprintf(t->ws, sizeof t->ws, "%s", g_si_ws);
    snprintf(t->user, sizeof t->user, "%s", resume == OCG_TRUST_KNOWN ? g_si_then_user : "");
    t->resume = resume;
    ask_trust_cert(hwnd, g_si_ws, seen->fp_hex, seen->der, seen->der_len, ocg_workspaces_trust_load(t->key, fp));
}

/* What the lookup found, once it has, and the step that was waiting for it. */
static void lookup_poll(ocg_window *hwnd) {
    const oca_lookup_result *r = oca_lookup_done(g_si_lookup);
    if (!r) return;
    oca_lookup *l = g_si_lookup;
    g_si_lookup = NULL;                 /* the step may start another */
    char *token = g_si_then_token;
    g_si_then_token = NULL;
    g_si_connecting = 0;
    oca_resolve_status st = r->status;
    int n = r->n, then = g_si_then;
    if (st == OCA_RESOLVE_OK) {
        snprintf(g_si_host, sizeof g_si_host, "%s", r->ep.host);
        g_si_port = r->ep.port;
        /* What the workspace published, kept for the connection that signs in,
         * which is made in a later step (ARCH-10). */
        snprintf(g_si_fp, sizeof g_si_fp, "%s", r->ep.fingerprint);
        memcpy(g_si_src, r->src, sizeof g_si_src);
    }
    ocg_ui_layout_signin(hwnd);
    if (ocg_workspaces_si_step() == 1 && ocg_field_si_e_ws()) ocg_field_focus_set(ocg_field_si_e_ws());
    if (st == OCA_RESOLVE_OK && n == OCA_PROBE_UNTRUSTED)
        lookup_ask_trust(hwnd, &r->seen, then == SI_THEN_KNOWN ? OCG_TRUST_KNOWN : OCG_TRUST_SUBMIT);
    if (then == SI_THEN_SUBMIT || st != OCA_RESOLVE_OK) submit_found(hwnd, st, n);
    else if (then == SI_THEN_KNOWN) known_found(hwnd, n);
    else if (then == SI_THEN_SERVED) served_found(hwnd);
    else if (token) resume_found(hwnd, token);
    if (token) { oca_signin_wipe(token, strlen(token)); free(token); }
    oca_lookup_end(l);
    ocg_ui_invalidate();
}

void ocg_workspaces_signin_poll(ocg_window *hwnd) {
    if (g_si_lookup) { lookup_poll(hwnd); return; }
    const oca_model *m = ocg_workspaces_si_client() ? oca_client_model(ocg_workspaces_si_client()) : NULL;
    if (!m) return;
    /* A certificate to judge first. While it is being read the attempt waits,
     * with no deadline; declined, that is the failure; trusted, the attempt goes
     * on, and the refusal it reported is not one. */
    static oca_client *cert_for;
    static uint32_t cert_seen;
    if (cert_for != ocg_workspaces_si_client()) { cert_for = ocg_workspaces_si_client(); cert_seen = 0; }
    ocg_workspaces_cert_tick(hwnd, ocg_workspaces_si_client(), g_si_ws, &cert_seen);
    int judged = ocg_workspaces_trust()->client && ocg_workspaces_trust()->client == ocg_workspaces_si_client();
    if (judged && ocg_ui_confirm_open() && ocg_modal_confirm_act() == OCG_CONF_CERT_TRUST) {
        return;
    }
    if (judged && !ocg_workspaces_trust()->answered) {
        ocg_workspaces_trust()->client = NULL;
        signin_fail(hwnd, "the server's certificate was not trusted");
        return;
    }
    if (m->authed) {
        /* Authenticated: NOW park whatever workspace was on screen and make this
         * the active one. Doing it here rather than at submit is what let the
         * previous workspace stay live and visible throughout. */
        ocg_workspaces_ws_save_active();
        ocg_ui_client_set(ocg_workspaces_si_client()); ocg_workspaces_si_client_set(NULL);
        ocg_ui_sel_set(0); ocg_history_scroll_set(0); ocg_workspaces_post_auth_set(0); ocg_prefs_read_set(0); ocg_msgtext_has_sel_set(0);
        ocg_ui_n_backfilled_set(0); ocg_composer_edit_msg_set(0); ocg_feedback_fb()->n = 0; ocg_workspaces_err_seen()[0] = '\0';
        g_si_overlay = 0;
        g_si_connecting = 0;
        g_si_browser = 0;
        g_si_err[0] = '\0';
        ocg_ui_view_set(OCG_VIEW_HOME);
        ocg_workspaces_ws_register();               /* the client exists; give it a slot */
        if (g_si_remember) {
            /* The book keeps who signed in: nobody typed a name here, so it is
             * taken from the roster once it lists this user (ocg_workspaces_remember_tick). */
            ocg_workspaces_remember_workspace(g_si_ws, NULL);
            snprintf(ocg_workspaces_remember_ws, sizeof ocg_workspaces_remember_ws, "%s", g_si_ws);
        }
        if (ocg_field_si_e_pass()) ocg_field_set(ocg_field_si_e_pass(), "");   /* don't keep it in a control */
        ocg_ui_layout_signin(hwnd);
        ocg_composer_layout_composer(hwnd);
        ocg_ui_invalidate();
        return;
    }
    if (m->last_error[0] && !m->connected && !(judged && m->error_seq == ocg_workspaces_trust()->err_seq)) {
        signin_fail(hwnd, m->last_error);
        return;
    }
    if (g_si_browser && m->signin_url[0]) {
        /* The person is in their browser, for which the core gives them five
         * minutes. Each URL is opened once. */
        if (g_si_opened_seq != m->signin_seq) {
            g_si_opened_seq = m->signin_seq;
            g_si_link_opened_ms = ocg_ui_now_ms();
            ocg_workspaces_signin_open_url(m->signin_url);
            ocg_ui_invalidate();
        }
    }
}

void ocg_workspaces_show_secret(ocg_window *owner, const char *title, const char *what,
                        const char *token, const char *note) {
    static char label[192];
    ocg_text_field f[1] = { { OCG_FF_TEXT, "", "", "" } };
    snprintf(f[0].value, sizeof f[0].value, "%s", token ? token : "");
    ocg_ui_copy_to_clipboard(owner, token ? token : "");
    snprintf(label, sizeof label, "%s, copied to your clipboard", what);
    f[0].label = label;
    f[0].hint  = note;
    ocg_modal_form_dialog(owner, title, f, 1);
}

void ocg_workspaces_show_invitation(ocg_window *owner, const oca_model *m) {
    /* The daemon's own web client opened with the token (REQ-026): a link a
     * browser anywhere can follow, so only where the pages open directly; one
     * through this client's tunnel would work here alone. */
    char link[1200] = "";
    if (!m->invite_email[0] && oca_client_pages_direct(ocg_ui_client())) {
        char q[160];
        snprintf(q, sizeof q, "invite=%s", m->invite_token);
        if (oca_client_open_page(ocg_ui_client(), "app/", q, link, sizeof link) != 0) link[0] = '\0';
    }
    ocg_text_field f[1] = { { OCG_FF_MULTILINE, "Invitation, copied to your clipboard", "", "" } };
    if (!oca_model_invitation_text(m, ocg_workspaces_cur_ws(), link[0] ? link : NULL, f[0].value, sizeof f[0].value)) return;
    char crlf[2 * sizeof f[0].value]; size_t o = 0;
    for (const char *q = f[0].value; *q && o + 2 < sizeof crlf; q++) {
        if (*q == '\n') crlf[o++] = '\r';
        crlf[o++] = *q;
    }
    crlf[o] = '\0';
    ocg_ui_copy_to_clipboard(owner, crlf);
    f[0].hint = m->invite_email[0]
        ? "Send it to the person you invited. Nothing else is needed: signing in as that "
          "address uses the invitation."
        : m->invite_uses == 1
        ? "Send it to the person you invited. The token works once and is not shown again. "
          "Make a new invite if it is lost."
        : "Send it to the people you invited. It is not shown again. Admin > Invites shows "
          "how many have used it, and revokes it.";
    ocg_modal_form_dialog(owner, m->invite_email[0] ? "Invitation created"
                     : m->invite_uses == 1 ? "Invite created" : "Invite link created", f, 1);
}

/* Several invited at once: one invitation for all of them, copied, naming who
 * was invited and who was not. */
void ocg_workspaces_show_invitations(ocg_window *owner, const oca_model *m) {
    int made = oca_model_invite_batch_created(m);
    ocg_text_field f[1] = { { OCG_FF_MULTILINE, "Invitation, copied to your clipboard", "", "" } };
    if (!oca_model_invitation_batch_text(m, ocg_workspaces_cur_ws(), f[0].value, sizeof f[0].value)) return;
    oca_model_invite_batch_end((oca_model *)m);
    char crlf[2 * sizeof f[0].value]; size_t o = 0;
    for (const char *q = f[0].value; *q && o + 2 < sizeof crlf; q++) {
        if (*q == '\n') crlf[o++] = '\r';
        crlf[o++] = *q;
    }
    crlf[o] = '\0';
    ocg_ui_copy_to_clipboard(owner, crlf);
    f[0].hint = "Send it to the people you invited. Nothing else is needed: signing in as their "
                "address uses the invitation.";
    char title[64];
    snprintf(title, sizeof title, made == 1 ? "Invitation created for 1 person" : "Invitations created for %d people", made);
    ocg_modal_form_dialog(owner, title, f, 1);
}

void ocg_workspaces_show_reset(ocg_window *owner, const oca_model *m) {
    char link[1200] = "";
    if (oca_client_pages_direct(ocg_ui_client())) {
        char q[96];
        snprintf(q, sizeof q, "t=%s", m->reset_token);
        if (oca_client_open_page(ocg_ui_client(), "account/reset", q, link, sizeof link) != 0) link[0] = '\0';
    }
    ocg_text_field f[1] = { { OCG_FF_MULTILINE, "Password reset, copied to your clipboard", "", "" } };
    if (!oca_model_reset_text(m, ocg_workspaces_cur_ws(), link[0] ? link : NULL, f[0].value, sizeof f[0].value)) return;
    char crlf[2 * sizeof f[0].value]; size_t o = 0;
    for (const char *q = f[0].value; *q && o + 2 < sizeof crlf; q++) {
        if (*q == '\n') crlf[o++] = '\r';
        crlf[o++] = *q;
    }
    crlf[o] = '\0';
    ocg_ui_copy_to_clipboard(owner, crlf);
    f[0].hint = "Send it to them. It works once, for a day, and is not shown again. Reset them "
                "again if it is lost.";
    ocg_modal_form_dialog(owner, "Password reset", f, 1);
}

/* Ask whether to trust a server certificate no trusted authority vouches for,
 * in the shape security prompts share (the Remote Desktop and browser warnings,
 * and the research behind Chrome's): the title says what is wrong, a warning
 * icon -- a stronger one for a certificate that CHANGED -- and the safe answer is
 * the primary button and Enter; trusting is the danger button, far from it. The
 * fingerprint is shown as an administrator's tools print it, with Copy and
 * Windows' own certificate viewer beside it. The answer comes back through
 * ocg_dispatch_confirm_run -> ocg_workspaces_cert_trust_run; declining is the confirmation's cancel. */
static void ask_trust_cert(ocg_window *hwnd, const char *ws, const char *fp_hex,
                           const uint8_t *der, size_t der_len, int changed) {
    ocg_workspaces_trust()->der_len = der && der_len <= sizeof ocg_workspaces_trust()->der ? der_len : 0;
    if (ocg_workspaces_trust()->der_len) memcpy(ocg_workspaces_trust()->der, der, der_len);
    ocg_workspaces_trust()->changed = changed;
    snprintf(ocg_workspaces_trust()->shown_ws, sizeof ocg_workspaces_trust()->shown_ws, "%s", ws && ws[0] ? ws : "this workspace");
    (void)fp_hex;   /* trust.fp, set by the caller */
    ocg_modal_confirm_open(hwnd, OCG_CONF_CERT_TRUST, 0,
                 changed ? "This server's identity has changed" : "Can't verify this server's identity",
                 "", "Trust and connect");
    /* The sign-in's fields are native windows over the card; they give way to
     * the question, and Enter and Esc go to it rather than to them. */
    ocg_ui_layout_signin(hwnd);
    ocg_field_focus_set(NULL);
}

void ocg_workspaces_cert_tick(ocg_window *hwnd, oca_client *c, const char *ws, uint32_t *seen) {
    const oca_model *m = c ? oca_client_model(c) : NULL;
    if (m && m->connected) *seen = m->cert_seq;
    if (!m || m->cert_seq == *seen || ocg_ui_modal_open()) return;
    *seen = m->cert_seq;
    memset(ocg_workspaces_trust(), 0, sizeof (*ocg_workspaces_trust()));
    snprintf(ocg_workspaces_trust()->fp, sizeof ocg_workspaces_trust()->fp, "%s", m->cert_fp);
    ocg_workspaces_trust()->client = c;
    ocg_workspaces_trust()->err_seq = m->error_seq;
    ask_trust_cert(hwnd, ws, m->cert_fp, m->cert_der, m->cert_der_len, m->cert_changed);
}

/* This component's state, as the other components reach it. */
uint32_t ocg_workspaces_err_seq(void) { return g_err_seq; }
void     ocg_workspaces_err_seq_set(uint32_t seq) { g_err_seq = seq; }
int  ocg_workspaces_si_overlay(void) { return g_si_overlay; }
char *ocg_workspaces_si_invite(void) { return g_si_invite; }
ocg_rectf ocg_workspaces_si_invite_link(void) { return g_si_invite_link; }
ocg_rectf ocg_workspaces_si_reset_link(void) { return g_si_reset_link; }
ocg_rectf ocg_workspaces_si_cancel(void) { return g_si_cancel; }
char *ocg_workspaces_si_err(void) { return g_si_err; }
int  ocg_workspaces_si_remember(void) { return g_si_remember; }
void ocg_workspaces_si_remember_set(int on) { g_si_remember = on; }
int  ocg_workspaces_si_advanced(void) { return g_si_advanced; }
ocg_rectf ocg_workspaces_si_adv_link(void) { return g_si_adv_link; }
ocg_rectf ocg_workspaces_si_ws_box(void) { return g_si_ws_box; }

void ocg_workspaces_si_lookup_drop(void) { lookup_drop(); }
int  ocg_workspaces_si_looking(void) { return g_si_lookup != NULL; }

void ocg_workspaces_si_cancel_wait(ocg_window *hwnd) {
    oca_client *c = ocg_workspaces_si_client();
    const oca_model *m = c ? oca_client_model(c) : NULL;
    if (m && m->signin_url[0]) {                /* in the browser: the poll sees the core's answer */
        g_si_cancelled = c;
        oca_client_cancel_signin(c);
        return;
    }
    /* Waiting on the server: back to the address, as typed. */
    lookup_drop();
    if (c) { ocg_composer_dict_forget(c); oca_client_stop(c); ocg_workspaces_si_client_set(NULL); }
    g_si_browser = 0;
    ocg_workspaces_signin_back(hwnd);
}
void ocg_workspaces_si_cancel_forget(void) { g_si_cancelled = NULL; }   /* a new attempt, or none */
uint64_t ocg_workspaces_si_link_opened_ms(void) { return g_si_link_opened_ms; }
int ocg_workspaces_si_cancel_pending(void) {
    return g_si_cancelled && g_si_cancelled == ocg_workspaces_si_client() && g_si_connecting;
}
int  ocg_workspaces_si_connecting(void) { return g_si_connecting; }
ocg_rectf ocg_workspaces_si_btn(void) { return g_si_btn; }
ocg_rectf ocg_workspaces_si_remember_box(void) { return g_si_remember_box; }
ocg_rectf ocg_workspaces_si_back(void) { return g_si_back; }
const oca_signin_source *ocg_workspaces_si_src(void) { return g_si_src; }
int  ocg_workspaces_si_nsrc(void) { return g_si_nsrc; }
int  ocg_workspaces_si_browser(void) { return g_si_browser; }
const ocg_rectf *ocg_workspaces_si_browser_btn(void) { return g_si_browser_btn; }
ocg_rectf ocg_workspaces_si_wait_cancel(void) { return g_si_wait_cancel; }
ocg_rectf ocg_workspaces_si_wait_copy(void) { return g_si_wait_copy; }
