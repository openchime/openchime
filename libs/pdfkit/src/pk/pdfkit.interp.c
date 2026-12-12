/*
 * A page's content (ISO 32000-2 §8, §9, §11, Annex A): its operators read in turn and
 * what they draw handed to a device; and the pictures, patterns, groups and annotations
 * they name.
 */
#include "pk/pdfkit.priv.h"

typedef struct {
    const pk_cs *cs;
    double c[PK_MAXN];
    float rgb[3];
    pk_obj *pattern;
} ink;
typedef struct gs {
    struct gs *under;
    pk_matrix ctm;
    ink fill, stroke;
    pk_stroke pen;
    double ca, CA;
    pk_blend blend;
    int clips;                           /* on the device, put there by this state */
    int masked;                          /* the last of them is a soft mask */
    /* text */
    pk_font *font;
    double size, tc, tw, tz, tl, rise;
    int render;
} gs;
typedef struct { pk_page *page; pk_document *d; pk_context *c; pk_device *dev; gs *g; int depth; pk_matrix base; int hidden; int uncolored; } run;

static void content(run *r, const uint8_t *p, size_t n, pk_obj *res);
static void skipped(run *r) { r->page->skipped++; }

/* --- graphics state ---------------------------------------------------------------------------------- */

static void save(run *r) {
    gs *g = pk_malloc(r->c, sizeof *g);
    if (!g) return;
    *g = *r->g;
    g->under = r->g;
    g->clips = 0;
    g->masked = 0;
    r->g = g;
}
static void restore(run *r) {
    gs *g = r->g;
    if (!g->under) return;
    while (g->clips-- > 0) r->dev->pop_clip(r->dev);
    r->g = g->under;
    pk_free(r->c, g);
}
static pk_paint paint_of(const run *r, int stroke) {
    const ink *k = stroke ? &r->g->stroke : &r->g->fill;
    return (pk_paint){ { k->rgb[0], k->rgb[1], k->rgb[2] }, stroke ? r->g->CA : r->g->ca, r->g->blend };
}
static void set_ink(ink *k, const pk_cs *cs, const double *c) {
    k->cs = cs;
    k->pattern = NULL;
    if (c) memcpy(k->c, c, sizeof k->c); else pk_cs_initial(cs, k->c);
    if (cs->kind != PK_CS_PATTERN) pk_to_rgb(cs, k->c, k->rgb);
}

/* --- painting a shape with whatever ink there is -------------------------------------------------------- */

static void form(run *r, pk_obj *o, pk_obj *res);

static void pattern(run *r, const pk_path *p, int eo, const pk_stroke *pen, pk_matrix m) {
    pk_document *d = r->d;
    const int stroke = pen != NULL;
    ink *k = stroke ? &r->g->stroke : &r->g->fill;
    pk_obj *o = k->pattern;
    pk_matrix pm = pk_identity;
    pk_paint q = paint_of(r, stroke);
    pk_matrix_of(d, pk_get(d, o, "Matrix"), &pm);
    pm = pk_concat(pm, r->base);
    pk_rect over = pk_bound_path(p, pk_identity);
    if (pen) { double w = pen->width * (pen->join == 0 && pen->miter > 1.5 ? pen->miter : 1.5) / 2; over.x0 -= w; over.y0 -= w; over.x1 += w; over.y1 += w; }
    over = pk_rect_by(over, m);
    if (pen) { over.x0 -= 1; over.y0 -= 1; over.x1 += 1; over.y1 += 1; }              /* a hairline is a pixel wide whatever it says */
    if (r->depth > 12) { skipped(r); return; }
    r->dev->clip_path(r->dev, p, eo, pen, m);
    if (pk_toint(pk_get(d, o, "PatternType"), 0) == 2) {
        pk_shade *s = pk_load_shade(d, pk_get(d, o, "Shading"), NULL);
        if (s) r->dev->fill_shade(r->dev, s, pm, &q, 1); else skipped(r);
    } else {
        pk_rect cell;
        double xs = pk_num(pk_get(d, o, "XStep")), ys = pk_num(pk_get(d, o, "YStep"));
        if (o->type == PK_STREAM && pk_rect_of(d, pk_get(d, o, "BBox"), &cell) && !pk_rect_empty(cell)) {
            size_t n = 0;
            int ok;
            uint8_t *b = pk_load_stream(d, o, 0, &n, NULL);
            pk_rect area = pk_rect_by(over, pk_invert(pm, &ok));
            int group = q.alpha < 1 || q.blend != PK_BM_NORMAL;
            if (!xs) xs = cell.x1 - cell.x0;
            if (!ys) ys = cell.y1 - cell.y0;
            if (b && ok) {
                gs *was = r->g, *g;
                int unc = r->uncolored;
                pk_matrix base = r->base;
                if (group) r->dev->begin_group(r->dev, over, 1, 0, q.alpha, q.blend);
                save(r);
                g = r->g;
                if (g != was && r->dev->begin_tile(r->dev, area, cell, xs, ys, pm)) {
                    ink one = *k;
                    g->ctm = pm;
                    g->ca = g->CA = 1;
                    g->blend = PK_BM_NORMAL;
                    g->pen = (pk_stroke){ .width = 1, .miter = 10 };
                    if (pk_toint(pk_get(d, o, "PaintType"), 1) == 2) {
                        one.pattern = NULL;
                        if (k->cs->base) { one.cs = k->cs->base; pk_to_rgb(k->cs->base, k->c, one.rgb); } else { one.cs = &pk_gray; memset(one.rgb, 0, sizeof one.rgb); }
                        g->fill = g->stroke = one;
                        r->uncolored = 1;
                    } else { set_ink(&g->fill, &pk_gray, NULL); set_ink(&g->stroke, &pk_gray, NULL); r->uncolored = 0; }
                    pk_path bp = { .ctx = r->c };
                    pk_rectto(&bp, cell.x0, cell.y0, cell.x1 - cell.x0, cell.y1 - cell.y0);
                    r->dev->clip_path(r->dev, &bp, 0, NULL, pm);
                    g->clips++;
                    pk_path_drop(&bp);
                    r->base = pm;
                    r->depth++;
                    content(r, b, n, pk_get(d, o, "Resources"));
                    r->depth--;
                    r->base = base;
                    while (r->g != was) restore(r);
                    r->dev->end_tile(r->dev);
                }
                while (r->g != was) restore(r);
                r->uncolored = unc;
                if (group) r->dev->end_group(r->dev);
            }
            pk_free(r->c, b);
        } else skipped(r);
    }
    r->dev->pop_clip(r->dev);
}

