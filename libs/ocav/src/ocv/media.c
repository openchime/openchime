/* The frame format's allocations, clock and conversions (media.h).
 *
 * BT.709 limited range throughout: Y in 16..235, Cb/Cr in 16..240. The
 * coefficients are the standard integer approximations, scaled by 256, so every
 * conversion here is integer arithmetic with rounding. */
#define _POSIX_C_SOURCE 200809L
#include "ocs/clock.h"
#include "ocs/port.h"      /* ocs_sleep_us */
#include "ocv/media.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Real time, never the held clock: a camera's pace (this file's own test
 * hold, below, is the media's). */
static int64_t system_clock_us(void) { return (int64_t)(ocs_clock_real_ns() / 1000u); }
static void sleep_us(int64_t us) { ocs_sleep_us(us); }
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* Between looks at the media threads. A page's own thread has to give the
 * browser its turn: the devices those threads wait on are the browser's. */
static void settle_pause(void) {
#ifdef __EMSCRIPTEN__
    if (emscripten_is_main_runtime_thread()) { emscripten_sleep(0); return; }
#endif
    sleep_us(200);
}
#endif

/* A test's hold on the clock (media.h): while held, the clock reads
 * `g_held_us` and moves only when the test advances it. Otherwise it is the
 * system's, plus `g_ahead_us`. */
static atomic_int     g_held;
static _Atomic int64_t g_held_us, g_ahead_us;
/* What each thread waiting on the held clock waits for (0: a free slot). */
#define WAITERS 64
static _Atomic int64_t g_wait_for[WAITERS];

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
/* The media threads (media.h). Settling numbers a look: a thread takes the number
 * where it would wait, and has settled when it comes to wait again with that
 * number, a whole pass of its loop having run between. */
typedef struct media_thread {
    ocs_thread_fn fn;
    void         *arg;
    unsigned      look, settled;
    struct media_thread *next;
} media_thread;
static ocs_once      g_th_once = OCS_ONCE_INIT;
static ocs_mutex     g_th_mu;
static media_thread *g_threads;
static atomic_uint   g_look = 1;
static _Thread_local media_thread *g_me;

static void th_mu_make(void) { ocs_mutex_init(&g_th_mu); }

static void *media_thread_main(void *arg) {
    media_thread *t = g_me = arg;
    void *r = t->fn(t->arg);
    ocs_mutex_lock(&g_th_mu);
    for (media_thread **pp = &g_threads; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; break; }
    ocs_mutex_unlock(&g_th_mu);
    free(t);
    return r;
}

int ocv_media_thread_create_harness(ocs_thread *th, ocs_thread_fn fn, void *arg) {
    ocs_once_run(&g_th_once, th_mu_make);
    media_thread *t = calloc(1, sizeof *t);
    if (!t) return -1;
    t->fn = fn; t->arg = arg;
    ocs_mutex_lock(&g_th_mu);
    int rc = ocs_thread_create(th, media_thread_main, t);
    if (rc == 0) { t->next = g_threads; g_threads = t; }
    else free(t);
    ocs_mutex_unlock(&g_th_mu);
    return rc;
}

/* 1 when the thread is to look again before it waits. */
static int look_again(void) {
    if (!g_me) return 0;
    unsigned now = atomic_load(&g_look);
    ocs_mutex_lock(&g_th_mu);
    int again = g_me->look != now;
    g_me->look = now;
    if (!again) g_me->settled = now;
    ocs_mutex_unlock(&g_th_mu);
    return again;
}
static int look_asked(void) { return g_me && g_me->look != atomic_load(&g_look); }

void ocv_media_idle_harness(void) { (void)look_again(); }

void ocv_media_clock_hold_at_harness(int64_t us) {
    if (atomic_load(&g_held)) return;
    atomic_store(&g_held_us, us);
    atomic_store(&g_held, 1);
}

void ocv_media_clock_settle_harness(void) {
    ocs_once_run(&g_th_once, th_mu_make);
    int64_t end = system_clock_us() + 5000000;
    /* Three looks: what one thread hands on, the next sees in a later one. */
    for (int k = 0; k < 3; k++) {
        unsigned n = atomic_fetch_add(&g_look, 1) + 1;
        for (;;) {
            int left = 0;
            ocs_mutex_lock(&g_th_mu);
            for (media_thread *t = g_threads; t; t = t->next) left |= t->settled != n;
            ocs_mutex_unlock(&g_th_mu);
            if (!left) break;
            if (system_clock_us() > end) return;
            settle_pause();
        }
    }
}
#else
static int look_again(void) { return 0; }
static int look_asked(void) { return 0; }
#endif

