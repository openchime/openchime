/* The workspace manager: the list of workspaces and what can be done to each. */

#include "ocg/wsmgr.h"
#include "ocg/activity.h"
#include "ocg/bars.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/modal.h"
#include "ocg/ui.h"
#include "ocg/workspaces.h"

static void wsmgr_view(void);
static int wsmgr_row_of(int i);

/* The Workspaces dialog's rows: indexes into g_sw, those its filter box admits,
 * the signed-in first and then the most recently used (wsmgr_view). */
static int  *g_swv;

static int   g_n_swv;

static int   g_cap_swv;

static ocg_rectf g_wsm_qbox;              /* its chrome, as last painted */

static char     g_confirm_ws[160];   /* OCG_CONF_WS_FORGET's target, by address */

static ocg_wsmgr_hit g_hits[48];

static int g_n_hits;

static ocg_rectf g_list;

static int g_focus = -1;

static int g_wsmgr_reveal;

/* Ask before removing row `row` of the Workspaces dialog. One place, because the
 * button and the Delete key both end here. */
static void wsmgr_ask_forget(ocg_window *hwnd, int row) {
    if (row < 0 || row >= ocg_workspaces_n_sw()) return;
    int slot = ocg_workspaces_ws_find(ocg_workspaces_sw()[row].ws);
    int live = (slot >= 0 && ocg_workspaces_wss()[slot].client);
    char line[400];
    snprintf(line, sizeof line,
             "Remove %s from this device?\n\n"
             "Its saved sign-in is deleted. You can add it again by entering "
             "its address.%s",
             ocg_workspaces_sw()[row].label[0] ? ocg_workspaces_sw()[row].label : ocg_workspaces_sw()[row].ws,
             live ? "\n\nYou are currently signed in; this signs you out first." : "");
    /* The workspace address travels with the confirmation, because the
     * list can be reloaded between asking and answering — a row INDEX
     * would then remove a different workspace. */
    snprintf(g_confirm_ws, sizeof g_confirm_ws, "%s", ocg_workspaces_sw()[row].ws);
    ocg_modal_confirm_open(hwnd, OCG_CONF_WS_FORGET, 0, "Remove workspace?", line, "Remove");
}

void ocg_wsmgr_act(ocg_window *hwnd, int row, int act) {
    if (row < 0 || row >= ocg_workspaces_n_sw()) return;
    g_focus = wsmgr_row_of(row);
    char ws[256], user[80];
    snprintf(ws, sizeof ws, "%s", ocg_workspaces_sw()[row].ws);
    snprintf(user, sizeof user, "%s", ocg_workspaces_sw()[row].user);
    int slot = ocg_workspaces_ws_find(ws);
    int live = (slot >= 0 && ocg_workspaces_wss()[slot].client);
    switch (act) {
    case OCG_WSM_GO:
        if (live) { ocg_ui_close_overlays(); ocg_ui_switch_workspace(hwnd, ws, ""); }
        else        ocg_workspaces_signin_begin_known(hwnd, ws, user);
        break;
    case OCG_WSM_SIGNOUT:
        /* Route through the normal sign-out so the server revokes the
         * session — a local drop would leave it valid elsewhere. */
        ocg_ui_close_overlays();
        oca_client_logout(ocg_ui_client(), OCW_LOGOUT_THIS);
        ocg_workspaces_logging_out_set(1);
        break;
    case OCG_WSM_FORGET: wsmgr_ask_forget(hwnd, row); break;
    case OCG_WSM_PICK:   ocg_workspaces_wsp_pick(ws); break;
    }
}

int ocg_wsmgr_key(ocg_window *hwnd, int vk) {
    if (!ocg_ui_wsmgr_open()) return 0;
    wsmgr_view();
    if (g_n_swv <= 0) return 0;
    float rowh = OCG_UIS(54), visible = g_list.bottom - g_list.top;
    int page = rowh > 0 ? (int)(visible / rowh) : 1;
    if (page < 1) page = 1;
    int at = g_focus;
    if (at >= g_n_swv) at = g_n_swv - 1;
    switch (vk) {
    case OCG_KEY_DOWN:  at = at < 0 ? 0 : at + 1; break;
    case OCG_KEY_UP:    at = at < 0 ? 0 : at - 1; break;
    case OCG_KEY_NEXT:  at = at < 0 ? 0 : at + page; break;
    case OCG_KEY_PRIOR: at = at < 0 ? 0 : at - page; break;
    case OCG_KEY_HOME:  at = 0; break;
    case OCG_KEY_END:   at = g_n_swv - 1; break;
    case OCG_KEY_RETURN:
        if (at < 0) return 0;
        ocg_wsmgr_act(hwnd, g_swv[at], OCG_WSM_GO);
        return 1;
    case OCG_KEY_DELETE:
        if (at < 0) return 0;
        wsmgr_ask_forget(hwnd, g_swv[at]);
        return 1;
    default: return 0;
    }
    if (at < 0) at = 0;
    if (at >= g_n_swv) at = g_n_swv - 1;
    g_focus = at;
    g_wsmgr_reveal = 1;
    return 1;
}

