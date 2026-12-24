/* The lightbox's documents: a PDF a page at a time, each drawn by the daemon when it
 * is asked for (REQ-416), the one after it asked for meanwhile. */

#include "ocg/lightbox.h"

static uint64_t  g_doc;                  /* the one open, and where in it */
static uint32_t  g_page;
static ocg_rectf g_save;
static uint64_t  g_asked;                /* the page last asked for */

void ocg_lightbox_watch(void) {
    static oca_client *cl;
    static uint64_t shown;
    if (cl != ocg_ui_client()) {               /* what was asked of the other is not this one's to answer */
        cl = ocg_ui_client();
        g_asked = 0;
        ocg_draw_thumb_pending_set(0);
        ocg_draw_thumbs_retry();
        ocg_msgtext_snips_retry();
    }
    if (shown == ocg_ui_lightbox()) return;
    shown = ocg_ui_lightbox();
    if (g_asked && ocg_draw_thumb_pending() == g_asked && cl) {      /* a page nobody is looking at any more */
        oca_client_drop_pages(cl, g_doc);
        ocg_draw_thumb_pending_set(0);
    }
    g_asked = 0;
    if (shown) ocg_draw_thumbs_retry();        /* opened again, what could not be shown is tried again */
}

const oca_attachment *ocg_lightbox_pdf(void) {
    const oca_model *m = ocg_ui_model();
    const oca_channel *c = m && ocg_ui_lightbox() ? oca_model_channel((oca_model *)m, ocg_ui_sel()) : NULL;
    for (size_t i = 0; c && i < c->n_msgs; i++)
        for (int k = 0; k < c->msgs[i].n_attach; k++) {
            const oca_attachment *a = &c->msgs[i].attach[k];
            if (a->id == ocg_ui_lightbox()) return !c->msgs[i].deleted && !a->reclaimed && ocg_draw_mime_is_pdf(a->mime) ? a : NULL;
        }
    return NULL;
}

static uint32_t pages(void) { return oca_model_pdf_pages(ocg_ui_model(), g_doc); }
static uint64_t key_of(uint32_t page) { return OCG_IMG_KEY(OCA_PAGE_ID(g_doc, page), OCW_PREVIEW_RUNG_PAGE_WIRE); }

static void go(int64_t to) {
    const uint32_t n = pages();
    if (to < 0) to = 0;
    if (!n || to == g_page) return;
    if (to >= n) to = n - 1;
    g_page = (uint32_t)to;
    ocg_ui_invalidate();
}
void ocg_lightbox_pdf_step(int d) { go((int64_t)g_page + d); }

int ocg_lightbox_pdf_key(int key) {
    if (!ocg_lightbox_pdf()) return 0;
    switch (key) {
    case OCG_KEY_PRIOR: case OCG_KEY_LEFT: case OCG_KEY_UP:    go((int64_t)g_page - 1); return 1;
    case OCG_KEY_NEXT: case OCG_KEY_RIGHT: case OCG_KEY_DOWN: case OCG_KEY_SPACE: go((int64_t)g_page + 1); return 1;
    case OCG_KEY_HOME: go(0); return 1;
    case OCG_KEY_END:  go(UINT32_MAX); return 1;
    default: return 0;
    }
}

int ocg_lightbox_pdf_click(ocg_window *hwnd, float x, float y) {
    const oca_attachment *a = ocg_lightbox_pdf();
    if (!a) return 0;
    if (ocg_draw_in_rect(g_save, x, y)) { ocg_draw_download_attachment(hwnd, a); return 1; }
    return ocg_draw_in_rect(ocg_lightbox_lb_img(), x, y);          /* the page itself: to be read, not to close it */
}

/* Ask for a page, one at a time: the daemon draws it first, so it has longer than an image. */
static void want(uint32_t page) {
    const uint64_t key = key_of(page);
    if (ocg_draw_thumb_get(NULL, key, NULL, NULL) || ocg_draw_thumb_failed(key) || ocg_draw_thumb_pending() || !ocg_ui_client()) return;
    ocg_draw_thumb_pending_set(g_asked = key);
    oca_client_fetch_page(ocg_ui_client(), g_doc, page);
}

