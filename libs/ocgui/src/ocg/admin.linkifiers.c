/* Admin, Linkifiers (MARKDOWN.md §4): the workspace's patterns that turn text
 * such as ENG-123 into links, in order; New, Edit, Up, Down and Delete each,
 * and Try, which shows what they make of a sample. */
#include "ocg/admin.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/feedback.h"
#include "ocg/modal.h"
#include "ocg/theme.h"
#include "oca/client.h"
#include "oca/model.h"
#include "oct/richtext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LKA_NEW = 0, LKA_EDIT, LKA_UP, LKA_DOWN, LKA_DELETE, LKA_TRY };
static struct { ocg_rectf r; uint64_t id; int act; } g_hits[OCW_MAX_LINKIFIERS * 4 + 2];
static int  g_n_hits;
static char g_try_text[400], g_try_out[1200];

static void button(ocg_gfx *rt, ocg_rectf b, const char *label, int danger, uint64_t id, int act, const char *aid) {
    int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
    ocg_draw_fill_round(rt, b, OCG_R_CONTROL, act == LKA_NEW ? OCG_COL_ACCENT : hot ? OCG_COL_HOVER : OCG_COL_INPUT);
    if (act != LKA_NEW) ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, danger ? OCG_COL_DANGER : OCG_COL_BORDER, 1.0f);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, label, ocg_draw_meta(), b, act == LKA_NEW ? OCG_COL_ON_ACCENT : danger ? OCG_COL_DANGER : OCG_COL_TEXT);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
    ocg_draw_control(aid, label, b);
    if (g_n_hits < (int)(sizeof g_hits / sizeof g_hits[0])) { g_hits[g_n_hits].r = b; g_hits[g_n_hits].id = id; g_hits[g_n_hits].act = act; g_n_hits++; }
}

void ocg_admin_draw_linkifiers(ocg_gfx *rt, const oca_model *m, ocg_rectf body) {
    g_n_hits = 0;
    float y = body.top + 16;
    ocg_draw_text(rt, "Linkifiers turn text such as ENG-123 into links, in every message, for everyone.",
                  ocg_draw_meta(), ocg_draw_rf(body.left + 20, y + 4, body.right - 260, y + 24), OCG_COL_MUTED);
    button(rt, ocg_draw_rf(body.right - 140, y, body.right - 20, y + 28), "New linkifier", 0, 0, LKA_NEW, "admin.linkifiers.new");
    button(rt, ocg_draw_rf(body.right - 230, y, body.right - 150, y + 28), "Try", 0, 0, LKA_TRY, "admin.linkifiers.try");
    y += 44;
    if (g_try_out[0]) {   /* what they made of the sample */
        float h = ocg_draw_text_height(g_try_out, ocg_draw_meta_w(), body.right - body.left - 40);
        ocg_draw_text(rt, g_try_out, ocg_draw_meta_w(), ocg_draw_rf(body.left + 20, y, body.right - 20, y + h), OCG_COL_TEXT);
        y += h + 12;
    }
    if (!m->n_lks) {
        ocg_draw_overlay_empty(rt, ocg_draw_rf(body.left, y, body.right, body.bottom), "No linkifiers yet.");
        return;
    }
    float rowh = OCG_UIS(48);
    for (uint16_t k = 0; k < m->n_lks && y + rowh <= body.bottom; k++) {
        const oca_linkifier *l = &m->lks[k];
        ocg_draw_text(rt, l->pattern, ocg_draw_ui_b(), ocg_draw_rf(body.left + 20, y + 2, body.right - 330, y + 22), OCG_COL_TEXT);
        ocg_draw_text(rt, l->address, ocg_draw_meta(), ocg_draw_rf(body.left + 20, y + 22, body.right - 330, y + 42), OCG_COL_FAINT);
        char aid[64];
        float bx = body.right - 20;
        ocg_rectf del = ocg_draw_rf(bx - 70, y + 8, bx, y + 34); bx = del.left - 8;
        ocg_rectf dn  = ocg_draw_rf(bx - 60, y + 8, bx, y + 34); bx = dn.left - 8;
        ocg_rectf up  = ocg_draw_rf(bx - 50, y + 8, bx, y + 34); bx = up.left - 8;
        ocg_rectf ed  = ocg_draw_rf(bx - 60, y + 8, bx, y + 34);
        snprintf(aid, sizeof aid, "admin.linkifier.%llu.edit", (unsigned long long)l->id);
        button(rt, ed, "Edit", 0, l->id, LKA_EDIT, aid);
        if (k > 0) { snprintf(aid, sizeof aid, "admin.linkifier.%llu.up", (unsigned long long)l->id); button(rt, up, "Up", 0, l->id, LKA_UP, aid); }
        if (k + 1 < m->n_lks) { snprintf(aid, sizeof aid, "admin.linkifier.%llu.down", (unsigned long long)l->id); button(rt, dn, "Down", 0, l->id, LKA_DOWN, aid); }
        snprintf(aid, sizeof aid, "admin.linkifier.%llu.delete", (unsigned long long)l->id);
        button(rt, del, "Delete", 1, l->id, LKA_DELETE, aid);
        ocg_draw_fill(rt, ocg_draw_rf(body.left + 20, y + rowh - 1, body.right - 20, y + rowh), OCG_COL_BORDER);
        y += rowh;
    }
}