int ocg_wsmgr_wsm_q_key(ocg_field *f, int key, int ctrl, int shift) {
    (void)ctrl; (void)shift;
    if (!ocg_ui_wsmgr_open()) return 0;
    switch (key) {
    case OCG_KEY_UP: case OCG_KEY_DOWN: case OCG_KEY_PRIOR: case OCG_KEY_NEXT:
        return ocg_wsmgr_key(ocg_bars_main(), key);
    case OCG_KEY_RETURN:
        wsmgr_view();
        if (g_focus < 0 && f->buf[0] && g_n_swv > 0) g_focus = 0;
        return ocg_wsmgr_key(ocg_bars_main(), key);
    case OCG_KEY_DELETE:
        if (f->caret < f->len || f->anchor != f->caret) return 0;
        return ocg_wsmgr_key(ocg_bars_main(), key);
    }
    return 0;
}

void ocg_wsmgr_wsm_claim_text(void) {
    if (!ocg_field_focus() && ocg_ui_wsmgr_open() && ocg_field_wsm_q() && ocg_field_wsm_q()->visible) ocg_field_focus_set(ocg_field_wsm_q());
}

void ocg_wsmgr_wsm_q_changed(ocg_field *f) {
    (void)f;
    g_focus = -1;
    if (ocg_ui_wsmgr_open()) ocg_draw_ovl_scroll_set(0);
}

/* Whether sw[i] has a connection open on this device. */
static int sw_live(int i) {
    int slot = ocg_workspaces_ws_find(ocg_workspaces_sw()[i].ws);
    return slot >= 0 && ocg_workspaces_wss()[slot].client != NULL;
}

/* Signed in first, then the most recently used, then by name. */
static int swv_cmp(const void *a, const void *b) {
    int i = *(const int *)a, j = *(const int *)b;
    int li = sw_live(i), lj = sw_live(j);
    if (li != lj) return lj - li;
    if (ocg_workspaces_sw()[i].last_used != ocg_workspaces_sw()[j].last_used) return ocg_workspaces_sw()[i].last_used < ocg_workspaces_sw()[j].last_used ? 1 : -1;
    return strcmp(ocg_workspaces_sw()[i].label, ocg_workspaces_sw()[j].label);
}

/* The dialog's rows from the book as last read: those whose name or address
 * holds the filter's text, ignoring case, in swv_cmp's order. */
static void wsmgr_view(void) {
    const char *q = ocg_field_wsm_q() ? ocg_field_wsm_q()->buf : "";
    g_n_swv = 0;
    if (g_cap_swv < ocg_workspaces_n_sw()) {
        int *v = realloc(g_swv, (size_t)ocg_workspaces_n_sw() * sizeof *v);
        if (!v) return;
        g_swv = v; g_cap_swv = ocg_workspaces_n_sw();
    }
    for (int i = 0; i < ocg_workspaces_n_sw(); i++)
        if (ocg_composer_tgt_ci_has(ocg_workspaces_sw()[i].label, q) || ocg_composer_tgt_ci_has(ocg_workspaces_sw()[i].ws, q)) g_swv[g_n_swv++] = i;
    qsort(g_swv, (size_t)g_n_swv, sizeof *g_swv, swv_cmp);
}

/* The row of sw[i] in the dialog's view, or -1 when the filter hides it. */
static int wsmgr_row_of(int i) {
    for (int v = 0; v < g_n_swv; v++) if (g_swv[v] == i) return v;
    return -1;
}

/* Where sw[i] is reached: its host and port. The port is the connection's
 * when one is open, else the one its address names, else the default the
 * client dials first. */