int64_t ocv_media_clock_us(void) {
    if (atomic_load(&g_held)) return atomic_load(&g_held_us);
    return system_clock_us() + atomic_load(&g_ahead_us);
}

void ocv_media_clock_hold(void) {
    if (atomic_load(&g_held)) return;
    atomic_store(&g_held_us, ocv_media_clock_us());
    atomic_store(&g_held, 1);
}

void ocv_media_clock_advance_us(int64_t us) {
    if (us <= 0) { atomic_store(&g_held, 0); atomic_store(&g_ahead_us, 0); return; }
    if (atomic_load(&g_held)) atomic_fetch_add(&g_held_us, us);
    else                      atomic_fetch_add(&g_ahead_us, us);
}

int ocv_media_clock_wait_until(int64_t at_us, int max_ms) {
    int64_t now = ocv_media_clock_us();
    if (now >= at_us) return 1;
    if (look_again()) return 0;
    if (!atomic_load(&g_held)) {
        int64_t d = at_us - now, cap = (int64_t)(max_ms > 0 ? max_ms : 0) * 1000;
        if (d > cap) { if (cap > 0) sleep_us(cap); return 0; }
        sleep_us(d);
        return 1;
    }
    /* Held: only the test moves it, so look again a moment at a time, at most
     * `max_ms` of real time, counted as waiting meanwhile. */
    int64_t end = system_clock_us() + (int64_t)(max_ms > 0 ? max_ms : 0) * 1000;
    int slot = -1;
    for (int i = 0; i < WAITERS && slot < 0; i++) {
        int64_t free_slot = 0;
        if (atomic_compare_exchange_strong(&g_wait_for[i], &free_slot, at_us)) slot = i;
    }
    int reached;
    while (!(reached = ocv_media_clock_us() >= at_us) && system_clock_us() < end && !look_asked()) sleep_us(500);
    if (slot >= 0) atomic_store(&g_wait_for[slot], 0);
    return reached;
}

int64_t ocv_media_clock_next_us(void) {
    int64_t now = ocv_media_clock_us(), next = 0;
    for (int i = 0; i < WAITERS; i++) {
        int64_t t = atomic_load(&g_wait_for[i]);
        if (t && t > now && (!next || t < next)) next = t;
    }
    return next;
}

int ocv_frame_alloc(ocm_frame *f, int width, int height) {
    memset(f, 0, sizeof *f);
    if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) return -1;
    size_t ys = (size_t)width * (size_t)height, cs = ys / 4;
    uint8_t *buf = malloc(ys + 2 * cs);
    if (!buf) return -1;
    f->width = width; f->height = height;
    f->plane[0] = buf; f->plane[1] = buf + ys; f->plane[2] = buf + ys + cs;
    f->stride[0] = width; f->stride[1] = f->stride[2] = width / 2;
    return 0;
}

void ocv_frame_free(ocm_frame *f) {
    if (f && f->plane[0]) free(f->plane[0]);
    if (f) memset(f, 0, sizeof *f);
}

void ocv_frame_copy(ocm_frame *dst, const ocm_frame *src) {
    dst->pts_us = src->pts_us;
    for (int p = 0; p < 3; p++) {
        int w = p ? src->width / 2 : src->width, h = p ? src->height / 2 : src->height;
        for (int r = 0; r < h; r++)
            memcpy(dst->plane[p] + r * dst->stride[p], src->plane[p] + r * src->stride[p], (size_t)w);
    }
}

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

void ocv_i420_from_nv12(ocm_frame *dst, const uint8_t *y, int y_stride,
                       const uint8_t *uv, int uv_stride) {
    int w = dst->width, h = dst->height;
    for (int r = 0; r < h; r++)
        memcpy(dst->plane[0] + r * dst->stride[0], y + r * y_stride, (size_t)w);
    for (int r = 0; r < h / 2; r++) {
        const uint8_t *s = uv + r * uv_stride;
        uint8_t *u = dst->plane[1] + r * dst->stride[1], *v = dst->plane[2] + r * dst->stride[2];
        for (int c = 0; c < w / 2; c++) { u[c] = s[2 * c]; v[c] = s[2 * c + 1]; }
    }
}