static int no_ink(const ink *k) { return k->cs->none; }            /* the colorant "None" marks nothing (§8.6.6.4) */

static void fill(run *r, const pk_path *p, int eo, pk_matrix m) {
    if (r->hidden || !p->n_cmd || no_ink(&r->g->fill)) return;
    if (r->g->fill.pattern) { pattern(r, p, eo, NULL, m); return; }
    pk_paint q = paint_of(r, 0);
    r->dev->fill_path(r->dev, p, eo, NULL, m, &q);
}
static void stroke(run *r, const pk_path *p, pk_matrix m, const pk_stroke *pen) {
    if (r->hidden || !p->n_cmd || no_ink(&r->g->stroke)) return;
    if (r->g->stroke.pattern) { pattern(r, p, 0, pen, m); return; }
    pk_paint q = paint_of(r, 1);
    r->dev->fill_path(r->dev, p, 0, pen, m, &q);
}

/* --- pictures ---------------------------------------------------------------------------------------------- */

static int sample(const uint8_t *b, size_t n, size_t row, int x, int bpc) {
    if (bpc == 8) { size_t i = row + (size_t)x; return i < n ? b[i] : 0; }
    if (bpc == 16) { size_t i = row + 2 * (size_t)x; return i < n ? b[i] : 0; }               /* its upper byte is what shows */
    size_t bit = (size_t)x * (size_t)bpc, i = row + bit / 8;
    return i < n ? b[i] >> (8 - bpc - (int)(bit & 7)) & ((1 << bpc) - 1) : 0;
}

static uint8_t *gray_mask(run *r, pk_obj *m, int *w, int *h, int stencil) {
    /* A mask as a byte a pixel: how much shows. */
    pk_document *d = r->d;
    pk_imginfo info = { .w = *w = pk_toint(pk_get2(d, m, "Width", "W"), 0), .h = *h = pk_toint(pk_get2(d, m, "Height", "H"), 0) };
    int bpc = stencil ? 1 : pk_toint(pk_get2(d, m, "BitsPerComponent", "BPC"), 8);
    double dec[2] = { 0, 1 };
    size_t n = 0;
    uint8_t *b = pk_load_stream(d, m, 0, &n, &info), *o;
    if (info.n) { *w = info.w; *h = info.h; bpc = 8; }
    pk_numbers(d, pk_get2(d, m, "Decode", "D"), dec, 2);
    pk_free(r->c, info.alpha);
    if (!b || *w < 1 || *h < 1 || (size_t)*w > r->c->lim.max_pixels / (size_t)*h || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) || !(o = pk_malloc(r->c, (size_t)*w * (size_t)*h))) { pk_free(r->c, b); return NULL; }
    int step = info.n > 1 ? info.n : 1, max = bpc >= 8 ? 255 : (1 << bpc) - 1;
    size_t st = ((size_t)*w * (size_t)step * (size_t)bpc + 7) / 8;
    uint8_t lut[256];
    for (int i = 0; i <= max; i++) { double v = dec[0] + (dec[1] - dec[0]) * i / max; lut[i] = (uint8_t)(pk_unit(stencil ? 1 - v : v) * 255 + 0.5); }
    for (int y = 0; y < *h && pk_ok(r->c); y++) for (int x = 0; x < *w; x++) o[(size_t)y * (size_t)*w + (size_t)x] = lut[sample(b, n, (size_t)y * st, x * step, bpc)];
    pk_free(r->c, b);
    return o;
}