static void sw_addr(int i, char *out, size_t cap) {
    const char *ws = ocg_workspaces_sw()[i].ws;
    const char *colon = strrchr(ws, ':'), *br = strrchr(ws, ']');
    int has_port = colon && (!br || colon > br) && colon[1];
    int slot = ocg_workspaces_ws_find(ws);
    if (slot >= 0 && ocg_workspaces_wss()[slot].client && ocg_workspaces_wss()[slot].port > 0) {
        int n = has_port ? (int)(colon - ws) : (int)strlen(ws);
        snprintf(out, cap, "%.*s:%d", n, ws, ocg_workspaces_wss()[slot].port);
    } else if (has_port) {
        snprintf(out, cap, "%s", ws);
    } else {
        snprintf(out, cap, "%s:%d", ws, OCW_DEFAULT_PORT);
    }
}

void ocg_wsmgr_draw_wsmgr(ocg_gfx *rt, ocg_rectf reg) {
    ocg_rectf body = reg;   /* the frame drew the title bar (ocg_modal_frame) */
    g_n_hits = 0;
    float rowh = OCG_UIS(54);
    /* THE LIST SCROLLS, between a header and a footer that do not. It used to draw
     * from the top until it ran out of card: the row at the fold was cut by the
     * footer and everything after it could not be reached by any means. The
     * shared overlay offset is what the wheel already drives for a modal, and it
     * belongs to this list until another one claims it -- a confirmation does
     * not, which is what keeps the position across Remove. It starts under the
     * header: the frame's subtitle is the dialog's only header. */
    /* The filter box heads the list, and does not scroll with it. */
    g_wsm_qbox = ocg_draw_rf(body.left + OCG_UIS(20), body.top + OCG_UIS(8), body.right - OCG_UIS(20), body.top + OCG_UIS(8) + OCG_SEARCH_BOX_H);
    ocg_field_search_box_draw(rt, g_wsm_qbox, OCG_COL_INPUT);
    if (ocg_field_wsm_q()) ocg_field_draw(rt, ocg_field_wsm_q(), ocg_field_search_text_box(g_wsm_qbox), OCG_COL_TEXT);
    wsmgr_view();
    ocg_rectf list = body;
    list.top = g_wsm_qbox.bottom + OCG_UIS(6);
    if (list.bottom < list.top) list.bottom = list.top;
    g_list = list;
    if (g_focus >= g_n_swv) g_focus = g_n_swv - 1;
    ocg_draw_ovl_use(OCG_OVL_WSMGR);
    if (g_wsmgr_reveal && g_focus >= 0) {
        float top = 6 + (float)g_focus * rowh, visible = list.bottom - list.top;
        if (top - 6 < ocg_draw_ovl_scroll())                 ocg_draw_ovl_scroll_set(top - 6);
        if (top + rowh + 6 > ocg_draw_ovl_scroll() + visible) ocg_draw_ovl_scroll_set(top + rowh + 6 - visible);
    }
    g_wsmgr_reveal = 0;
    float y = ocg_draw_ovl_begin(rt, list, (float)g_n_swv * rowh + 12);

    /* A row is laid out from what it holds, not from fixed offsets: the
     * highlight, and the divider under it, span the same width; the two lines
     * and the buttons are centred in the row's height; the name and its state
     * take the width up to the buttons. Fixed clip points cut "current" to
     * "cur..." beside a long name with room to spare. */
    float hl_l = body.left + OCG_UIS(8), hl_r = body.right - OCG_UIS(12);
    float pad = OCG_UIS(12), bh = 32;   /* bh: the footer's button height */
    float l1 = ocg_draw_ui_b()->line_h, l2 = ocg_draw_meta()->line_h;
    for (int v = 0; v < g_n_swv; v++) {
        int i = g_swv[v];
        int live = sw_live(i);
        if (v == g_focus)
            ocg_draw_fill_round(rt, ocg_draw_rf(hl_l, y + 2, hl_r, y + rowh - 2), OCG_R_CONTROL, OCG_COL_HOVER);

        /* Buttons right-aligned, built right-to-left so widths can vary: the
         * dialog's own buttons (ocg_modal_button), so they read as one control. */
        float bx = hl_r - pad, by = y + (rowh - bh) / 2;
        struct { const char *lbl; int act; int kind; } B[3];
        int nb = 0;
        int chk = ocg_workspaces_wsp_state(ocg_workspaces_sw()[i].ws);
        B[nb].lbl = "Remove"; B[nb].act = OCG_WSM_FORGET; B[nb].kind = OCG_MB_DANGER; nb++;
        /* Being checked: picked for Remove N, or not -- the person's, whatever the check says. */
        if (chk >= 0) {
            int on = ocg_workspaces_wsp_picked(ocg_workspaces_sw()[i].ws);
            B[nb].lbl = on ? "Picked" : "Pick"; B[nb].act = OCG_WSM_PICK; B[nb].kind = on ? OCG_MB_PRIMARY : OCG_MB_NORMAL; nb++;
        }
        if (live && !ocg_workspaces_sw()[i].current) { B[nb].lbl = "Switch to"; B[nb].act = OCG_WSM_GO; B[nb].kind = OCG_MB_NORMAL; nb++; }
        else if (live)                { B[nb].lbl = "Sign out";  B[nb].act = OCG_WSM_SIGNOUT; B[nb].kind = OCG_MB_NORMAL; nb++; }
        else                          { B[nb].lbl = "Sign in";   B[nb].act = OCG_WSM_GO; B[nb].kind = OCG_MB_NORMAL; nb++; }
        for (int k = 0; k < nb; k++) {
            ocg_rectf b = ocg_draw_rf(bx - ocg_draw_btn_width(B[k].lbl), by, bx, by + bh);
            ocg_modal_button(rt, b, B[k].lbl, B[k].kind);
            if (g_n_hits < (int)(sizeof g_hits / sizeof g_hits[0])) {
                g_hits[g_n_hits].r = b;
                g_hits[g_n_hits].row = i;
                g_hits[g_n_hits].act = B[k].act;
                g_n_hits++;
            }
            bx = b.left - 8;
        }

        /* The name, then its state on the name's baseline, then the address
         * and account under them; all of it left of the buttons. The state is
         * drawn whole: a long name gives way to it, not the other way round. */
        float tx = hl_l + pad, tr = bx - pad, ty = y + (rowh - l1 - l2) / 2;
        const char *state = ocg_workspaces_sw()[i].current ? "current" : live ? "connected" : "signed out";
        uint32_t sc = ocg_workspaces_sw()[i].current ? OCG_COL_ACCENT : live ? OCG_COL_ONLINE : OCG_COL_FAINT;
        if (chk == OCG_WSP_CHECKING) state = "checking\u2026";
        else if (chk == OCG_WSP_ANSWERED) { state = "answered"; sc = OCG_COL_ONLINE; }
        else if (chk == OCG_WSP_GONE) { state = "not reachable"; sc = OCG_COL_DANGER; }
        float sw = ocg_draw_text_width(state, ocg_draw_meta()), gap = OCG_UIS(10);
        float nr = tx + ocg_draw_text_width(ocg_workspaces_sw()[i].label, ocg_draw_ui_b());
        if (nr > tr - gap - sw) nr = tr - gap - sw;
        if (nr < tx) nr = tx;
        ocg_rectf nrect = ocg_draw_rf(tx, ty, nr, ty + l1);
        ocg_draw_text(rt, ocg_workspaces_sw()[i].label, ocg_draw_ui_b(), nrect, OCG_COL_TEXT);
        ocg_draw_text(rt, state, ocg_draw_meta(), ocg_draw_baseline_align(nrect, ocg_draw_ui_b(), ocg_draw_meta(), nr + gap, nr + gap + sw + 1), sc);
        char sub[400], addr[300];
        sw_addr(i, addr, sizeof addr);
        snprintf(sub, sizeof sub, "%s%s%s", addr,
                 ocg_workspaces_sw()[i].user[0] ? "  \u00b7  " : "", ocg_workspaces_sw()[i].user);
        ocg_draw_text(rt, sub, ocg_draw_meta(), ocg_draw_rf(tx, ty + l1, tr, ty + l1 + l2), OCG_COL_FAINT);

        ocg_draw_fill(rt, ocg_draw_rf(hl_l, y + rowh - 1, hl_r, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
    ocg_draw_ovl_end(rt, list);
    if (ocg_workspaces_n_sw() == 0) ocg_draw_overlay_empty(rt, list, "No workspaces remembered on this device.");
    else if (g_n_swv == 0) ocg_draw_overlay_empty(rt, list, "No remembered workspace matches the filter.");
}

/* This component's state, as the other components reach it. */
ocg_rectf ocg_wsmgr_wsm_qbox(void) { return g_wsm_qbox; }
const char *ocg_wsmgr_confirm_ws(void) { return g_confirm_ws; }
const ocg_wsmgr_hit *ocg_wsmgr_hits(void) { return g_hits; }
int ocg_wsmgr_n_wsmgr_hits(void) { return g_n_hits; }
ocg_rectf ocg_wsmgr_list(void) { return g_list; }
void ocg_wsmgr_focus_set(int row) { g_focus = row; }
