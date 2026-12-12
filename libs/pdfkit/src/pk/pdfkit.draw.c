/*
 * The draw device: shapes, images and shadings put on a pixmap through the clips, the
 * transparency groups and the blend modes of ISO 32000-2 §11. A group is a layer of its
 * own, its colours carrying their alpha, laid on the one below when it ends.
 */
#include "pk/pdfkit.priv.h"

typedef struct layer {
    struct layer *under;
    pk_irect box;
    float *px;                            /* RGBA, the colour times its alpha */
    float *bd;                            /* what was below as it began: a group that is not isolated, or knocks out */
    float *ga;                            /* then, the group's own alpha */
    int isolated, knockout, n_clips;      /* the clips there were */
    double alpha; pk_blend blend;
    int mask, lum; float back[3];         /* a soft mask being drawn */
    int tile; pk_matrix tm; pk_rect area; double xs, ys;
} layer;
typedef struct { pk_irect box; uint8_t *v; } clip;
typedef struct { pk_device d; pk_pixmap *pix; layer *top; clip *c; int n_c, cap_c; } draw;

static pk_irect clip_box(const draw *d) { pk_irect b = d->top->box; return d->n_c ? pk_iand(d->c[d->n_c - 1].box, b) : b; }

/* --- blending (§11.3.5) ------------------------------------------------------------------------------- */

static float lumi(const float *c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }
static float minf(float a, float b) { return a < b ? a : b; }
static float maxf(float a, float b) { return a > b ? a : b; }
static void set_lum(float *c, float l) {
    float d = l - lumi(c), n, x;
    for (int i = 0; i < 3; i++) c[i] += d;
    n = minf(c[0], minf(c[1], c[2])); x = maxf(c[0], maxf(c[1], c[2])); l = lumi(c);
    if (n < 0) for (int i = 0; i < 3; i++) c[i] = l + (c[i] - l) * l / (l - n);
    if (x > 1) for (int i = 0; i < 3; i++) c[i] = l + (c[i] - l) * (1 - l) / (x - l);
}
static float sat(const float *c) { return maxf(c[0], maxf(c[1], c[2])) - minf(c[0], minf(c[1], c[2])); }
static void set_sat(float *c, float s) { float n = minf(c[0], minf(c[1], c[2])), x = maxf(c[0], maxf(c[1], c[2])); for (int i = 0; i < 3; i++) c[i] = x > n ? (c[i] - n) * s / (x - n) : 0; }

static float one(pk_blend m, float b, float s) {
    switch (m) {
    case PK_BM_MULTIPLY: return b * s;
    case PK_BM_SCREEN: return b + s - b * s;
    case PK_BM_OVERLAY: return b <= 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case PK_BM_HARD: return s <= 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case PK_BM_DARKEN: return minf(b, s);
    case PK_BM_LIGHTEN: return maxf(b, s);
    case PK_BM_DODGE: return b <= 0 ? 0 : s >= 1 ? 1 : minf(1, b / (1 - s));
    case PK_BM_BURN: return b >= 1 ? 1 : s <= 0 ? 0 : 1 - minf(1, (1 - b) / s);
    case PK_BM_SOFT: { if (s <= 0.5f) return b - (1 - 2 * s) * b * (1 - b); float d = b <= 0.25f ? ((16 * b - 12) * b + 4) * b : (float)pk_sqrt((double)b); return b + (2 * s - 1) * (d - b); }
    case PK_BM_DIFFERENCE: return b > s ? b - s : s - b;
    case PK_BM_EXCLUSION: return b + s - 2 * b * s;
    default: return s;
    }
}
static void blend(pk_blend m, const float *b, const float *s, float *o) {
    if (m < PK_BM_HUE) { for (int i = 0; i < 3; i++) o[i] = one(m, b[i], s[i]); return; }
    if (m == PK_BM_HUE) { memcpy(o, s, 12); set_sat(o, sat(b)); set_lum(o, lumi(b)); }
    else if (m == PK_BM_SATURATION) { memcpy(o, b, 12); set_sat(o, sat(s)); set_lum(o, lumi(b)); }
    else if (m == PK_BM_COLOR) { memcpy(o, s, 12); set_lum(o, lumi(b)); }
    else { memcpy(o, b, 12); set_lum(o, lumi(s)); }
}