static pk_image *image(run *r, pk_obj *o, const uint8_t *in, size_t in_n, pk_obj *res) {
    pk_document *d = r->d;
    pk_context *c = r->c;
    pk_imginfo info = { .w = pk_toint(pk_get2(d, o, "Width", "W"), 0), .h = pk_toint(pk_get2(d, o, "Height", "H"), 0) };
    int w = info.w, h = info.h, bpc = pk_toint(pk_get2(d, o, "BitsPerComponent", "BPC"), 8);
    pk_obj *im = pk_get2(d, o, "ImageMask", "IM"), *ip = pk_get2(d, o, "Interpolate", "I"), *sm = pk_get(d, o, "SMask"), *mk = pk_get(d, o, "Mask"), *cso = pk_get2(d, o, "ColorSpace", "CS"), *dc = pk_get2(d, o, "Decode", "D");
    pk_image *g = pk_calloc(c, 1, sizeof *g);
    if (!g) return NULL;
    g->interpolate = ip->type == PK_BOOL && ip->u.i;
    if (im->type == PK_BOOL && im->u.i) {
        g->n = 1;
        if (in) {                                             /* an inline one's bytes are in hand */
            pk_obj s = { .type = PK_STREAM };
            s.u.dict = o->u.dict;
            s.u.dict.data = in; s.u.dict.len = in_n; s.u.dict.num = 0;
            g->px = gray_mask(r, &s, &g->w, &g->h, 1);
        } else g->px = gray_mask(r, o, &g->w, &g->h, 1);
        if (!g->px) { pk_free(c, g); return NULL; }
        return g;
    }
    size_t n = 0;
    uint8_t *b = in ? pk_run_filters(d, o, in, in_n, 0, &n, &info) : pk_load_stream(d, o, 0, &n, &info);
    const pk_cs *cs = cso->type != PK_NULL ? pk_load_cs(d, cso, res) : NULL;
    if (info.n) { w = info.w; h = info.h; bpc = info.bpc; if (!cs || (cs->n != info.n && !(info.jpx && cs->kind == PK_CS_INDEXED && info.n == 1))) cs = info.n == 1 ? &pk_gray : info.n == 3 ? &pk_rgb : &pk_cmyk; }
    if (!cs) cs = &pk_gray;
    if (!b || w < 1 || h < 1 || cs->kind == PK_CS_PATTERN || !cs->n || (size_t)w > c->lim.max_pixels / (size_t)h || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) || !(g->px = pk_malloc(c, (size_t)w * (size_t)h * 3))) {
        pk_free(c, b); pk_free(c, info.alpha); pk_free(c, g);
        return NULL;
    }
    g->w = w; g->h = h; g->n = 3;
    double dec[2 * PK_MAXN], key[2 * PK_MAXN];
    int cn = cs->n, max = bpc >= 8 ? 255 : (1 << bpc) - 1, own = pk_numbers(d, dc, dec, 2 * cn) == 2 * cn, keys = mk->type == PK_ARRAY ? pk_numbers(d, mk, key, 2 * cn) : 0;
    if (!own) pk_cs_decode(cs, bpc, dec);
    size_t st = ((size_t)w * (size_t)cn * (size_t)bpc + 7) / 8;
    if (keys == 2 * cn && (g->alpha = pk_malloc(c, (size_t)w * (size_t)h))) { g->aw = w; g->ah = h; }
    /* One part: every value it can have worked out once. More: the last one kept, for
     * pictures repeat themselves. */
    uint8_t lut[256][3];
    if (cn == 1) for (int i = 0; i <= max; i++) { double v[PK_MAXN] = { dec[0] + (dec[1] - dec[0]) * i / max }; float rgb[3]; pk_to_rgb(cs, v, rgb); for (int k = 0; k < 3; k++) lut[i][k] = (uint8_t)(rgb[k] * 255 + 0.5f); }
    int plain = cs->kind == PK_CS_RGB && bpc == 8 && !own, last[PK_MAXN], first = 1;
    uint8_t lc[3] = { 0, 0, 0 };
    for (int y = 0; y < h && pk_ok(c); y++) {
        uint8_t *q = g->px + (size_t)y * (size_t)w * 3;
        size_t row = (size_t)y * st;
        if (plain && !g->alpha && row + (size_t)w * 3 <= n) { memcpy(q, b + row, (size_t)w * 3); continue; }
        for (int x = 0; x < w; x++, q += 3) {
            int v[PK_MAXN], same = !first;
            for (int k = 0; k < cn; k++) { v[k] = sample(b, n, row, x * cn + k, bpc); if (same && v[k] != last[k]) same = 0; }
            if (cn == 1) memcpy(q, lut[v[0]], 3);
            else if (plain) { q[0] = (uint8_t)v[0]; q[1] = (uint8_t)v[1]; q[2] = (uint8_t)v[2]; }
            else {
                if (!same) {
                    double t[PK_MAXN];
                    float rgb[3];
                    for (int k = 0; k < cn; k++) t[k] = dec[2 * k] + (dec[2 * k + 1] - dec[2 * k]) * v[k] / max;
                    pk_to_rgb(cs, t, rgb);
                    for (int k = 0; k < 3; k++) lc[k] = (uint8_t)(rgb[k] * 255 + 0.5f);
                    memcpy(last, v, (size_t)cn * sizeof *v);
                    first = 0;
                }
                memcpy(q, lc, 3);
            }
            if (g->alpha) { int in_ = 1; for (int k = 0; k < cn; k++) if (v[k] < key[2 * k] || v[k] > key[2 * k + 1]) in_ = 0; g->alpha[(size_t)y * (size_t)w + (size_t)x] = in_ ? 0 : 255; }
        }
    }
    pk_free(c, b);
    if (!g->alpha) {
        if (sm->type == PK_STREAM) {
            g->alpha = gray_mask(r, sm, &g->aw, &g->ah, 0);
            /* The picture was matted: what was mixed in is taken out again (§11.6.5.2). */
            double mt[PK_MAXN];
            if (g->alpha && g->aw == w && g->ah == h && pk_numbers(d, pk_get(d, sm, "Matte"), mt, cn) == cn) {
                float m[3];
                pk_to_rgb(cs, mt, m);
                for (size_t i = 0; i < (size_t)w * (size_t)h; i++) if (g->alpha[i]) for (int k = 0; k < 3; k++) { double f = m[k] * 255.0, v = f + (g->px[3 * i + (size_t)k] - f) * 255 / g->alpha[i]; g->px[3 * i + (size_t)k] = (uint8_t)(pk_clamp(v, 0, 255) + 0.5); }
            }
        } else if (mk->type == PK_STREAM) g->alpha = gray_mask(r, mk, &g->aw, &g->ah, 1);
        else if (info.alpha && pk_toint(pk_get(d, o, "SMaskInData"), 0)) { g->alpha = info.alpha; g->aw = w; g->ah = h; info.alpha = NULL; }
    }
    pk_free(c, info.alpha);
    return g;
}

static void draw_image(run *r, pk_obj *o, const uint8_t *in, size_t n, pk_obj *res) {
    if (r->hidden) return;
    pk_image *g = image(r, o, in, n, res);
    if (!g) { skipped(r); return; }
    if (g->n == 1 && no_ink(&r->g->fill)) { pk_drop_image(r->c, g); return; }
    if (g->n == 1 && r->g->fill.pattern) {                    /* a stencil cut out of a pattern */
        static const float none[3] = { 0, 0, 0 };
        pk_rect box = pk_rect_by((pk_rect){ 0, 0, 1, 1 }, r->g->ctm);
        pk_path p = { .ctx = r->c };
        pk_paint q = { { 0, 0, 0 }, 1, PK_BM_NORMAL };
        r->dev->begin_mask(r->dev, box, 0, none);
        r->dev->fill_image(r->dev, g, r->g->ctm, &q);
        r->dev->end_mask(r->dev, NULL);
        pk_rectto(&p, 0, 0, 1, 1);
        fill(r, &p, 0, r->g->ctm);
        pk_path_drop(&p);
        r->dev->pop_clip(r->dev);
    } else { pk_paint q = paint_of(r, 0); r->dev->fill_image(r->dev, g, r->g->ctm, &q); }
    pk_drop_image(r->c, g);
}

/* --- forms, groups and soft masks ------------------------------------------------------------------------------ */