/* Pattern and address, asked; checked here as the daemon will, so a mistake
 * is said at once. 1 when the person saved a good pair. */
static int ask(ocg_window *hwnd, const char *title, char *pattern, char *address) {
    ocg_text_field f[2] = {
        { OCG_FF_TEXT, "Pattern", "Such as ENG-(\\d+): the text to link, with ( ) around the parts the address uses.", "" },
        { OCG_FF_TEXT, "Address", "Such as https://tracker.example/ENG-{1}: {1} is the first ( ) part.", "" },
    };
    snprintf(f[0].value, sizeof f[0].value, "%s", pattern);
    snprintf(f[1].value, sizeof f[1].value, "%s", address);
    if (!ocg_modal_form_dialog(hwnd, title, f, 2)) return 0;
    char why[200], say[260];
    if (!oct_linkifier_check(f[0].value, f[1].value, why, sizeof why)) {
        snprintf(say, sizeof say, "Not saved: %s.", why);
        ocg_feedback_failed(say);
        return 0;
    }
    snprintf(pattern, OCT_RE_PATTERN_MAX + 1, "%s", f[0].value);
    snprintf(address, OCT_LINKIFY_TEMPLATE_MAX + 1, "%s", f[1].value);
    return 1;
}

/* What the workspace's linkifiers make of `text`, a line a link. */
static void try_text(const oca_model *m, const char *text) {
    oca_model_use_linkifiers(m);
    oct_rt_span sp[OCT_RT_MAX];
    size_t n = oct_rt_scan(text, strlen(text), sp, OCT_RT_MAX), o = 0;
    if (n > OCT_RT_MAX) n = OCT_RT_MAX;
    g_try_out[0] = '\0';
    for (size_t i = 0; i < n; i++) {
        char url[600];
        size_t off, tl;
        if (sp[i].style != OCT_RT_LABELLED || oct_rt_target(text, strlen(text), &sp[i], &off, &tl)) continue;   /* a linkifier's only */
        if (!oct_rt_target_url(text, strlen(text), &sp[i], url, sizeof url)) continue;
        int w = snprintf(g_try_out + o, sizeof g_try_out - o, "%s%.*s \xE2\x86\x92 %s", o ? "\n" : "", (int)sp[i].len, text + sp[i].start, url);
        if (w <= 0 || (size_t)w >= sizeof g_try_out - o) break;
        o += (size_t)w;
    }
    if (!o) snprintf(g_try_out, sizeof g_try_out, "Nothing in \"%.300s\" becomes a link.", text);
}

int ocg_admin_linkifiers_click(ocg_window *hwnd, const oca_model *m, int x, int y) {
    for (int i = 0; i < g_n_hits; i++) {
        if (!ocg_draw_in_rect(g_hits[i].r, (float)x, (float)y)) continue;
        int act = g_hits[i].act;
        uint64_t id = g_hits[i].id;
        char pattern[OCT_RE_PATTERN_MAX + 1] = "", address[OCT_LINKIFY_TEMPLATE_MAX + 1] = "";
        int at = -1;
        for (uint16_t k = 0; k < m->n_lks; k++) if (m->lks[k].id == id) at = k;
        if (act == LKA_NEW) {
            if (ask(hwnd, "New linkifier", pattern, address)) oca_client_set_linkifier(ocg_ui_client(), 0, 0, 0, pattern, address);
        } else if (act == LKA_TRY) {
            ocg_text_field f[1] = { { OCG_FF_TEXT, "Sample text", "Such as: fixed in ENG-42", "" } };
            snprintf(f[0].value, sizeof f[0].value, "%s", g_try_text);
            if (ocg_modal_form_dialog(hwnd, "Try the linkifiers", f, 1)) {
                snprintf(g_try_text, sizeof g_try_text, "%s", f[0].value);
                try_text(ocg_ui_model(), g_try_text);
            }
        } else if (at < 0) {
            return 1;
        } else if (act == LKA_EDIT) {
            snprintf(pattern, sizeof pattern, "%s", m->lks[at].pattern);
            snprintf(address, sizeof address, "%s", m->lks[at].address);
            if (ask(hwnd, "Edit linkifier", pattern, address)) oca_client_set_linkifier(ocg_ui_client(), id, 0, 0, pattern, address);
        } else if (act == LKA_UP || act == LKA_DOWN) {
            /* Swapped with its neighbour: both told their places. */
            int o = act == LKA_UP ? at - 1 : at + 1;
            if (o < 0 || o >= m->n_lks) return 1;
            const oca_linkifier *a = &m->lks[at], *b = &m->lks[o];
            uint16_t pa = a->position, pb = b->position;
            if (pa == pb) pb = (uint16_t)(act == LKA_UP ? pa - 1 : pa + 1);
            if (!pb) { pb = 1; pa = 2; }
            oca_client_set_linkifier(ocg_ui_client(), a->id, 0, pb, a->pattern, a->address);
            oca_client_set_linkifier(ocg_ui_client(), b->id, 0, pa, b->pattern, b->address);
        } else if (act == LKA_DELETE) {
            char body[260];
            snprintf(body, sizeof body, "%.120s stops turning text into links, in every message.", m->lks[at].pattern);
            ocg_modal_confirm_open(hwnd, OCG_CONF_LINKIFIER_DELETE, id, "Delete linkifier?", body, "Delete");
        }
        return 1;
    }
    return 0;
}