void ocv_i420_from_yuy2(ocm_frame *dst, const uint8_t *src, int stride) {
    int w = dst->width, h = dst->height;
    for (int r = 0; r < h; r++) {
        const uint8_t *s = src + r * stride;
        uint8_t *yy = dst->plane[0] + r * dst->stride[0];
        for (int c = 0; c < w; c++) yy[c] = s[2 * c];
        if (r & 1) continue;
        /* Chroma from the even row of each pair, averaged with the odd row. */
        const uint8_t *s2 = src + (r + 1) * stride;
        uint8_t *u = dst->plane[1] + (r / 2) * dst->stride[1], *v = dst->plane[2] + (r / 2) * dst->stride[2];
        for (int c = 0; c < w / 2; c++) {
            u[c] = (uint8_t)((s[4 * c + 1] + s2[4 * c + 1] + 1) >> 1);
            v[c] = (uint8_t)((s[4 * c + 3] + s2[4 * c + 3] + 1) >> 1);
        }
    }
}

/* Four bytes a pixel with red, green and blue at `ri`, `gi`, `bi`: BGRA as
 * Windows orders it, RGBA as a browser's canvas does. */
static void from_rgb4(ocm_frame *dst, const uint8_t *src, int stride, int ri, int gi, int bi) {
    int w = dst->width, h = dst->height;
    for (int r = 0; r < h; r++) {
        const uint8_t *s = src + r * stride;
        uint8_t *yy = dst->plane[0] + r * dst->stride[0];
        for (int c = 0; c < w; c++) {
            int b = s[4 * c + bi], g = s[4 * c + gi], rr = s[4 * c + ri];
            yy[c] = clamp8(((47 * rr + 157 * g + 16 * b + 128) >> 8) + 16);
        }
    }
    for (int r = 0; r < h / 2; r++) {
        uint8_t *u = dst->plane[1] + r * dst->stride[1], *v = dst->plane[2] + r * dst->stride[2];
        for (int c = 0; c < w / 2; c++) {
            int sb = 0, sg = 0, sr = 0;
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    const uint8_t *p = src + (2 * r + dy) * stride + 4 * (2 * c + dx);
                    sb += p[bi]; sg += p[gi]; sr += p[ri];
                }
            sb = (sb + 2) >> 2; sg = (sg + 2) >> 2; sr = (sr + 2) >> 2;
            u[c] = clamp8(((-26 * sr - 87 * sg + 112 * sb + 128) >> 8) + 128);
            v[c] = clamp8(((112 * sr - 102 * sg - 10 * sb + 128) >> 8) + 128);
        }
    }
}

void ocv_i420_from_bgra(ocm_frame *dst, const uint8_t *src, int stride) { from_rgb4(dst, src, stride, 2, 1, 0); }
void ocv_i420_from_rgba(ocm_frame *dst, const uint8_t *src, int stride) { from_rgb4(dst, src, stride, 0, 1, 2); }

void ocv_i420_to_bgra(const ocm_frame *src, uint8_t *dst, int dst_stride) {
    int w = src->width, h = src->height;
    for (int r = 0; r < h; r++) {
        const uint8_t *yy = src->plane[0] + r * src->stride[0];
        const uint8_t *u = src->plane[1] + (r / 2) * src->stride[1];
        const uint8_t *v = src->plane[2] + (r / 2) * src->stride[2];
        uint8_t *d = dst + r * dst_stride;
        for (int c = 0; c < w; c++) {
            int C = yy[c] - 16, D = u[c / 2] - 128, E = v[c / 2] - 128;
            d[4 * c]     = clamp8((298 * C + 541 * D + 128) >> 8);            /* B */
            d[4 * c + 1] = clamp8((298 * C - 55 * D - 136 * E + 128) >> 8);   /* G */
            d[4 * c + 2] = clamp8((298 * C + 459 * E + 128) >> 8);            /* R */
            d[4 * c + 3] = 255;
        }
    }
}

static void scale_plane(const uint8_t *s, int sw, int sh, int ss,
                        uint8_t *d, int dw, int dh, int ds) {
    for (int y = 0; y < dh; y++) {
        int fy = (int)(((int64_t)y * (sh - 1) << 8) / (dh > 1 ? dh - 1 : 1));
        int y0 = fy >> 8, y1 = y0 + 1 < sh ? y0 + 1 : y0, wy = fy & 255;
        for (int x = 0; x < dw; x++) {
            int fx = (int)(((int64_t)x * (sw - 1) << 8) / (dw > 1 ? dw - 1 : 1));
            int x0 = fx >> 8, x1 = x0 + 1 < sw ? x0 + 1 : x0, wx = fx & 255;
            int a = s[y0 * ss + x0], b = s[y0 * ss + x1], c = s[y1 * ss + x0], e = s[y1 * ss + x1];
            int top = a * (256 - wx) + b * wx, bot = c * (256 - wx) + e * wx;
            d[y * ds + x] = (uint8_t)((top * (256 - wy) + bot * wy + 32768) >> 16);
        }
    }
}