static void form(run *r, pk_obj *o, pk_obj *res) {
    pk_document *d = r->d;
    pk_matrix m = pk_identity, base = r->base;
    pk_rect box;
    size_t n = 0;
    if (o->type != PK_STREAM) return;
    if (r->depth > 24) { pk_fail(r->c, PK_E_DEPTH); return; }
    uint8_t *b = pk_load_stream(d, o, 0, &n, NULL);
    pk_obj *grp = pk_get(d, o, "Group"), *own = pk_get(d, o, "Resources");
    if (!b) return;
    pk_matrix_of(d, pk_get(d, o, "Matrix"), &m);
    gs *was = r->g;
    save(r);
    gs *g = r->g;
    if (g == was) { pk_free(r->c, b); return; }
    g->ctm = pk_concat(m, g->ctm);
    int boxed = pk_rect_of(d, pk_get(d, o, "BBox"), &box), group = 0;
    if (boxed) {
        pk_path p = { .ctx = r->c };
        pk_rectto(&p, box.x0, box.y0, box.x1 - box.x0, box.y1 - box.y0);
        r->dev->clip_path(r->dev, &p, 0, NULL, g->ctm);
        g->clips++;
        pk_path_drop(&p);
    }
    if (pk_name_is(pk_get(d, grp, "S"), "Transparency") && !r->hidden) {
        pk_obj *i = pk_get(d, grp, "I"), *k = pk_get(d, grp, "K");
        int iso = i->type == PK_BOOL && i->u.i, ko = k->type == PK_BOOL && k->u.i;
        /* One that changes nothing is drawn straight through. */
        if (iso || ko || g->ca < 1 || g->blend != PK_BM_NORMAL) {
            r->dev->begin_group(r->dev, pk_rect_by(boxed ? box : (pk_rect){ -1e6, -1e6, 1e6, 1e6 }, boxed ? g->ctm : pk_identity), iso, ko, g->ca, g->blend);
            group = 1;
        }
        g->ca = g->CA = 1;
        g->blend = PK_BM_NORMAL;
    }
    r->base = g->ctm;                                         /* a pattern's matrix is from here (§8.7.3.1) */
    r->depth++;
    content(r, b, n, pk_isdict(own) ? own : res);
    r->depth--;
    r->base = base;
    while (r->g != g && r->g != was) restore(r);
    if (group) r->dev->end_group(r->dev);
    while (r->g != was) restore(r);
    pk_free(r->c, b);
}

static void soft_mask(run *r, pk_obj *sm, pk_obj *res) {
    pk_document *d = r->d;
    gs *g = r->g;
    if (g->masked) { r->dev->pop_clip(r->dev); g->clips--; g->masked = 0; }
    if (!pk_isdict(sm)) return;                                /* None: an outer state's still holds, as its q says */
    pk_obj *f = pk_get(d, sm, "G"), *tr = pk_get(d, sm, "TR");
    float back[3] = { 0, 0, 0 };
    int lum = pk_name_is(pk_get(d, sm, "S"), "Luminosity");
    uint8_t t[256];
    pk_func *fn = pk_isdict(tr) ? pk_load_func(d, tr) : NULL;
    if (f->type != PK_STREAM || r->depth > 12) { skipped(r); return; }
    if (lum) {
        pk_obj *bc = pk_get(d, sm, "BC");
        const pk_cs *cs = pk_load_cs(d, pk_get(d, pk_get(d, f, "Group"), "CS"), res);
        double c[PK_MAXN] = { 0 };
        if (cs && cs->n && pk_len(bc) && pk_numbers(d, bc, c, cs->n) == cs->n) pk_to_rgb(cs, c, back);
    }
    r->dev->begin_mask(r->dev, (pk_rect){ -1e6, -1e6, 1e6, 1e6 }, lum, back);
    save(r);
    gs *n = r->g;
    if (n != g) {
        n->ca = n->CA = 1;
        n->blend = PK_BM_NORMAL;
        set_ink(&n->fill, &pk_gray, NULL);
        set_ink(&n->stroke, &pk_gray, NULL);
        form(r, f, res);
        while (r->g != g) restore(r);
    }
    for (int i = 0; i < 256 && fn; i++) { double in = i / 255.0, o; pk_eval(fn, &in, 1, &o, 1); t[i] = (uint8_t)(pk_unit(o) * 255 + 0.5); }
    r->dev->end_mask(r->dev, fn ? t : NULL);
    g->clips++;
    g->masked = 1;
}

static pk_blend blend_of(pk_document *d, pk_obj *o) {
    static const char *const N[] = { "Normal", "Multiply", "Screen", "Overlay", "Darken", "Lighten", "ColorDodge", "ColorBurn", "HardLight", "SoftLight", "Difference", "Exclusion", "Hue", "Saturation", "Color", "Luminosity" };
    for (int i = 0; i < (o->type == PK_ARRAY ? pk_len(o) : 1); i++) { pk_obj *n = o->type == PK_ARRAY ? pk_at(d, o, i) : o; for (int k = 0; k < 16; k++) if (pk_name_is(n, N[k])) return (pk_blend)k; }
    return PK_BM_NORMAL;
}

static void dashes(pk_document *d, pk_stroke *s, pk_obj *a, double phase) {
    s->n_dash = pk_numbers(d, a, s->dash, 16);
    s->phase = phase;
    for (int i = 0; i < s->n_dash; i++) if (!(s->dash[i] >= 0)) s->n_dash = 0;
}

static void ext_gstate(run *r, pk_obj *e, pk_obj *res) {
    pk_document *d = r->d;
    gs *g = r->g;
    if (!pk_isdict(e)) return;
    for (int i = 0; i < e->u.dict.n; i++) {
        const char *k = e->u.dict.v[i].key;
        pk_obj *v = pk_resolve(d, e->u.dict.v[i].val);
        if (strcmp(k, "LW") == 0) g->pen.width = pk_num(v);
        else if (strcmp(k, "LC") == 0) g->pen.cap = pk_toint(v, 0);
        else if (strcmp(k, "LJ") == 0) g->pen.join = pk_toint(v, 0);
        else if (strcmp(k, "ML") == 0) g->pen.miter = pk_num(v);
        else if (strcmp(k, "D") == 0) dashes(d, &g->pen, pk_at(d, v, 0), pk_num(pk_at(d, v, 1)));
        else if (strcmp(k, "ca") == 0) g->ca = pk_unit(pk_num(v));
        else if (strcmp(k, "CA") == 0) g->CA = pk_unit(pk_num(v));
        else if (strcmp(k, "BM") == 0) g->blend = blend_of(d, v);
        else if (strcmp(k, "Font") == 0) { pk_font *f = pk_load_font(d, pk_at(d, v, 0)); if (f) g->font = f; g->size = pk_num(pk_at(d, v, 1)); }
        else if (strcmp(k, "SMask") == 0) soft_mask(r, v, res);
    }
}

/* --- text ------------------------------------------------------------------------------------------------------------ */

typedef struct { pk_matrix tm, lm; pk_path clip; int in; } text;

