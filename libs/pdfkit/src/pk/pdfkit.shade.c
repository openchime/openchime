/*
 * Shadings (ISO 32000-2 §8.7.4.5), all seven: by function, along a line, between two
 * circles, and the four kinds of mesh, whose patches are cut into small triangles.
 */
#include "pk/pdfkit.priv.h"

#define LUT 256

typedef struct { float x, y; float c[PK_MAXN]; } vert;
struct pk_shade {
    int type, n;                         /* n: the parts a vertex carries; 1 where a function turns them into colour */
    const pk_cs *cs;
    pk_func *f;
    float lut[LUT][3]; double t0, t1;
    float bg[3]; int has_bg, has_bbox;
    pk_rect bbox;
    double co[6], dom[4];
    int ext0, ext1;
    pk_matrix m;                         /* a function's own space to the shading's */
    vert *v; int nv;                     /* triangles, three at a time */
};

int pk_shade_bbox(const pk_shade *s, pk_rect *r) { *r = s->bbox; return s->has_bbox; }

static void color_of(const pk_shade *s, const double *c, float rgb[3]) {
    if (s->f) {
        double t = s->t1 > s->t0 ? (c[0] - s->t0) / (s->t1 - s->t0) : 0;
        int i = (int)(pk_unit(t) * (LUT - 1) + 0.5);
        memcpy(rgb, s->lut[i], 3 * sizeof *rgb);
    } else pk_to_rgb(s->cs, c, rgb);
}

/* --- meshes ----------------------------------------------------------------------------------------- */

typedef struct { const uint8_t *p; size_t n, bit; } bits;
static double take(bits *b, int k) {
    uint64_t v = 0;
    for (int i = 0; i < k; ) { int s = 8 - (int)(b->bit & 7), t = s > k - i ? k - i : s; v = v << t | (b->bit / 8 < b->n ? b->p[b->bit / 8] >> (s - t) & ((1u << t) - 1) : 0); b->bit += (size_t)t; i += t; }
    return (double)v / (double)((k >= 64 ? 0 : 1ull << k) - 1);
}

typedef struct { pk_context *c; vert *v; int n, cap; } tris;
static void tri(tris *t, const vert *a, const vert *b, const vert *c) {
    if (t->n + 3 > t->cap) { int cap = t->cap ? t->cap * 2 : 384; vert *g = cap > 6000000 ? NULL : pk_realloc(t->c, t->v, (size_t)cap * sizeof *g); if (!g) { pk_fail(t->c, PK_E_MEMORY); return; } t->v = g; t->cap = cap; }
    t->v[t->n++] = *a; t->v[t->n++] = *b; t->v[t->n++] = *c;
}

typedef struct { double x, y; } pt;
static pt bez(const pt *p, double t) { double s = 1 - t, a = s * s * s, b = 3 * s * s * t, c = 3 * s * t * t, d = t * t * t; return (pt){ a * p[0].x + b * p[1].x + c * p[2].x + d * p[3].x, a * p[0].y + b * p[1].y + c * p[2].y + d * p[3].y }; }

/* A patch by its sixteen points, rows by u: its surface as a grid. */
static void patch(tris *t, pt q[4][4], float col[4][PK_MAXN], int n) {
    enum { G = 12 };
    vert g[G + 1][G + 1];
    for (int i = 0; i <= G; i++) {
        pt r[4];
        double u = (double)i / G;
        for (int k = 0; k < 4; k++) r[k] = bez(q[k], u);
        for (int j = 0; j <= G; j++) {
            double v = (double)j / G;
            pt s = bez(r, v);
            g[i][j].x = (float)s.x; g[i][j].y = (float)s.y;
            for (int c = 0; c < n; c++) g[i][j].c[c] = (float)((1 - v) * ((1 - u) * col[0][c] + u * col[1][c]) + v * ((1 - u) * col[3][c] + u * col[2][c]));
        }
    }
    for (int i = 0; i < G; i++) for (int j = 0; j < G; j++) { tri(t, &g[i][j], &g[i + 1][j], &g[i][j + 1]); tri(t, &g[i + 1][j], &g[i + 1][j + 1], &g[i][j + 1]); }
}