/* Colour `s` at alpha `a` over `d`, which carries its own. */
static void over(float *d, const float *s, float a, pk_blend m) {
    float c[3];
    const float *q = s;
    if (m != PK_BM_NORMAL && d[3] > 0) {
        float b[3], r[3];
        for (int i = 0; i < 3; i++) b[i] = minf(1, d[i] / d[3]);
        blend(m, b, s, r);
        for (int i = 0; i < 3; i++) c[i] = (1 - d[3]) * s[i] + d[3] * r[i];
        q = c;
    }
    for (int i = 0; i < 3; i++) d[i] = d[i] * (1 - a) + q[i] * a;
    d[3] = d[3] + a - d[3] * a;
}

/* One pixel of layer `l` at `i`: `cov` how much of it the shape covers. */
static inline void dab(layer *l, size_t i, const float *s, float cov, float a, pk_blend m) {
    float *d = l->px + 4 * i;
    if (l->knockout) {                                        /* over what was there first, not over what came since */
        float t[4] = { 0, 0, 0, 0 };
        if (l->bd) memcpy(t, l->bd + 4 * i, sizeof t);
        over(t, s, a, m);
        for (int k = 0; k < 4; k++) d[k] = d[k] * (1 - cov) + t[k] * cov;
        if (l->ga) l->ga[i] = l->ga[i] * (1 - cov) + a * cov;
        return;
    }
    over(d, s, a * cov, m);
    if (l->ga) l->ga[i] += a * cov - l->ga[i] * a * cov;
}

/* --- clips ------------------------------------------------------------------------------------------------- */

static void push_clip(draw *d, pk_irect box, uint8_t *v) {            /* takes `v` */
    pk_context *c = d->d.ctx;
    if (d->n_c == d->cap_c) { int cap = d->cap_c ? d->cap_c * 2 : 32; clip *g = pk_realloc(c, d->c, (size_t)cap * sizeof *g); if (!g) { pk_free(c, v); return; } d->c = g; d->cap_c = cap; }
    const clip *u = d->n_c ? &d->c[d->n_c - 1] : NULL;
    pk_irect b = u ? pk_iand(box, u->box) : box;
    if (v && (b.x1 <= b.x0 || b.y1 <= b.y0)) { pk_free(c, v); v = NULL; }
    if (u && u->v && b.x1 > b.x0 && b.y1 > b.y0) {
        int w = b.x1 - b.x0;
        uint8_t *n = pk_malloc(c, (size_t)w * (size_t)(b.y1 - b.y0));
        if (!n) { pk_free(c, v); b.x1 = b.x0; v = NULL; }
        else {
            for (int y = b.y0; y < b.y1; y++) {
                const uint8_t *q = u->v + (size_t)(y - u->box.y0) * (size_t)(u->box.x1 - u->box.x0) + (size_t)(b.x0 - u->box.x0), *p = v ? v + (size_t)(y - box.y0) * (size_t)(box.x1 - box.x0) + (size_t)(b.x0 - box.x0) : NULL;
                uint8_t *o = n + (size_t)(y - b.y0) * (size_t)w;
                for (int x = 0; x < w; x++) o[x] = p ? (uint8_t)((p[x] * q[x] + 127) / 255) : q[x];
            }
            pk_free(c, v);
            v = n;
        }
    } else if (v && (b.x0 != box.x0 || b.x1 != box.x1 || b.y0 != box.y0 || b.y1 != box.y1)) {
        int w = b.x1 - b.x0;
        for (int y = b.y0; y < b.y1; y++) memmove(v + (size_t)(y - b.y0) * (size_t)w, v + (size_t)(y - box.y0) * (size_t)(box.x1 - box.x0) + (size_t)(b.x0 - box.x0), (size_t)w);
    }
    d->c[d->n_c++] = (clip){ b, v };
}
static void d_pop(pk_device *p) { draw *d = (draw *)p; if (d->n_c > d->top->n_clips) pk_free(p->ctx, d->c[--d->n_c].v); }
static int mask_of(draw *d, const pk_path *path, int eo, const pk_stroke *pen, pk_matrix m, pk_mask *k) {
    pk_path o = { .ctx = d->d.ctx };
    memset(k, 0, sizeof *k);
    if (!pen) return pk_fill_mask(d->d.ctx, path, m, eo, clip_box(d), k);
    int rc = pk_stroke_path(path, pen, m, &o);
    if (!rc) rc = pk_fill_mask(d->d.ctx, &o, pk_identity, 0, clip_box(d), k);
    pk_path_drop(&o);
    return rc;
}
static void d_clip(pk_device *p, const pk_path *path, int eo, const pk_stroke *pen, pk_matrix m) {
    draw *d = (draw *)p;
    pk_mask k;
    if (mask_of(d, path, eo, pen, m, &k) != 0) { memset(&k, 0, sizeof k); }
    if (!k.v) k.box.x1 = k.box.x0;
    push_clip(d, k.box, k.v);
}