void ocv_i420_scale(const ocm_frame *src, ocm_frame *dst) {
    dst->pts_us = src->pts_us;
    scale_plane(src->plane[0], src->width, src->height, src->stride[0],
                dst->plane[0], dst->width, dst->height, dst->stride[0]);
    for (int p = 1; p < 3; p++)
        scale_plane(src->plane[p], src->width / 2, src->height / 2, src->stride[p],
                    dst->plane[p], dst->width / 2, dst->height / 2, dst->stride[p]);
}

int ocv_i420_view(const ocm_frame *f, int x, int y, int w, int h, ocm_frame *view) {
    memset(view, 0, sizeof *view);
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || ((x | y | w | h) & 1) ||
        x + w > f->width || y + h > f->height) return -1;
    view->width = w; view->height = h;
    view->pts_us = f->pts_us;
    view->plane[0] = f->plane[0] + (size_t)y * f->stride[0] + x;
    view->plane[1] = f->plane[1] + (size_t)(y / 2) * f->stride[1] + x / 2;
    view->plane[2] = f->plane[2] + (size_t)(y / 2) * f->stride[2] + x / 2;
    for (int p = 0; p < 3; p++) view->stride[p] = f->stride[p];
    return 0;
}

void ocv_i420_fill(ocm_frame *f, uint8_t y, uint8_t u, uint8_t v) {
    const uint8_t val[3] = { y, u, v };
    for (int p = 0; p < 3; p++) {
        int w = p ? f->width / 2 : f->width, h = p ? f->height / 2 : f->height;
        for (int r = 0; r < h; r++) memset(f->plane[p] + (size_t)r * f->stride[p], val[p], (size_t)w);
    }
}

void ocv_i420_fit(const ocm_frame *src, ocm_frame *dst) {
    int w = dst->width, h = (int)((int64_t)dst->width * src->height / src->width);
    if (h > dst->height) { h = dst->height; w = (int)((int64_t)dst->height * src->width / src->height); }
    w &= ~1; h &= ~1;
    if (w < 2) w = 2;
    if (h < 2) h = 2;
    int x = ((dst->width - w) / 2) & ~1, y = ((dst->height - h) / 2) & ~1;
    if (w != dst->width || h != dst->height) ocv_i420_fill(dst, 16, 128, 128);   /* black, limited range */
    ocm_frame view;
    if (ocv_i420_view(dst, x, y, w, h, &view) == 0) ocv_i420_scale(src, &view);
    dst->pts_us = src->pts_us;
}

void ocv_inset_rect(int fw, int fh, int cw, int ch, int corner, int *x, int *y, int *w, int *h) {
    int bw = (fw / 5) & ~1;
    int bh = cw > 0 ? (int)((int64_t)bw * ch / cw) & ~1 : 0;
    if (bh > fh / 2) { bh = (fh / 2) & ~1; bw = ch > 0 ? (int)((int64_t)bh * cw / ch) & ~1 : 0; }
    int m = (fw / 50) & ~1;
    *w = bw; *h = bh;
    *x = (corner == OCV_CORNER_BL || corner == OCV_CORNER_TL) ? m : (fw - m - bw) & ~1;
    *y = (corner == OCV_CORNER_TR || corner == OCV_CORNER_TL) ? m : (fh - m - bh) & ~1;
}

void ocv_i420_inset(ocm_frame *dst, const ocm_frame *cam, int corner) {
    int x, y, w, h;
    ocv_inset_rect(dst->width, dst->height, cam->width, cam->height, corner, &x, &y, &w, &h);
    if (w < 8 || h < 8) return;
    ocm_frame box, pic;
    if (ocv_i420_view(dst, x, y, w, h, &box) != 0) return;
    ocv_i420_fill(&box, 235, 128, 128);                  /* the border: white, limited range */
    if (ocv_i420_view(dst, x + 2, y + 2, w - 4, h - 4, &pic) != 0) return;
    ocv_i420_scale(cam, &pic);
}