static void glyph(run *r, text *t, pk_face *f, int gid, pk_matrix m) {
    gs *g = r->g;
    pk_path p = { .ctx = r->c };
    int mode = g->render;
    if (f && f->outline(f, gid, &p) == 0 && p.n_cmd && !r->c->err) {
        p.face = f; p.gid = gid;
        if (mode == 0 || mode == 2 || mode == 4 || mode == 6) fill(r, &p, 0, m);
        if (mode == 1 || mode == 2 || mode == 5 || mode == 6) {
            /* The pen is the page's, not the glyph's: the outline goes to user space first. */
            pk_path u = { .ctx = r->c };
            int ok;
            pk_matrix inv = pk_invert(g->ctm, &ok);
            if (ok && pk_path_add(&u, &p, pk_concat(m, inv)) == 0) stroke(r, &u, g->ctm, &g->pen);
            pk_path_drop(&u);
        }
        if (mode >= 4) pk_path_add(&t->clip, &p, m);
    }
    pk_path_drop(&p);
}

static void type3(run *r, pk_font *f, int code, pk_matrix m, pk_obj *res) {
    pk_obj *p = f->names[code] ? pk_get(r->d, f->procs, f->names[code]) : f->procs;
    size_t n = 0;
    if (p->type != PK_STREAM || r->depth > 8) return;
    uint8_t *b = pk_load_stream(r->d, p, 0, &n, NULL);
    if (!b) return;
    gs *was = r->g;
    int unc = r->uncolored;
    save(r);
    if (r->g != was) {
        r->g->ctm = pk_concat(f->t3m, m);
        r->g->render = 0;
        r->depth++;
        content(r, b, n, pk_isdict(f->t3res) ? f->t3res : res);
        r->depth--;
        while (r->g != was) restore(r);
    }
    r->uncolored = unc;
    pk_free(r->c, b);
}

/* A mark as vertical writing has it, where Unicode has one so. */
static uint32_t upright(uint32_t u) {
    static const uint16_t V[][2] = {
        { 0x2014, 0xFE31 }, { 0x2025, 0xFE30 }, { 0x2026, 0xFE19 }, { 0x3001, 0xFE11 }, { 0x3002, 0xFE12 }, { 0x3008, 0xFE3F }, { 0x3009, 0xFE40 },
        { 0x300A, 0xFE3D }, { 0x300B, 0xFE3E }, { 0x300C, 0xFE41 }, { 0x300D, 0xFE42 }, { 0x300E, 0xFE43 }, { 0x300F, 0xFE44 }, { 0x3010, 0xFE3B },
        { 0x3011, 0xFE3C }, { 0x3014, 0xFE39 }, { 0x3015, 0xFE3A }, { 0xFF08, 0xFE35 }, { 0xFF09, 0xFE36 }, { 0xFF0C, 0xFE10 }, { 0xFF5B, 0xFE37 }, { 0xFF5D, 0xFE38 },
    };
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++) if (V[i][0] == u) return V[i][1];
    return u;
}

static void show(run *r, text *t, const uint8_t *s, size_t n, pk_obj *res) {
    gs *g = r->g;
    pk_font *f = g->font;
    const uint8_t *e = s + n;
    if (!f) { skipped(r); return; }
    if (!f->type3 && !f->face && s < e) skipped(r);                  /* its widths still say where the next goes */
    while (s < e && pk_ok(r->c)) {
        double w, vx = 0, vy = 0, w1 = 0;
        int gid = 0, space = 0, code = 0;
        pk_face *face = f->face;
        double sx = 1;
        if (f->cid) {
            uint32_t c = 0;
            int cid = 0, len = f->cmap ? pk_cmap_next(f->cmap, &s, e, &c, &cid) : (s++, 1);
            space = len == 1 && c == 32;
            w = f->dw;
            for (int i = 0; i < f->n_w; i++) if (cid >= f->w[i].from && cid <= f->w[i].to) { w = f->w[i].w; break; }
            if (f->vertical) {
                vx = w / 2; vy = f->dwy; w1 = f->dw1;
                for (int i = 0; i < f->n_w2; i++) if (cid >= f->w2[i].from && cid <= f->w2[i].to) { w1 = f->w2[i].w1; vx = f->w2[i].vx; vy = f->w2[i].vy; break; }
            }
            if (f->by_unicode) {
                uint32_t u = cid < f->n_cid2uni ? f->cid2uni[cid] : 0;
                if (!u && (uint32_t)c < (uint32_t)f->n_cid2uni) u = f->cid2uni[c];
                if (f->vertical) u = upright(u);
                gid = face && u ? face->by_unicode(face, u) : 0;
            } else if (f->cid2gid) gid = cid < f->n_cid2gid ? f->cid2gid[cid] : 0;
            else gid = face ? face->by_cid(face, cid) : 0;
            if (!gid && f->by_unicode && cid) r->page->skipped++;
        } else {
            code = *s++;
            space = code == 32;
            w = f->width[code];
            gid = f->gid[code];
            face = pk_face_of(f, &gid);
        }
        if (f->substitute && face && w > 0) { double a = face->advance(face, gid); if (a > 0 && (w / a < 0.98 || w / a > 1.02)) sx = w / a; }
        pk_matrix m = pk_concat((pk_matrix){ g->size * g->tz * sx, 0, 0, g->size * (f->symbols ? sx : 1), 0, g->rise }, pk_concat(t->tm, g->ctm));
        if (f->vertical) m = pk_concat((pk_matrix){ 1, 0, 0, 1, -vx, -vy }, m);
        if (f->type3) { if (g->render != 3) type3(r, f, code, m, res); w = w * f->t3m.a; }
        else if (g->render != 3 && (gid || !f->substitute)) glyph(r, t, face, gid, m);
        double tx = 0, ty = 0;
        if (f->vertical) ty = w1 * g->size + g->tc + (space ? g->tw : 0);
        else tx = (w * g->size + g->tc + (space ? g->tw : 0)) * g->tz;
        t->tm = pk_concat((pk_matrix){ 1, 0, 0, 1, tx, ty }, t->tm);
    }
}

static void end_text(run *r, text *t) {
    if (t->clip.n_cmd) { r->dev->clip_path(r->dev, &t->clip, 0, NULL, pk_identity); r->g->clips++; r->g->masked = 0; }
    pk_path_clear(&t->clip);
    t->in = 0;
}

/* --- the operators ------------------------------------------------------------------------------------------------------- */

#define MAX_ARGS 64
typedef struct { pk_obj *v[MAX_ARGS]; int n; } args;
static double A(const args *a, int i) { return i < a->n ? pk_num(a->v[i]) : 0; }

