/* The lightbox: images and videos shown full size, one after another. */

#include "ocg/lightbox.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/msgtext.h"
#include "ocg/ui.h"

static int      g_lb_i = -1;

static ocg_rectf    g_lb_prev;

static ocg_rectf    g_lb_next;

static ocg_rectf    g_lb_img;

int ocg_lightbox_lb_items(ocg_lb_item *out, int max) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = m ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    int n = 0;
    for (size_t i = 0; c && i < c->n_msgs; i++) {
        const oca_msg *msg = &c->msgs[i];
        if (msg->deleted) continue;
        for (int k = 0; k < msg->n_attach && n < max; k++) {
            const oca_attachment *a = &msg->attach[k];
            if (a->reclaimed || !(ocg_draw_mime_is_image(a->mime) || ocg_msgtext_is_video_msg(a))) continue;
            out[n].at = a; out[n].msg = msg; out[n].video = ocg_msgtext_is_video_msg(a); n++;
        }
    }
    return n;
}

int ocg_lightbox_lb_index(const ocg_lb_item *it, int n) {
    for (int i = 0; i < n; i++) if (it[i].at->id == ocg_ui_lightbox()) return i;
    return -1;
}

void ocg_lightbox_lb_step(int d) {
    if (ocg_lightbox_pdf()) { ocg_lightbox_pdf_step(d); return; }
    static ocg_lb_item it[512];
    int n = ocg_lightbox_lb_items(it, 512), i = ocg_lightbox_lb_index(it, n);
    if (i < 0 || i + d < 0 || i + d >= n) return;
    ocg_ui_lightbox_set(it[i + d].at->id);
    oca_client_file_opened(ocg_ui_client(), it[i + d].at->id);
    ocg_ui_invalidate();
}

void ocg_lightbox_lb_play(ocg_window *hwnd) {
    static ocg_lb_item it[512];
    int n = ocg_lightbox_lb_items(it, 512), i = ocg_lightbox_lb_index(it, n);
    if (i >= 0 && it[i].video) { ocg_ui_lightbox_set(0); ocg_composer_vm_open_player(hwnd, it[i].at); }
}