void ocg_lightbox_pdf_draw(ocg_gfx *rt, const oca_attachment *at, float W, float H, ocg_rectf *prev, ocg_rectf *next, ocg_rectf *page) {
    if (g_doc != at->id) { g_doc = at->id; g_page = 0; }
    const uint32_t n = pages();
    ocg_gfx_fill(rt, ocg_draw_gr(ocg_draw_rf(0, 0, W, H)), 0x000000, 0.82f);

    char head[sizeof at->filename + 64];
    if (n) snprintf(head, sizeof head, "%s  \xC2\xB7  Page %u of %u", at->filename, g_page + 1, n);
    else   snprintf(head, sizeof head, "%s", at->filename);
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, head, ocg_draw_meta(), ocg_draw_rf(W * 0.15f, 14, W * 0.85f, 38), 0xFFFFFF);
    ocg_draw_meta()->align = ST_ALIGN_LEFT;

    float bw = OCG_UIS(44), bh = OCG_UIS(64), sw = OCG_UIS(64);
    g_save = ocg_draw_rf(W - 12 - sw, 10, W - 12, 10 + OCG_UIS(30));
    if (g_page > 0)     *prev = ocg_draw_rf(12, (H - bh) / 2, 12 + bw, (H + bh) / 2);
    if (g_page + 1 < n) *next = ocg_draw_rf(W - 12 - bw, (H - bh) / 2, W - 12, (H + bh) / 2);
    const struct { ocg_rectf r; const char *t, *id, *name; } b[3] = {
        { *prev, "\xE2\x80\xB9", "lightbox.prev", "Previous page" }, { *next, "\xE2\x80\xBA", "lightbox.next", "Next page" }, { g_save, "Save", "lightbox.save", "Save" },
    };
    for (int k = 0; k < 3; k++) {
        if (b[k].r.right <= b[k].r.left) continue;
        int hot = ocg_draw_in_rect(b[k].r, ocg_draw_mouse_x(), ocg_draw_mouse_y());
        ocg_fmtw *f = k < 2 ? ocg_draw_display() : ocg_draw_meta();
        ocg_draw_fill_round_a(rt, b[k].r, OCG_R_CONTROL, 0x000000, hot ? 0.75f : 0.45f);
        f->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, b[k].t, f, k < 2 ? ocg_draw_rf(b[k].r.left, b[k].r.top + bh / 2 - OCG_UIS(18), b[k].r.right, b[k].r.bottom) : ocg_draw_rf(b[k].r.left, b[k].r.top + OCG_UIS(6), b[k].r.right, b[k].r.bottom), 0xFFFFFF);
        f->align = ST_ALIGN_LEFT;
        ocg_draw_control(b[k].id, b[k].name, b[k].r);
    }

    /* This page, then, once it is here, the one after it. */
    unsigned iw = 0, ih = 0;
    ocg_gfx_tex *bmp = ocg_draw_thumb_get(rt, key_of(g_page), &iw, &ih);
    const int failed = ocg_draw_thumb_failed(key_of(g_page));
    if (!bmp) want(g_page);
    else if (g_page + 1 < n) want(g_page + 1);
    /* Meanwhile the first page small, drawn larger, rather than nothing. */
    if (!bmp && !failed && !g_page) bmp = ocg_draw_thumb_get(rt, OCG_IMG_KEY(g_doc, OCW_PREVIEW_RUNG_INLINE_WIRE), &iw, &ih);
    float top = 52, bottom = H - 44;
    if (bmp && iw && ih) {
        float mw = W - 2 * (bw + 24), mh = bottom - top, sc = mw / (float)iw;
        if (mh / (float)ih < sc) sc = mh / (float)ih;
        ocg_rectf dst = ocg_draw_rf((W - (float)iw * sc) / 2, top + (mh - (float)ih * sc) / 2, (W + (float)iw * sc) / 2, top + (mh + (float)ih * sc) / 2);
        ocg_gfx_tex_draw(rt, bmp, ocg_draw_gr(dst), 0.0f, 1.0f);
        *page = dst;
        char nm[64];
        snprintf(nm, sizeof nm, "Page %u", g_page + 1);
        ocg_draw_control("lightbox.page", nm, dst);
    } else {
        ocg_draw_meta()->align = ST_ALIGN_CENTER;
        ocg_draw_text(rt, !failed ? "Loading\xE2\x80\xA6" : n ? "This page can't be shown. Save the file to open it in another program."
                                                             : "This PDF can't be shown here. Save it to open it in another program.",
                      ocg_draw_meta(), ocg_draw_rf(0, H / 2 - 12, W, H / 2 + 12), failed ? 0xFFFFFF : OCG_COL_MUTED);
        ocg_draw_meta()->align = ST_ALIGN_LEFT;
    }
    ocg_draw_meta()->align = ST_ALIGN_CENTER;
    ocg_draw_text(rt, n > 1 ? "\xE2\x86\x90 \xE2\x86\x92 to turn the page \xC2\xB7 Click outside or press Esc to close" : "Click outside or press Esc to close",
                  ocg_draw_meta(), ocg_draw_rf(0, H - 32, W, H - 8), OCG_COL_MUTED);
    ocg_draw_control("lightbox.close", "Close", ocg_draw_rf(0, H - 36, W, H));
    ocg_draw_meta()->align = ST_ALIGN_LEFT;
}