static void color(run *r, ink *k, const args *a, pk_obj *res) {
    double c[PK_MAXN] = { 0 };
    int n = 0;
    if (r->uncolored) return;
    for (; n < a->n && n < PK_MAXN && pk_isnum(a->v[n]); n++) c[n] = pk_num(a->v[n]);
    if (a->n && a->v[a->n - 1]->type == PK_NAME) {
        pk_obj *p = pk_get(r->d, pk_get(r->d, res, "Pattern"), a->v[a->n - 1]->u.str.s);
        memcpy(k->c, c, sizeof c);
        if (pk_isdict(p)) k->pattern = p; else skipped(r);
        return;
    }
    if (k->cs->kind == PK_CS_PATTERN) return;
    set_ink(k, k->cs, c);
}

/* An inline picture: its dictionary, "ID", its bytes, "EI". */
static void inline_image(run *r, pk_lex *l, pk_obj *res) {
    pk_obj *o = pk_aalloc(l->a, sizeof *o), *k;
    pk_pair v[32];
    int n = 0;
    while ((k = pk_parse(l)) && k->type == PK_NAME) { pk_obj *q = pk_parse(l); if (!q) return; if (n < 32) v[n++] = (pk_pair){ k->u.str.s, q }; }
    if (!o || !k || k->type != PK_KEYWORD || strcmp(k->u.str.s, "ID") != 0) return;
    o->type = PK_DICT;
    o->u.dict.v = v;
    o->u.dict.n = n;
    if (l->p < l->end && pk_is_white(*l->p)) l->p++;
    /* Bytes that are not filtered are as many as the picture needs; else "EI" between
     * spaces, with something after it that reads like content. */
    const uint8_t *s = l->p, *e = s;
    pk_document *d = r->d;
    if (pk_get2(d, o, "Filter", "F")->type == PK_NULL) {
        const pk_cs *cs = pk_load_cs(d, pk_get2(d, o, "ColorSpace", "CS"), res);
        pk_obj *im = pk_get2(d, o, "ImageMask", "IM");
        int bits = im->type == PK_BOOL && im->u.i ? 1 : (cs ? cs->n : 1) * pk_toint(pk_get2(d, o, "BitsPerComponent", "BPC"), 8), w = pk_toint(pk_get2(d, o, "Width", "W"), 0), h = pk_toint(pk_get2(d, o, "Height", "H"), 0);
        if (w > 0 && h > 0 && bits > 0) { uint64_t need = ((uint64_t)w * (uint64_t)bits + 7) / 8 * (uint64_t)h; if (need <= (uint64_t)(l->end - s)) e = s + need; }
    }
    for (; e < l->end; e++) {
        if (!(l->end - e >= 2 && e[0] == 'E' && e[1] == 'I') || (e > s && !pk_is_white(e[-1]) && e != s) || (l->end - e > 2 && !pk_is_white(e[2]))) continue;
        int bad = 0;
        for (const uint8_t *q = e + 2; q < l->end && q < e + 12; q++) if (*q > 126 || (*q < 32 && !pk_is_white(*q))) bad = 1;
        if (!bad) break;
    }
    l->p = e < l->end ? e + 2 : l->end;
    while (e > s && pk_is_white(e[-1]) && pk_get2(d, o, "Filter", "F")->type != PK_NULL) e--;
    draw_image(r, o, s, (size_t)(e - s), res);
}