static int mesh(pk_document *d, pk_obj *o, pk_shade *s) {
    double dec[4 + 2 * PK_MAXN];
    int bc = pk_toint(pk_get(d, o, "BitsPerCoordinate"), 0), bp = pk_toint(pk_get(d, o, "BitsPerComponent"), 0), bf = pk_toint(pk_get(d, o, "BitsPerFlag"), 8), row = pk_toint(pk_get(d, o, "VerticesPerRow"), 0), n = s->n;
    size_t len = 0;
    if (bc < 1 || bc > 32 || bp < 1 || bp > 16 || bf < 1 || bf > 8 || pk_numbers(d, pk_get(d, o, "Decode"), dec, 4 + 2 * n) < 4 + 2 * n) return -1;
    uint8_t *data = pk_load_stream(d, o, 0, &len, NULL);
    if (!data) return -1;
    bits b = { data, len, 0 };
    tris t = { .c = d->ctx };
    #define POINT(X, Y) do { X = dec[0] + take(&b, bc) * (dec[1] - dec[0]); Y = dec[2] + take(&b, bc) * (dec[3] - dec[2]); } while (0)
    #define COLOR(C) do { for (int k_ = 0; k_ < n; k_++) (C)[k_] = (float)(dec[4 + 2 * k_] + take(&b, bp) * (dec[5 + 2 * k_] - dec[4 + 2 * k_])); } while (0)
    if (s->type == 4) {
        vert v[3], w;
        int have = 0;
        while (b.bit / 8 < len && pk_ok(d->ctx)) {
            double x, y;
            int f = (int)(take(&b, bf) * ((1 << bf) - 1) + 0.5) & 3;
            POINT(x, y);
            w.x = (float)x; w.y = (float)y;
            COLOR(w.c);
            b.bit = (b.bit + 7) & ~(size_t)7;
            if (have < 3 || !f) { if (have == 3) have = 0; v[have++] = w; if (have == 3) tri(&t, &v[0], &v[1], &v[2]); continue; }
            if (f == 1) v[0] = v[1];
            v[1] = v[2];
            v[2] = w;
            tri(&t, &v[0], &v[1], &v[2]);
        }
    } else if (s->type == 5 && row >= 2 && row <= 65536) {
        vert *a = pk_malloc(d->ctx, (size_t)row * sizeof *a), *c = pk_malloc(d->ctx, (size_t)row * sizeof *c);
        for (int r = 0; a && c && b.bit / 8 < len && pk_ok(d->ctx); r++) {
            int i = 0;
            for (; i < row && b.bit / 8 < len; i++) { double x, y; POINT(x, y); c[i].x = (float)x; c[i].y = (float)y; COLOR(c[i].c); }
            if (i < row) break;
            if (r) for (i = 0; i + 1 < row; i++) { tri(&t, &a[i], &a[i + 1], &c[i]); tri(&t, &a[i + 1], &c[i + 1], &c[i]); }
            vert *z = a; a = c; c = z;
        }
        pk_free(d->ctx, a);
        pk_free(d->ctx, c);
    } else if (s->type == 6 || s->type == 7) {
        pt e[16] = { 0 };
        float col[4][PK_MAXN] = { 0 };
        int first = 1;
        while (b.bit / 8 < len && pk_ok(d->ctx)) {
            int f = (int)(take(&b, bf) * ((1 << bf) - 1) + 0.5) & 3, k = 0, cn = 0;
            if (first) f = 0;
            if (f) {                                          /* an edge of the one before, with its colours */
                pt p[4];
                float q[2][PK_MAXN];
                for (int i = 0; i < 4; i++) p[i] = e[(3 * f + i) % 12];
                memcpy(q[0], col[f], sizeof q[0]);
                memcpy(q[1], col[(f + 1) % 4], sizeof q[1]);
                memcpy(e, p, sizeof p);
                memcpy(col, q, sizeof q);
                k = 4; cn = 2;
            }
            for (int np = s->type == 7 ? 16 : 12; k < np; k++) POINT(e[k].x, e[k].y);
            for (; cn < 4; cn++) COLOR(col[cn]);
            b.bit = (b.bit + 7) & ~(size_t)7;
            first = 0;
            /* Round the edge as they come, then the four inside. */
            pt q[4][4] = { { e[0], e[1], e[2], e[3] }, { e[11], e[12], e[13], e[4] }, { e[10], e[15], e[14], e[5] }, { e[9], e[8], e[7], e[6] } };
            if (s->type == 6) {
                #define MIX(a) { \
                    q[1][1].a = (-4 * q[0][0].a + 6 * (q[0][1].a + q[1][0].a) - 2 * (q[0][3].a + q[3][0].a) + 3 * (q[3][1].a + q[1][3].a) - q[3][3].a) / 9; \
                    q[1][2].a = (-4 * q[0][3].a + 6 * (q[0][2].a + q[1][3].a) - 2 * (q[0][0].a + q[3][3].a) + 3 * (q[3][2].a + q[1][0].a) - q[3][0].a) / 9; \
                    q[2][1].a = (-4 * q[3][0].a + 6 * (q[3][1].a + q[2][0].a) - 2 * (q[3][3].a + q[0][0].a) + 3 * (q[0][1].a + q[2][3].a) - q[0][3].a) / 9; \
                    q[2][2].a = (-4 * q[3][3].a + 6 * (q[3][2].a + q[2][3].a) - 2 * (q[3][0].a + q[0][3].a) + 3 * (q[0][2].a + q[2][0].a) - q[0][0].a) / 9; }
                MIX(x) MIX(y)
                #undef MIX
            }
            patch(&t, q, col, n);
        }
    }
    #undef POINT
    #undef COLOR
    pk_free(d->ctx, data);
    if (t.n && (s->v = pk_aalloc(&d->a, (size_t)t.n * sizeof *s->v))) { memcpy(s->v, t.v, (size_t)t.n * sizeof *s->v); s->nv = t.n; }
    pk_free(d->ctx, t.v);
    return 0;
}

