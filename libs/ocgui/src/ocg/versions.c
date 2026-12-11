/* An edited message's earlier versions (REQ-051): the message as it is now,
 * then each earlier version, newest first, with when it was replaced. Each
 * earlier one is shown word by word against the version that replaced it:
 * the words that edit took out struck through, the words it put in
 * underlined, the rest as they were. */
#include "ocg/versions.h"
#include "ocg/composer.h"
#include "ocg/modal.h"
#include "ocg/theme.h"
#include "oca/client.h"
#include "oca/model.h"
#include "oca/wdiff.h"
#include "ocs/port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t g_cid, g_mid;

void ocg_versions_open(ocg_window *hwnd, uint64_t channel_id, uint64_t mid) {
    g_cid = channel_id; g_mid = mid;
    oca_client_message_versions(ocg_ui_client(), channel_id, mid);
    ocg_modal_confirm_open(hwnd, OCG_CONF_VERSIONS, mid, "Earlier versions", "", "Done");
}

static const char *body_now(const oca_model *m) {
    const oca_channel *c = oca_model_channel((oca_model *)m, g_cid);
    for (size_t i = 0; c && i < c->n_msgs; i++)
        if (c->msgs[i].message_id == g_mid) return c->msgs[i].body ? c->msgs[i].body : "";
    return "";
}

/* `s`'s `len` bytes, word by word, flowed from (*x, *y) inside [l, r]. A
 * word is measured without the space after it, which is measured on its own. */
static void flow(ocg_gfx *rt, const char *s, size_t len, int op, float l, float r, float *x, float *y, float lh,
                 float bottom) {
    const float sp = ocg_draw_text_width("x x", ocg_draw_meta()) - ocg_draw_text_width("xx", ocg_draw_meta());
    uint32_t col = op == OCA_WD_REMOVED ? OCG_COL_DANGER : op == OCA_WD_ADDED ? OCG_COL_ONLINE : OCG_COL_TEXT;
    size_t i = 0;
    while (i < len && *y + lh <= bottom) {
        size_t st = i;
        while (i < len && s[i] != ' ' && s[i] != '\n') i++;
        char w[512];
        size_t n = i - st < sizeof w - 1 ? i - st : sizeof w - 1;
        memcpy(w, s + st, n); w[n] = '\0';
        size_t spaces = 0;
        while (i < len && s[i] == ' ') { i++; spaces++; }
        int nl = i < len && s[i] == '\n';
        float ww = n ? ocg_draw_text_width(w, ocg_draw_meta()) : 0;
        if (*x > l && *x + ww > r) { *x = l; *y += lh; if (*y + lh > bottom) return; }
        if (n) {
            ocg_draw_text(rt, w, ocg_draw_meta(), ocg_draw_rf(*x, *y, r + 40, *y + lh), col);
            if (op == OCA_WD_REMOVED) ocg_draw_fill(rt, ocg_draw_rf(*x, *y + lh * 0.5f, *x + ww, *y + lh * 0.5f + 1), col);
            if (op == OCA_WD_ADDED)   ocg_draw_fill(rt, ocg_draw_rf(*x, *y + lh - 3, *x + ww, *y + lh - 2), col);
        }
        *x += ww + sp * (float)spaces;
        if (nl) { i++; *x = l; *y += lh; }
    }
}

void ocg_versions_draw(ocg_gfx *rt, ocg_rectf body) {
    const oca_model *m = ocg_ui_model();
    const float lh = OCG_UIS(20), l = body.left + 4, r = body.right - 4;
    float y = body.top + 6;
    if (!m || !m->versions || m->versions->message_id != g_mid) {
        ocg_draw_text(rt, "Loading\xE2\x80\xA6", ocg_draw_meta(), ocg_draw_rf(l, y, r, y + lh), OCG_COL_FAINT);
        return;
    }
    const oca_versions *v = m->versions;
    if (!v->n) {
        ocg_draw_text(rt, "No earlier versions.", ocg_draw_meta(), ocg_draw_rf(l, y, r, y + lh), OCG_COL_FAINT);
        return;
    }
    ocg_draw_text(rt, "Now", ocg_draw_ui_b(), ocg_draw_rf(l, y, r, y + lh), OCG_COL_TEXT);
    y += lh;
    float x = l;
    const char *now = body_now(m);
    flow(rt, now, strlen(now), OCA_WD_SAME, l, r, &x, &y, lh, body.bottom);
    y += lh + 8;
    for (uint16_t i = 0; i < v->n && y + 2 * lh <= body.bottom; i++) {
        char head[96], day[64] = "";
        time_t t = (time_t)(v->replaced_at[i] / 1000);
        struct tm tv;
        if (ocs_localtime_r(&t, &tv)) strftime(day, sizeof day, "%x %H:%M", &tv);
        snprintf(head, sizeof head, "Replaced %s", day);
        ocg_draw_text(rt, head, ocg_draw_ui_b(), ocg_draw_rf(l, y, r, y + lh), OCG_COL_FAINT);
        {   /* As a control (REQ-290): the version, whole. */
            char aid[48], nm[600];
            snprintf(aid, sizeof aid, "versions.%u", (unsigned)i);
            snprintf(nm, sizeof nm, "%s: %.500s", head, v->body[i]);
            ocg_draw_control(aid, nm, ocg_draw_rf(l, y, r, y + lh));
        }
        y += lh;
        /* Against what replaced it: the newer version, or the message now. */
        const char *newer = i ? v->body[i - 1] : now;
        enum { CAP = 512 };
        static oca_wd_span sp[CAP];
        size_t n = oca_word_diff(v->body[i], newer, sp, CAP);
        if (n > CAP) n = CAP;
        x = l;
        for (size_t k = 0; k < n; k++) {
            const char *src = sp[k].op == OCA_WD_ADDED ? newer : v->body[i];
            /* A word put in straight after one taken out is not run into it. */
            if (k && sp[k].op == OCA_WD_ADDED && sp[k - 1].op == OCA_WD_REMOVED && x > l)
                x += ocg_draw_text_width("x x", ocg_draw_meta()) - ocg_draw_text_width("xx", ocg_draw_meta());
            flow(rt, src + sp[k].start, sp[k].len, sp[k].op, l, r, &x, &y, lh, body.bottom);
        }
        y += lh + 8;
    }
}