static void content(run *r, const uint8_t *buf, size_t len, pk_obj *res) {
    pk_document *d = r->d;
    pk_context *c = r->c;
    pk_arena tmp = { c, NULL };
    pk_lex l = { buf, buf + len, NULL, &tmp, 0, 0, 0, 1 };
    args a = { .n = 0 };
    pk_path p = { .ctx = c };
    text t = { pk_identity, pk_identity, { .ctx = c }, 0 };
    gs *floor = r->g;                                       /* no Q of its own goes below where it began */
    int clip = 0, ops = 0, marked[64], nm = 0, deep = 0, was_hidden = r->hidden;
    pk_obj *o;
    while ((o = pk_parse(&l)) && pk_ok(c)) {
        if (o->type != PK_KEYWORD) { if (a.n < MAX_ARGS) a.v[a.n++] = o; continue; }
        const char *w = o->u.str.s;
        gs *g = r->g;
        pk_obj *nmv = a.n && a.v[0]->type == PK_NAME ? a.v[0] : NULL;
        #define IS(s) (strcmp(w, s) == 0)
        #define PAINT(fl, eo, st) do { \
            if (fl) fill(r, &p, eo, g->ctm); \
            if (st) stroke(r, &p, g->ctm, &g->pen); \
            if (clip) { r->dev->clip_path(r->dev, &p, clip == 2, NULL, g->ctm); g->clips++; g->masked = 0; clip = 0; } \
            pk_path_clear(&p); } while (0)
        switch (w[0]) {
        case 'q': if (IS("q")) { if (deep < 256) save(r); deep++; } break;
        case 'Q': if (IS("Q") && deep > 0) { if (deep <= 256 && r->g != floor) restore(r); deep--; } break;
        case 'c':
            if (IS("cm")) g->ctm = pk_concat((pk_matrix){ A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3), A(&a, 4), A(&a, 5) }, g->ctm);
            else if (IS("c")) pk_curveto(&p, A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3), A(&a, 4), A(&a, 5));
            else if (IS("cs") && nmv && !r->uncolored) { const pk_cs *cs = pk_load_cs(d, nmv, res); if (cs) set_ink(&g->fill, cs, NULL); else skipped(r); }
            break;
        case 'C': if (IS("CS") && nmv && !r->uncolored) { const pk_cs *cs = pk_load_cs(d, nmv, res); if (cs) set_ink(&g->stroke, cs, NULL); else skipped(r); } break;
        case 'w': if (IS("w")) g->pen.width = A(&a, 0) < 0 ? -A(&a, 0) : A(&a, 0); break;
        case 'J': if (IS("J")) g->pen.cap = pk_int(A(&a, 0)); break;
        case 'j': if (IS("j")) g->pen.join = pk_int(A(&a, 0)); break;
        case 'M': if (IS("M")) g->pen.miter = A(&a, 0); break;
        case 'd': if (IS("d") && a.n) dashes(d, &g->pen, a.v[0], A(&a, 1)); else if (IS("d1")) { r->uncolored = 1; } break;
        case 'm': if (IS("m")) pk_moveto(&p, A(&a, 0), A(&a, 1)); break;
        case 'l': if (IS("l")) pk_lineto(&p, A(&a, 0), A(&a, 1)); break;
        case 'v': if (IS("v")) pk_curveto(&p, p.cx, p.cy, A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3)); break;
        case 'y': if (IS("y")) pk_curveto(&p, A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3), A(&a, 2), A(&a, 3)); break;
        case 'h': if (IS("h")) pk_closepath(&p); break;
        case 'r':
            if (IS("re")) pk_rectto(&p, A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3));
            else if (IS("rg") && !r->uncolored) { double v[PK_MAXN] = { A(&a, 0), A(&a, 1), A(&a, 2) }; set_ink(&g->fill, &pk_rgb, v); }
            break;
        case 'R': if (IS("RG") && !r->uncolored) { double v[PK_MAXN] = { A(&a, 0), A(&a, 1), A(&a, 2) }; set_ink(&g->stroke, &pk_rgb, v); } break;
        case 'g': if (IS("g") && !r->uncolored) { double v[PK_MAXN] = { A(&a, 0) }; set_ink(&g->fill, &pk_gray, v); } else if (IS("gs") && nmv) ext_gstate(r, pk_get(d, pk_get(d, res, "ExtGState"), nmv->u.str.s), res); break;
        case 'G': if (IS("G") && !r->uncolored) { double v[PK_MAXN] = { A(&a, 0) }; set_ink(&g->stroke, &pk_gray, v); } break;
        case 'k': if (IS("k") && !r->uncolored) { double v[PK_MAXN] = { A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3) }; set_ink(&g->fill, &pk_cmyk, v); } break;
        case 'K': if (IS("K") && !r->uncolored) { double v[PK_MAXN] = { A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3) }; set_ink(&g->stroke, &pk_cmyk, v); } break;
        case 'S': if (IS("S")) PAINT(0, 0, 1); else if (IS("SC") || IS("SCN")) color(r, &g->stroke, &a, res); break;
        case 's':
            if (IS("s")) { pk_closepath(&p); PAINT(0, 0, 1); }
            else if (IS("sc") || IS("scn")) color(r, &g->fill, &a, res);
            else if (IS("sh") && nmv && !r->hidden) { pk_shade *s = pk_load_shade(d, pk_get(d, pk_get(d, res, "Shading"), nmv->u.str.s), res); pk_paint q = paint_of(r, 0); if (s) r->dev->fill_shade(r->dev, s, g->ctm, &q, 0); else skipped(r); }
            break;
        case 'f': if (IS("f")) PAINT(1, 0, 0); else if (IS("f*")) PAINT(1, 1, 0); break;
        case 'F': if (IS("F")) PAINT(1, 0, 0); break;
        case 'b': if (IS("b")) { pk_closepath(&p); PAINT(1, 0, 1); } else if (IS("b*")) { pk_closepath(&p); PAINT(1, 1, 1); } break;
        case 'n': if (IS("n")) PAINT(0, 0, 0); break;
        case 'W': if (IS("W")) clip = 1; else if (IS("W*")) clip = 2; break;
        case 'B':
            if (IS("B")) PAINT(1, 0, 1);
            else if (IS("B*")) PAINT(1, 1, 1);
            else if (IS("BT")) { t.tm = t.lm = pk_identity; t.in = 1; }
            else if (IS("BI")) inline_image(r, &l, res);
            else if (IS("BMC") || IS("BDC")) {
                int hide = 0;
                if (IS("BDC") && nmv && strcmp(nmv->u.str.s, "OC") == 0 && a.n > 1 && a.v[1]->type == PK_NAME) {
                    pk_obj *pr = pk_get(d, res, "Properties");
                    for (int i = 0; pk_isdict(pr) && i < pr->u.dict.n; i++) if (strcmp(pr->u.dict.v[i].key, a.v[1]->u.str.s) == 0) hide = pk_oc_hidden(d, pr->u.dict.v[i].val, 0);
                }
                if (nm < 64) marked[nm] = hide;
                if (hide && nm < 64) r->hidden++;
                nm++;
            }
            break;
        case 'E': if (IS("ET")) end_text(r, &t); else if (IS("EMC") && nm > 0) { nm--; if (nm < 64 && marked[nm]) r->hidden--; } break;
        case 'D':
            if (IS("Do") && nmv) {
                pk_obj *xo = pk_get(d, res, "XObject"), *x = pk_get(d, xo, nmv->u.str.s), *oc = NULL;
                for (int i = 0; pk_isdict(x) && i < x->u.dict.n; i++) if (strcmp(x->u.dict.v[i].key, "OC") == 0) oc = x->u.dict.v[i].val;
                if (oc && pk_oc_hidden(d, oc, 0)) break;
                if (pk_name_is(pk_get(d, x, "Subtype"), "Image")) draw_image(r, x, NULL, 0, res);
                else if (pk_name_is(pk_get(d, x, "Subtype"), "Form") || x->type == PK_STREAM) form(r, x, res);
                else skipped(r);
            }
            break;
        case 'T':
            if (IS("Tc")) g->tc = A(&a, 0);
            else if (IS("Tw")) g->tw = A(&a, 0);
            else if (IS("Tz")) g->tz = A(&a, 0) / 100;
            else if (IS("TL")) g->tl = A(&a, 0);
            else if (IS("Tr")) g->render = pk_int(A(&a, 0)) & 7;
            else if (IS("Ts")) g->rise = A(&a, 0);
            else if (IS("Tf") && nmv) { pk_font *f = pk_load_font(d, pk_get(d, pk_get(d, res, "Font"), nmv->u.str.s)); g->font = f; if (!f) skipped(r); g->size = A(&a, 1); }
            else if (IS("Td") || IS("TD")) { if (IS("TD")) g->tl = -A(&a, 1); t.tm = t.lm = pk_concat((pk_matrix){ 1, 0, 0, 1, A(&a, 0), A(&a, 1) }, t.lm); }
            else if (IS("Tm")) t.tm = t.lm = (pk_matrix){ A(&a, 0), A(&a, 1), A(&a, 2), A(&a, 3), A(&a, 4), A(&a, 5) };
            else if (IS("T*")) t.tm = t.lm = pk_concat((pk_matrix){ 1, 0, 0, 1, 0, -g->tl }, t.lm);
            else if (IS("Tj") && a.n && a.v[0]->type == PK_STRING) show(r, &t, (const uint8_t *)a.v[0]->u.str.s, a.v[0]->u.str.n, res);
            else if (IS("TJ") && a.n && a.v[0]->type == PK_ARRAY) for (int i = 0; i < a.v[0]->u.arr.n; i++) {
                pk_obj *e = a.v[0]->u.arr.v[i];
                if (e->type == PK_STRING) show(r, &t, (const uint8_t *)e->u.str.s, e->u.str.n, res);
                else if (pk_isnum(e)) { double k = -pk_num(e) / 1000 * g->size; t.tm = pk_concat(g->font && g->font->vertical ? (pk_matrix){ 1, 0, 0, 1, 0, k } : (pk_matrix){ 1, 0, 0, 1, k * g->tz, 0 }, t.tm); }
            }
            break;
        case '\'': case '"':
            if (w[0] == '"') { g->tw = A(&a, 0); g->tc = A(&a, 1); }
            t.tm = t.lm = pk_concat((pk_matrix){ 1, 0, 0, 1, 0, -g->tl }, t.lm);
            if (a.n && a.v[a.n - 1]->type == PK_STRING) show(r, &t, (const uint8_t *)a.v[a.n - 1]->u.str.s, a.v[a.n - 1]->u.str.n, res);
            break;
        default: break;
        }
        #undef IS
        #undef PAINT
        a.n = 0;
        if (++ops % 256 == 0) pk_arena_drop(&tmp);           /* what they were made of is done with */
    }
    if (t.in) end_text(r, &t);
    while (r->g != floor) restore(r);
    r->hidden = was_hidden;
    pk_path_drop(&p);
    pk_path_drop(&t.clip);
    pk_arena_drop(&tmp);
}