/* --- reading one ---------------------------------------------------------------------------------------- */

pk_shade *pk_load_shade(pk_document *d, pk_obj *o, pk_obj *res) {
    o = pk_resolve(d, o);
    if (!pk_isdict(o)) return NULL;
    pk_shade *s = pk_cache_get(d, o, 's');
    if (s) return s->type ? s : NULL;
    if (!(s = pk_aalloc(&d->a, sizeof *s))) return NULL;
    pk_cache_put(d, o, 's', s);
    int type = pk_toint(pk_get(d, o, "ShadingType"), 0);
    pk_obj *f = pk_get(d, o, "Function"), *e = pk_get(d, o, "Extend");
    double v[PK_MAXN];
    s->cs = pk_load_cs(d, pk_get2(d, o, "ColorSpace", "CS"), res);
    if (!s->cs || s->cs->kind == PK_CS_PATTERN || type < 1 || type > 7) return NULL;
    s->n = s->cs->n;
    if (f->type != PK_NULL) { if (!(s->f = pk_load_func(d, f))) return NULL; s->n = 1; }
    if (pk_numbers(d, pk_get(d, o, "Background"), v, s->cs->n) == s->cs->n && s->cs->n) { pk_to_rgb(s->cs, v, s->bg); s->has_bg = 1; }
    s->has_bbox = pk_rect_of(d, pk_get(d, o, "BBox"), &s->bbox);
    s->ext0 = pk_at(d, e, 0)->type == PK_BOOL && pk_at(d, e, 0)->u.i;
    s->ext1 = pk_at(d, e, 1)->type == PK_BOOL && pk_at(d, e, 1)->u.i;
    s->dom[1] = s->dom[3] = 1;
    s->m = pk_identity;
    if (type == 1) {
        double t[4];
        if (!s->f) return NULL;
        if (pk_numbers(d, pk_get(d, o, "Domain"), t, 4) == 4) memcpy(s->dom, t, sizeof t);
        pk_matrix_of(d, pk_get(d, o, "Matrix"), &s->m);
    } else if (type <= 3) {
        if (!s->f || pk_numbers(d, pk_get(d, o, "Coords"), s->co, type == 2 ? 4 : 6) < (type == 2 ? 4 : 6)) return NULL;
        pk_numbers(d, pk_get(d, o, "Domain"), s->dom, 2);
        s->t0 = s->dom[0]; s->t1 = s->dom[1];
    } else {
        double t[6];
        if (s->f && pk_numbers(d, pk_get(d, o, "Decode"), t, 6) == 6) { s->t0 = t[4]; s->t1 = t[5]; }
    }
    if (s->f && type > 1) for (int i = 0; i < LUT; i++) {
        double t = s->t0 + (s->t1 - s->t0) * i / (LUT - 1), c[PK_MAXN];
        pk_eval(s->f, &t, 1, c, s->cs->n);
        pk_to_rgb(s->cs, c, s->lut[i]);
    }
    s->type = type;
    if (type >= 4 && mesh(d, o, s) != 0) { s->type = 0; return NULL; }
    return s;
}

/* --- painting one ------------------------------------------------------------------------------------------- */

static void set(uint8_t *p, const float c[3]) { for (int i = 0; i < 3; i++) p[i] = (uint8_t)(c[i] * 255 + 0.5f); p[3] = 255; }