/* --- painting ------------------------------------------------------------------------------------------------ */

/* Over `box`, through the clip: `cov` a byte a pixel (NULL all), and colour `rgb` or, where
 * `tex` is, RGBA bytes. */
static void paint(draw *d, pk_irect box, const uint8_t *cov, const float *rgb, const uint8_t *tex, double alpha, pk_blend m) {
    layer *l = d->top;
    const clip *c = d->n_c ? &d->c[d->n_c - 1] : NULL;
    pk_irect b = pk_iand(box, clip_box(d));
    size_t w = (size_t)(box.x1 - box.x0);
    for (int y = b.y0; y < b.y1; y++) {
        size_t at = (size_t)(y - box.y0) * w;
        const uint8_t *cv = c && c->v ? c->v + (size_t)(y - c->box.y0) * (size_t)(c->box.x1 - c->box.x0) : NULL;
        if (!pk_ok(d->d.ctx)) return;
        for (int x = b.x0; x < b.x1; x++) {
            size_t i = at + (size_t)(x - box.x0);
            int k = cov ? cov[i] : 255;
            if (!k) continue;
            if (cv) { int q = cv[x - c->box.x0]; if (!q) continue; k = (k * q + 127) / 255; }
            float s[3], a = (float)alpha;
            if (tex) { const uint8_t *t = tex + 4 * i; if (!t[3]) continue; for (int z = 0; z < 3; z++) s[z] = t[z] / 255.0f; a *= t[3] / 255.0f; } else memcpy(s, rgb, sizeof s);
            dab(l, (size_t)(y - l->box.y0) * (size_t)(l->box.x1 - l->box.x0) + (size_t)(x - l->box.x0), s, k / 255.0f, a, m);
        }
    }
}

static void d_fill(pk_device *p, const pk_path *path, int eo, const pk_stroke *pen, pk_matrix m, const pk_paint *q) {
    draw *d = (draw *)p;
    pk_mask k;
    if (mask_of(d, path, eo, pen, m, &k) == 0 && k.v) paint(d, k.box, k.v, q->rgb, NULL, q->alpha, q->blend);
    pk_free(p->ctx, k.v);
}