/* --- annotations (§12.5.5) ------------------------------------------------------------------------------------------------------ */

static void annots(run *r) {
    pk_document *d = r->d;
    pk_obj *as = pk_get(d, r->page->obj, "Annots");
    for (int i = 0; i < pk_len(as) && pk_ok(r->c); i++) {
        pk_obj *a = pk_at(d, as, i), *n = pk_get(d, pk_get(d, a, "AP"), "N"), *st = pk_get(d, a, "AS"), *oc = NULL;
        int f = pk_toint(pk_get(d, a, "F"), 0);
        pk_rect rc, bb;
        pk_matrix m = pk_identity;
        if (f & (2 | 32) || pk_name_is(pk_get(d, a, "Subtype"), "Popup")) continue;       /* hidden, or not for looking at */
        for (int k = 0; pk_isdict(a) && k < a->u.dict.n; k++) if (strcmp(a->u.dict.v[k].key, "OC") == 0) oc = a->u.dict.v[k].val;
        if (oc && pk_oc_hidden(d, oc, 0)) continue;
        if (n->type == PK_DICT) n = st->type == PK_NAME ? pk_get(d, n, st->u.str.s) : n;
        if (n->type != PK_STREAM || !pk_rect_of(d, pk_get(d, a, "Rect"), &rc) || !pk_rect_of(d, pk_get(d, n, "BBox"), &bb) || pk_rect_empty(bb)) continue;
        pk_matrix_of(d, pk_get(d, n, "Matrix"), &m);
        pk_rect q = pk_rect_by(bb, m);
        double sx = q.x1 > q.x0 ? (rc.x1 - rc.x0) / (q.x1 - q.x0) : 1, sy = q.y1 > q.y0 ? (rc.y1 - rc.y0) / (q.y1 - q.y0) : 1;
        gs *was = r->g;
        save(r);
        if (r->g == was) return;
        r->g->ctm = pk_concat((pk_matrix){ sx, 0, 0, sy, rc.x0 - q.x0 * sx, rc.y0 - q.y0 * sy }, r->g->ctm);
        form(r, n, NULL);
        while (r->g != was) restore(r);
    }
}

/* --- a page ------------------------------------------------------------------------------------------------------------------------ */

pk_err pk_run_page(pk_page *page, pk_device *dev, pk_matrix ctm) {
    pk_document *d = page->doc;
    pk_context *c = d->ctx;
    if (!dev) { pk_err e = pk_take_error(c); return e ? e : PK_E_MEMORY; }
    const double u = page->unit, w = (page->box.x1 - page->box.x0) * u, h = (page->box.y1 - page->box.y0) * u;
    /* From user space, its y upward, to points from the top left; then turned. */
    pk_matrix m = { u, 0, 0, -u, -page->box.x0 * u, page->box.y1 * u };
    if (page->rotate == 90) m = pk_concat(m, (pk_matrix){ 0, 1, -1, 0, h, 0 });
    else if (page->rotate == 180) m = pk_concat(m, (pk_matrix){ -1, 0, 0, -1, w, h });
    else if (page->rotate == 270) m = pk_concat(m, (pk_matrix){ 0, -1, 1, 0, 0, w });
    m = pk_concat(m, ctm);
    gs g = { .ctm = m, .ca = 1, .CA = 1, .tz = 1, .pen = { .width = 1, .miter = 10 } };
    set_ink(&g.fill, &pk_gray, NULL);
    set_ink(&g.stroke, &pk_gray, NULL);
    run r = { .page = page, .d = d, .c = c, .dev = dev, .g = &g, .base = m };
    page->skipped = 0;
    pk_path box = { .ctx = c };
    pk_rectto(&box, page->box.x0, page->box.y0, page->box.x1 - page->box.x0, page->box.y1 - page->box.y0);
    dev->clip_path(dev, &box, 0, NULL, m);
    pk_path_drop(&box);
    /* Its streams as one: an operator may be begun in one and ended in the next. */
    pk_obj *cs = pk_get(d, page->obj, "Contents"), *res = NULL;
    int up = 0;                                                /* no taller than the tree may be: one may be its own parent */
    for (pk_obj *n = page->obj; pk_isdict(n) && !res && up < c->lim.max_depth; up++, n = pk_get(d, n, "Parent")) { pk_obj *v = pk_get(d, n, "Resources"); if (pk_isdict(v)) res = v; if (!pk_ok(c)) break; }
    pk_buf b = { 0 };
    for (int i = 0; i < (cs->type == PK_ARRAY ? pk_len(cs) : 1); i++) {
        pk_obj *s = cs->type == PK_ARRAY ? pk_at(d, cs, i) : cs;
        size_t n = 0;
        uint8_t *q = pk_load_stream(d, s, 0, &n, NULL);
        if (q) { pk_buf_add(c, &b, q, n); pk_buf_byte(c, &b, '\n'); } else if (s->type != PK_NULL) page->skipped++;
        pk_free(c, q);
    }
    if (b.p) content(&r, b.p, b.n, res);
    pk_buf_drop(c, &b);
    if (pk_ok(c)) annots(&r);
    while (g.clips-- > 0) dev->pop_clip(dev);
    dev->pop_clip(dev);
    return pk_take_error(c);
}