static void triangle(const pk_shade *s, pk_matrix m, pk_irect b, const vert *v, uint8_t *px) {
    double x[3], y[3];
    int w = b.x1 - b.x0;
    for (int i = 0; i < 3; i++) pk_apply(m, v[i].x, v[i].y, &x[i], &y[i]);
    double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (area == 0 || area != area) return;
    double top = y[0], bot = y[0], l = x[0], r = x[0];
    for (int i = 1; i < 3; i++) { if (y[i] < top) top = y[i]; if (y[i] > bot) bot = y[i]; if (x[i] < l) l = x[i]; if (x[i] > r) r = x[i]; }
    pk_irect q = pk_iand(pk_iround((pk_rect){ l, top, r, bot }), b);
    for (int j = q.y0; j < q.y1; j++) for (int i = q.x0; i < q.x1; i++) {
        double cx = i + 0.5, cy = j + 0.5;
        double w0 = ((x[1] - cx) * (y[2] - cy) - (x[2] - cx) * (y[1] - cy)) / area, w1 = ((x[2] - cx) * (y[0] - cy) - (x[0] - cx) * (y[2] - cy)) / area, w2 = 1 - w0 - w1;
        if (w0 < -1e-6 || w1 < -1e-6 || w2 < -1e-6) continue;
        double c[PK_MAXN];
        float rgb[3];
        for (int k = 0; k < s->n; k++) c[k] = w0 * (double)v[0].c[k] + w1 * (double)v[1].c[k] + w2 * (double)v[2].c[k];
        color_of(s, c, rgb);
        set(px + ((size_t)(j - b.y0) * (size_t)w + (size_t)(i - b.x0)) * 4, rgb);
    }
}

int pk_paint_shade(pk_context *c, const pk_shade *s, pk_matrix m, pk_irect b, uint8_t *px, int background) {
    int w = b.x1 - b.x0, h = b.y1 - b.y0, ok;
    size_t n = (size_t)w * (size_t)h;
    memset(px, 0, n * 4);
    if (background && s->has_bg) for (size_t i = 0; i < n; i++) set(px + 4 * i, s->bg);
    if (s->type >= 4) { for (int i = 0; i + 2 < s->nv; i += 3) { triangle(s, m, b, &s->v[i], px); if ((i & 255) == 0 && !pk_ok(c)) return -1; } return 0; }
    pk_matrix inv = pk_invert(s->type == 1 ? pk_concat(s->m, m) : m, &ok);
    if (!ok) return 0;
    double x0 = s->co[0], y0 = s->co[1], x1 = s->type == 2 ? s->co[2] : s->co[3], y1 = s->type == 2 ? s->co[3] : s->co[4], r0 = s->co[2], r1 = s->co[5], dx = x1 - x0, dy = y1 - y0, len = dx * dx + dy * dy, dr = r1 - r0, qa = len - dr * dr;
    for (int j = 0; j < h; j++) {
        if (!pk_ok(c)) return -1;
        for (int i = 0; i < w; i++) {
            double x, y, t = 0, v[PK_MAXN];
            uint8_t *o = px + ((size_t)j * (size_t)w + (size_t)i) * 4;
            float rgb[3];
            pk_apply(inv, b.x0 + i + 0.5, b.y0 + j + 0.5, &x, &y);
            if (s->type == 1) {
                double in[2] = { x, y };
                if (x < s->dom[0] || x > s->dom[1] || y < s->dom[2] || y > s->dom[3]) continue;
                pk_eval(s->f, in, 2, v, s->cs->n);
                pk_to_rgb(s->cs, v, rgb);
                set(o, rgb);
                continue;
            }
            if (s->type == 2) {
                if (len == 0) continue;
                t = ((x - x0) * dx + (y - y0) * dy) / len;
                if ((t < 0 && !s->ext0) || (t > 1 && !s->ext1)) continue;
            } else {
                /* The largest circle through here of those the shading slides through. */
                double px_ = x - x0, py = y - y0, bb = px_ * dx + py * dy + r0 * dr, cc = px_ * px_ + py * py - r0 * r0, root[2];
                int k = 0, found = 0;
                if (qa > -1e-12 && qa < 1e-12) { if (bb != 0) root[k++] = cc / (2 * bb); }
                else { double disc = bb * bb - qa * cc; if (disc >= 0) { double q = pk_sqrt(disc); root[0] = (bb + q) / qa; root[1] = (bb - q) / qa; if (root[0] < root[1]) { double z = root[0]; root[0] = root[1]; root[1] = z; } k = 2; } }
                for (int z = 0; z < k && !found; z++) if (r0 + root[z] * dr >= 0 && (root[z] >= 0 || s->ext0) && (root[z] <= 1 || s->ext1)) { t = root[z]; found = 1; }
                if (!found) continue;
            }
            t = s->t0 + pk_unit(t) * (s->t1 - s->t0);
            color_of(s, &t, rgb);
            set(o, rgb);
        }
    }
    return 0;
}