static void d_shade(pk_device *p, const pk_shade *s, pk_matrix m, const pk_paint *q, int background) {
    draw *d = (draw *)p;
    pk_irect b = clip_box(d);
    pk_rect r;
    if (pk_shade_bbox(s, &r)) {
        pk_path pa = { .ctx = p->ctx };
        pk_rectto(&pa, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
        d_clip(p, &pa, 0, NULL, m);
        pk_path_drop(&pa);
        b = clip_box(d);
    }
    if (b.x1 > b.x0 && b.y1 > b.y0) {
        uint8_t *t = pk_malloc(p->ctx, (size_t)(b.x1 - b.x0) * (size_t)(b.y1 - b.y0) * 4);
        if (t && pk_paint_shade(p->ctx, s, m, b, t, background) == 0) paint(d, b, NULL, NULL, t, q->alpha, q->blend);
        pk_free(p->ctx, t);
    }
    if (pk_shade_bbox(s, &r)) d_pop(p);
}

/* --- images ---------------------------------------------------------------------------------------------------- */

/* `n` bytes a pixel made smaller by whole numbers, each the mean of what it takes the place of. */
static uint8_t *reduce(pk_context *c, const uint8_t *in, int w, int h, int n, int fx, int fy, int *ow, int *oh) {
    *ow = (w + fx - 1) / fx; *oh = (h + fy - 1) / fy;
    uint8_t *o = pk_malloc(c, (size_t)*ow * (size_t)*oh * (size_t)n);
    uint32_t *sum = pk_malloc(c, (size_t)*ow * (size_t)n * sizeof *sum);
    for (int y = 0; o && sum && y < *oh; y++) {
        int y1 = (y + 1) * fy < h ? (y + 1) * fy : h, rows = y1 - y * fy;
        memset(sum, 0, (size_t)*ow * (size_t)n * sizeof *sum);
        if (!pk_ok(c)) break;
        for (int j = y * fy; j < y1; j++) { const uint8_t *r = in + (size_t)j * (size_t)w * (size_t)n; for (int x = 0, q = 0, k = 0; x < w; x++) { for (int z = 0; z < n; z++) sum[q * n + z] += *r++; if (++k == fx) { k = 0; q++; } } }
        for (int x = 0; x < *ow; x++) { uint32_t cnt = (uint32_t)rows * (uint32_t)((x + 1) * fx <= w ? fx : w - x * fx); for (int z = 0; z < n; z++) o[((size_t)y * (size_t)*ow + (size_t)x) * (size_t)n + (size_t)z] = (uint8_t)((sum[x * n + z] + cnt / 2) / cnt); }
    }
    pk_free(c, sum);
    return o;
}

typedef struct { const uint8_t *p; uint8_t *own; int w, h, n, smooth; } source;
static source source_of(pk_context *c, const uint8_t *px, int w, int h, int n, double dw, double dh, int smooth) {
    source s = { px, NULL, w, h, n, smooth };
    int fx = dw >= 1 ? (int)(w / dw) : w, fy = dh >= 1 ? (int)(h / dh) : h;
    if (fx < 1) fx = 1;
    if (fy < 1) fy = 1;
    if (fx > 4096) fx = 4096;
    if (fy > 4096) fy = 4096;
    if (fx > 1 || fy > 1) { s.own = reduce(c, px, w, h, n, fx, fy, &s.w, &s.h); s.p = s.own; s.smooth = 1; }
    else if (w > dw * 1.01 || h > dh * 1.01) s.smooth = 1;
    return s;
}
static void sample(const source *s, double u, double v, uint8_t *o) {
    double x = u * s->w, y = v * s->h;
    if (!s->smooth) {
        int i = (int)pk_clamp(pk_floor(x), 0, s->w - 1), j = (int)pk_clamp(pk_floor(y), 0, s->h - 1);
        memcpy(o, s->p + ((size_t)j * (size_t)s->w + (size_t)i) * (size_t)s->n, (size_t)s->n);
        return;
    }
    x -= 0.5; y -= 0.5;
    int i = (int)pk_floor(x), j = (int)pk_floor(y), fx = (int)((x - i) * 256), fy = (int)((y - j) * 256);
    int i0 = i < 0 ? 0 : i >= s->w ? s->w - 1 : i, i1 = i + 1 < 0 ? 0 : i + 1 >= s->w ? s->w - 1 : i + 1, j0 = j < 0 ? 0 : j >= s->h ? s->h - 1 : j, j1 = j + 1 < 0 ? 0 : j + 1 >= s->h ? s->h - 1 : j + 1;
    const uint8_t *a = s->p + (size_t)j0 * (size_t)s->w * (size_t)s->n, *b = s->p + (size_t)j1 * (size_t)s->w * (size_t)s->n;
    for (int k = 0; k < s->n; k++) o[k] = (uint8_t)(((a[i0 * s->n + k] * (256 - fx) + a[i1 * s->n + k] * fx) * (256 - fy) + (b[i0 * s->n + k] * (256 - fx) + b[i1 * s->n + k] * fx) * fy + 32768) >> 16);
}

static void d_image(pk_device *p, const pk_image *im, pk_matrix m, const pk_paint *q) {
    draw *d = (draw *)p;
    pk_context *c = p->ctx;
    double dw = pk_sqrt(m.a * m.a + m.b * m.b), dh = pk_sqrt(m.c * m.c + m.d * m.d);
    pk_path pa = { .ctx = c };
    pk_mask k = { { 0, 0, 0, 0 }, NULL };
    int upright = (m.b == 0 && m.c == 0) || (m.a == 0 && m.d == 0), ok;
    if (upright) {
        /* Square to the page: to whole pixels, so the strips a picture comes in meet. */
        pk_rect r = pk_rect_by((pk_rect){ 0, 0, 1, 1 }, m);
        double x0 = pk_floor(r.x0 + 0.001), y0 = pk_floor(r.y0 + 0.001), x1 = -pk_floor(-(r.x1 - 0.001)), y1 = -pk_floor(-(r.y1 - 0.001));
        if (x1 <= x0) x1 = x0 + 1;
        if (y1 <= y0) y1 = y0 + 1;
        if (r.x1 <= r.x0 || r.y1 <= r.y0) return;
        pk_matrix g = { (x1 - x0) / (r.x1 - r.x0), 0, 0, (y1 - y0) / (r.y1 - r.y0), 0, 0 };
        g.e = x0 - r.x0 * g.a;
        g.f = y0 - r.y0 * g.d;
        m = pk_concat(m, g);
        k.box = pk_iand(pk_iround((pk_rect){ x0, y0, x1, y1 }), clip_box(d));
    } else {
        pk_rectto(&pa, 0, 0, 1, 1);
        int rc = pk_fill_mask(c, &pa, m, 0, clip_box(d), &k);
        pk_path_drop(&pa);
        if (rc != 0 || !k.v) return;
    }
    pk_matrix inv = pk_invert(m, &ok);
    int w = k.box.x1 - k.box.x0, h = k.box.y1 - k.box.y0;
    if (!ok || w <= 0 || h <= 0) { pk_free(c, k.v); return; }
    source s = source_of(c, im->px, im->w, im->h, im->n, dw, dh, im->interpolate), a = { 0 };
    if (im->alpha) a = source_of(c, im->alpha, im->aw, im->ah, 1, dw, dh, im->interpolate);
    uint8_t *t = pk_malloc(c, (size_t)w * (size_t)h * 4);
    if (t && s.p && (!im->alpha || a.p)) {
        for (int y = 0; y < h && pk_ok(c); y++) for (int x = 0; x < w; x++) {
            double u, v;
            uint8_t *o = t + ((size_t)y * (size_t)w + (size_t)x) * 4, z = 255;
            pk_apply(inv, k.box.x0 + x + 0.5, k.box.y0 + y + 0.5, &u, &v);
            v = 1 - v;
            if (im->n == 1) { sample(&s, u, v, &z); for (int i = 0; i < 3; i++) o[i] = (uint8_t)(q->rgb[i] * 255 + 0.5f); o[3] = z; continue; }
            sample(&s, u, v, o);
            if (im->alpha) sample(&a, u, v, &z);
            o[3] = z;
        }
        if (!c->err) paint(d, k.box, k.v, NULL, t, q->alpha, q->blend);
    }
    pk_free(c, t); pk_free(c, s.own); pk_free(c, a.own); pk_free(c, k.v);
}
void pk_drop_image(pk_context *c, pk_image *im) { if (im) { pk_free(c, im->px); pk_free(c, im->alpha); pk_free(c, im); } }

/* --- layers ------------------------------------------------------------------------------------------------------- */

static layer *push(draw *d, pk_irect box) {
    pk_context *c = d->d.ctx;
    layer *l = pk_calloc(c, 1, sizeof *l);
    size_t n = (size_t)(box.x1 - box.x0) * (size_t)(box.y1 - box.y0);
    if (!l) return NULL;
    l->px = pk_calloc(c, n ? n : 1, 4 * sizeof(float));
    if (!l->px) { pk_free(c, l); return NULL; }
    l->box = box;
    l->under = d->top;
    l->n_clips = d->n_c;
    l->isolated = 1;
    l->alpha = 1;
    d->top = l;
    return l;
}
/* The top one off, its clips with it; the caller's to free. */
static layer *pop(draw *d) { layer *l = d->top; while (d->n_c > l->n_clips) pk_free(d->d.ctx, d->c[--d->n_c].v); d->top = l->under; return l; }
static void gone(draw *d, layer *l) { pk_context *c = d->d.ctx; pk_free(c, l->px); pk_free(c, l->bd); pk_free(c, l->ga); pk_free(c, l); }

static void d_group(pk_device *p, pk_rect box, int isolated, int knockout, double alpha, pk_blend m) {
    draw *d = (draw *)p;
    pk_irect b = pk_iand(pk_iround(box), clip_box(d));
    layer *u = d->top, *l = push(d, b);
    if (!l) return;
    l->alpha = alpha; l->blend = m; l->knockout = knockout;
    if (isolated) return;
    size_t w = (size_t)(b.x1 - b.x0), h = (size_t)(b.y1 - b.y0), n = w * h;
    if (!(l->bd = pk_malloc(p->ctx, (n ? n : 1) * 4 * sizeof(float))) || !(l->ga = pk_calloc(p->ctx, n ? n : 1, sizeof(float)))) return;
    for (size_t y = 0; y < h; y++) memcpy(l->bd + 4 * y * w, u->px + 4 * (((size_t)(b.y0 - u->box.y0) + y) * (size_t)(u->box.x1 - u->box.x0) + (size_t)(b.x0 - u->box.x0)), w * 4 * sizeof(float));
    memcpy(l->px, l->bd, n * 4 * sizeof(float));
    l->isolated = 0;
}

static void d_end_group(pk_device *p) {
    draw *d = (draw *)p;
    if (!d->top->under || d->top->mask || d->top->tile) return;
    layer *l = pop(d), *u = d->top;
    const clip *c = d->n_c ? &d->c[d->n_c - 1] : NULL;
    size_t w = (size_t)(l->box.x1 - l->box.x0);
    for (int y = l->box.y0; y < l->box.y1 && pk_ok(p->ctx); y++) for (int x = l->box.x0; x < l->box.x1; x++) {
        size_t i = (size_t)(y - l->box.y0) * w + (size_t)(x - l->box.x0);
        const float *s = l->px + 4 * i;
        float a = l->ga ? l->ga[i] : s[3], r[3], k = 1;
        if (!(a > 0)) continue;
        if (c && c->v) { k = c->v[(size_t)(y - c->box.y0) * (size_t)(c->box.x1 - c->box.x0) + (size_t)(x - c->box.x0)] / 255.0f; if (k == 0) continue; }
        for (int z = 0; z < 3; z++) r[z] = s[3] > 0 ? minf(1, s[z] / s[3]) : 0;
        if (l->bd && l->bd[4 * i + 3] > 0) {                  /* what was below taken back out of it (§11.4.8) */
            float b0 = l->bd[4 * i + 3];
            for (int z = 0; z < 3; z++) { float q = l->bd[4 * i + (size_t)z] / b0; r[z] = minf(1, maxf(0, r[z] + (r[z] - q) * b0 * (1 / a - 1))); }
        }
        dab(u, (size_t)(y - u->box.y0) * (size_t)(u->box.x1 - u->box.x0) + (size_t)(x - u->box.x0), r, u->knockout ? k * a : k, (u->knockout ? 1 : a) * (float)l->alpha, l->blend);
    }
    gone(d, l);
}

static void d_mask(pk_device *p, pk_rect box, int lum, const float back[3]) {
    draw *d = (draw *)p;
    layer *l = push(d, clip_box(d));
    (void)box;
    if (!l) return;
    l->mask = 1; l->lum = lum;
    if (back) memcpy(l->back, back, sizeof l->back);
}
static void d_end_mask(pk_device *p, const uint8_t tr[256]) {
    draw *d = (draw *)p;
    if (!d->top->mask) return;
    layer *l = pop(d);
    size_t n = (size_t)(l->box.x1 - l->box.x0) * (size_t)(l->box.y1 - l->box.y0);
    uint8_t *v = pk_malloc(p->ctx, n ? n : 1);
    for (size_t i = 0; v && i < n; i++) {
        const float *s = l->px + 4 * i;
        float q = s[3];
        if (l->lum) { float c[3]; for (int z = 0; z < 3; z++) c[z] = s[z] + l->back[z] * (1 - s[3]); q = lumi(c); }
        int k = (int)(minf(1, maxf(0, q)) * 255 + 0.5f);
        v[i] = tr ? tr[k] : (uint8_t)k;
    }
    pk_irect b = l->box;
    gone(d, l);
    if (!v) b.x1 = b.x0;
    push_clip(d, b, v);
}

/* A cell drawn once, on a layer as large as it is here, and laid wherever it comes. */
static int d_tile(pk_device *p, pk_rect area, pk_rect cell, double xs, double ys, pk_matrix m) {
    draw *d = (draw *)p;
    pk_irect r = pk_iand(pk_iround(pk_rect_by(area, m)), clip_box(d));
    pk_rect dev = pk_rect_by(cell, m);
    if (r.x1 <= r.x0 || r.y1 <= r.y0 || xs == 0 || ys == 0) return 0;
    pk_irect b = pk_iround(dev);
    if ((double)b.x1 - b.x0 > 8192 || (double)b.y1 - b.y0 > 8192) b = pk_iand(b, (pk_irect){ r.x0 - 8192, r.y0 - 8192, r.x1 + 8192, r.y1 + 8192 });
    layer *l = push(d, b);
    if (!l) return 0;
    /* Its content is drawn whatever is clipped here: the clip is for where it is laid. */
    push_clip(d, b, NULL);
    clip *c = &d->c[d->n_c - 1];
    pk_free(p->ctx, c->v);
    *c = (clip){ b, NULL };
    l->n_clips = d->n_c;
    l->tile = 1; l->tm = m; l->area = area; l->xs = xs; l->ys = ys;
    return 1;
}
static void d_end_tile(pk_device *p) {
    draw *d = (draw *)p;
    if (!d->top->tile) return;
    layer *l = pop(d), *u = d->top;
    d_pop(p);                                                 /* the one it was drawn through */
    const clip *c = d->n_c ? &d->c[d->n_c - 1] : NULL;
    pk_irect r = clip_box(d);
    double dx = l->tm.a * l->xs, dy = l->tm.b * l->xs, ex = l->tm.c * l->ys, ey = l->tm.d * l->ys;
    pk_matrix st = { dx, dy, ex, ey, 0, 0 }, inv;
    int ok;
    inv = pk_invert(st, &ok);
    if (ok) {
        /* Which steps can reach the area: those that take the cell's box onto it. */
        pk_rect s = pk_rect_by((pk_rect){ r.x0 - l->box.x1, r.y0 - l->box.y1, r.x1 - l->box.x0, r.y1 - l->box.y0 }, inv);
        int i0 = pk_int(pk_floor(s.x0)), i1 = pk_int(-pk_floor(-s.x1)), j0 = pk_int(pk_floor(s.y0)), j1 = pk_int(-pk_floor(-s.y1));
        if ((double)(i1 - i0 + 1) * (j1 - j0 + 1) <= 4e6) for (int j = j0; j <= j1; j++) for (int i = i0; i <= i1 && pk_ok(p->ctx); i++) {
            int ox = pk_int(pk_floor(i * dx + j * ex + 0.5)), oy = pk_int(pk_floor(i * dy + j * ey + 0.5));
            pk_irect b = { l->box.x0 + ox, l->box.y0 + oy, l->box.x1 + ox, l->box.y1 + oy }, q = pk_iand(b, r);
            for (int y = q.y0; y < q.y1; y++) for (int x = q.x0; x < q.x1; x++) {
                const float *t = l->px + 4 * ((size_t)(y - b.y0) * (size_t)(b.x1 - b.x0) + (size_t)(x - b.x0));
                float k = 1, v[3];
                if (!(t[3] > 0)) continue;
                if (c && c->v) k = c->v[(size_t)(y - c->box.y0) * (size_t)(c->box.x1 - c->box.x0) + (size_t)(x - c->box.x0)] / 255.0f;
                for (int z = 0; z < 3; z++) v[z] = minf(1, t[z] / t[3]);
                dab(u, (size_t)(y - u->box.y0) * (size_t)(u->box.x1 - u->box.x0) + (size_t)(x - u->box.x0), v, k, t[3], PK_BM_NORMAL);
            }
        }
    }
    gone(d, l);
}

/* The page's layer back onto the pixmap. */
static void d_drop(pk_device *p) {
    draw *d = (draw *)p;
    while (d->top && d->top->under) gone(d, pop(d));
    if (d->top) {
        layer *l = pop(d);
        size_t n = (size_t)d->pix->w * (size_t)d->pix->h;
        for (size_t i = 0; i < n; i++) {
            const float *s = l->px + 4 * i;
            uint8_t *o = d->pix->samples + 4 * i;
            float a = minf(1, s[3]);
            for (int z = 0; z < 3; z++) o[z] = (uint8_t)(a > 0 ? minf(1, s[z] / a) * 255 + 0.5f : 0);
            o[3] = (uint8_t)(a * 255 + 0.5f);
        }
        gone(d, l);
    }
    pk_free(p->ctx, d->c);
    pk_free(p->ctx, d);
}

pk_device *pk_new_draw_device(pk_context *c, pk_pixmap *pix) {
    draw *d = pk_calloc(c, 1, sizeof *d);
    if (!d) return NULL;
    d->d = (pk_device){ c, d_fill, d_clip, d_pop, d_image, d_shade, d_group, d_end_group, d_mask, d_end_mask, d_tile, d_end_tile, d_drop };
    d->pix = pix;
    layer *l = push(d, (pk_irect){ 0, 0, pix->w, pix->h });
    if (!l) { pk_free(c, d); return NULL; }
    for (size_t i = 0; i < (size_t)pix->w * (size_t)pix->h; i++) { float a = pix->samples[4 * i + 3] / 255.0f; for (int z = 0; z < 3; z++) l->px[4 * i + (size_t)z] = pix->samples[4 * i + (size_t)z] / 255.0f * a; l->px[4 * i + 3] = a; }
    return &d->d;
}
void pk_drop_device(pk_device *d) { if (d) d->drop(d); }

pk_pixmap *pk_new_pixmap(pk_context *c, int w, int h, pk_err *err) {
    pk_err dummy;
    if (!err) err = &dummy;
    *err = PK_E_SIZE;
    if (w < 1 || h < 1 || (size_t)w > c->lim.max_pixels / (size_t)h) return NULL;
    pk_pixmap *p = pk_calloc(c, 1, sizeof *p);
    if (p && !(p->samples = pk_calloc(c, (size_t)w * (size_t)h, 4))) { pk_free(c, p); p = NULL; }
    if (!p) { *err = pk_take_error(c); return NULL; }
    p->w = w; p->h = h;
    *err = PK_OK;
    return p;
}
void pk_clear_pixmap(pk_pixmap *p, uint8_t r, uint8_t g, uint8_t b, uint8_t a) { for (size_t i = 0; i < (size_t)p->w * (size_t)p->h; i++) { uint8_t *o = p->samples + 4 * i; o[0] = r; o[1] = g; o[2] = b; o[3] = a; } }
void pk_drop_pixmap(pk_context *c, pk_pixmap *p) { if (p) { pk_free(c, p->samples); pk_free(c, p); } }