void ocg_lightbox_draw_lightbox(ocg_gfx *rt, float W, float H) {
    g_lb_prev = g_lb_next = g_lb_img = ocg_draw_rf(0, 0, 0, 0);
    g_lb_i = -1;
    if (!ocg_ui_lightbox()) return;
    const oca_attachment *doc = ocg_lightbox_pdf();
    if (doc) { ocg_lightbox_pdf_draw(rt, doc, W, H, &g_lb_prev, &g_lb_next, &g_lb_img); return; }
    static ocg_lb_item it[512];
    int n = ocg_lightbox_lb_items(it, 512), i = ocg_lightbox_lb_index(it, n);
    g_lb_i = i;
    const ocg_lb_item *cur = i >= 0 ? &it[i] : NULL;
    /* A video shows its poster; an image itself, at the expanded rung -- and
     * meanwhile its inline rung, drawn larger, rather than nothing. */
    const char *wmime = cur && !cur->video ? cur->at->mime : NULL;
    uint64_t want = cur && cur->video ? cur->at->poster_id
                  : ocg_draw_img_key(ocg_ui_lightbox(), wmime, OCW_PREVIEW_RUNG_EXPANDED_WIRE);
    unsigned iw = 0, ih = 0;
    ocg_gfx_tex *bmp = want ? ocg_draw_thumb_get(rt, want, &iw, &ih) : NULL;
    if (!bmp && wmime && ocg_draw_mime_previewed(wmime))
        bmp = ocg_draw_thumb_get(rt, ocg_draw_img_key(ocg_ui_lightbox(), wmime, OCW_PREVIEW_RUNG_INLINE_WIRE), &iw, &ih);
    int lb_stand_in = !bmp || (want && !ocg_draw_thumb_get(rt, want, NULL, NULL));

    ocg_rectf all = ocg_draw_rf(0, 0, W, H);
    ocg_gfx_fill(rt, ocg_draw_gr(all), 0x000000, 0.82f);

    /* Who posted it, when, and where it is in the conversation's media. */
    if (cur) {
        const oca_model *m = ocg_ui_model();
        const char *who = cur->msg->author_name[0] ? cur->msg->author_name
                        : m ? oca_model_user_name((oca_model *)m, cur->msg->author_id) : "";
        char when[40] = "", head[200];
        time_t t = (time_t)(cur->msg->server_time / 1000); struct tm tv;
        if (cur->msg->server_time && ocs_localtime_r(&t, &tv))
            strftime(when, sizeof when, ocg_ui_pref_time24() ? "%a %d %b %H:%M" : "%a %d %b %I:%M %p", &tv);
        snprintf(head, sizeof head, "%s  \xC2\xB7  %s  \xC2\xB7  %d of %d", who && who[0] ? who : "someone", when, i + 1, n);
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, head, ocg_draw_meta(), ocg_draw_rf(0, 14, W, 38), 0xFFFFFF);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    }

    /* The arrows at the window's edges, only where there is somewhere to go. */
    float bw = OCG_UIS(44), bh = OCG_UIS(64);
    if (i > 0)     g_lb_prev = ocg_draw_rf(12, (H - bh) / 2, 12 + bw, (H + bh) / 2);
    if (i >= 0 && i + 1 < n) g_lb_next = ocg_draw_rf(W - 12 - bw, (H - bh) / 2, W - 12, (H + bh) / 2);
    ocg_rectf arrows[2] = { g_lb_prev, g_lb_next };
    static const char *const GLYPH[2] = { "\xE2\x80\xB9", "\xE2\x80\xBA" };   /* ‹ › */
    for (int k = 0; k < 2; k++) {
        if (arrows[k].right <= arrows[k].left) continue;
        int hot = ocg_draw_in_rect(arrows[k], ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_draw_fill_round_a(rt, arrows[k], OCG_R_CONTROL, 0x000000, hot ? 0.75f : 0.45f);
        ocg_draw_display()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, GLYPH[k], ocg_draw_display(), ocg_draw_rf(arrows[k].left, arrows[k].top + bh / 2 - OCG_UIS(18),
                                               arrows[k].right, arrows[k].bottom), 0xFFFFFF);
        ocg_draw_display()->align = ST_ALIGN_LEFT;
        ocg_draw_control(k ? "lightbox.next" : "lightbox.prev", k ? "Next" : "Previous", arrows[k]);   /* as controls (REQ-290) */
    }

    /* Not here yet: ask for it -- this one, once. */
    if (lb_stand_in && want && !ocg_draw_thumb_failed(want) && !ocg_draw_thumb_pending() && ocg_ui_client()) {
        ocg_draw_thumb_pending_set(want);
        ocg_draw_thumb_deadline_set(ocg_ui_now_ms() + 8000);
        if (cur && cur->video) oca_client_fetch_attachment(ocg_ui_client(), want);
        else ocg_draw_img_fetch(ocg_ui_lightbox(), wmime, OCW_PREVIEW_RUNG_EXPANDED_WIRE);
    }
    if (!bmp || !iw || !ih) {
        /* ...and say so meanwhile, rather than show whatever was on screen
         * before. */
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, ocg_draw_thumb_failed(want) ? "This image could not be loaded." : "Loading\xE2\x80\xA6",
                  ocg_draw_meta(), ocg_draw_rf(0, H / 2 - 12, W, H / 2 + 12), OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
        return;
    }

    /* Fit inside a margin, and never enlarge past 1:1 — blowing a small image
     * up to fill the window makes it look broken rather than bigger. */
    float mw = W - 96, mh = H - 96;
    float sc = mw / (float)iw;
    if (mh / (float)ih < sc) sc = mh / (float)ih;
    if (sc > 1.0f) sc = 1.0f;
    float dw = (float)iw * sc, dh = (float)ih * sc;
    ocg_rectf dst = ocg_draw_rf((W - dw) / 2, (H - dh) / 2, (W + dw) / 2, (H + dh) / 2);
    ocg_gfx_tex_draw(rt, bmp, ocg_draw_gr(dst), 0.0f, 1.0f);
    g_lb_img = dst;
    ocg_draw_control("lightbox.image", cur && cur->video ? "Play" : "Image", dst);
    if (cur && cur->video) {
        /* A video message: its poster with a play mark; the player plays it. */
        float pcx = (dst.left + dst.right) / 2, pcy = (dst.top + dst.bottom) / 2, pr = OCG_UIS(32);
        ocg_gfx_ellipse(rt, pcx, pcy, pr, pr, 0x000000, 0.55f);
        ocg_draw_lucide(rt, OCP_ICON_PLAY, ocg_draw_rf(pcx - pr / 2, pcy - pr / 2, pcx + pr / 2, pcy + pr / 2), 0xFFFFFF);
    }
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, cur && cur->video ? "Enter or click to play \xC2\xB7 \xE2\x86\x90 \xE2\x86\x92 to move \xC2\xB7 Esc to close"
                                    : "\xE2\x86\x90 \xE2\x86\x92 to move \xC2\xB7 Click outside or press Esc to close", ocg_draw_meta(),
              ocg_draw_rf(0, dst.bottom + 10, W, dst.bottom + 32), OCG_COL_MUTED);
    /* The backdrop under the picture, where the hint is: pressed, it closes,
     * as a click anywhere off the picture does (REQ-290). */
    ocg_draw_control("lightbox.close", "Close", ocg_draw_rf(0, dst.bottom + 4, W, H));
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
}

/* This component's state, as the other components reach it. */
int       ocg_lightbox_lb_i(void)    { return g_lb_i; }
ocg_rectf ocg_lightbox_lb_prev(void) { return g_lb_prev; }
ocg_rectf ocg_lightbox_lb_next(void) { return g_lb_next; }
ocg_rectf ocg_lightbox_lb_img(void)  { return g_lb_img; }
