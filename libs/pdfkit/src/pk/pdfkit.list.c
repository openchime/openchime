/*
 * The list device: what is drawn written down, and drawn again later by another matrix,
 * so a page is read once and painted at as many sizes as are wanted.
 */
#include "pk/pdfkit.priv.h"

enum { L_FILL, L_CLIP, L_POP, L_IMAGE, L_SHADE, L_GROUP, L_END_GROUP, L_MASK, L_END_MASK, L_TILE, L_END_TILE };
typedef struct op {
    struct op *next;
    int kind, a, b;
    pk_matrix m;
    pk_paint p;
    pk_rect r, s;
    double x, y;
    pk_path path;
    pk_stroke *pen;
    pk_image im;
    const pk_shade *shade;
    float back[3];
    uint8_t *tr;
} op;
struct pk_display_list { pk_context *c; pk_arena a; op *first, *last; };
typedef struct { pk_device d; pk_display_list *l; } rec;

static op *add(pk_device *p, int kind, pk_matrix m) {
    pk_display_list *l = ((rec *)p)->l;
    op *o = pk_aalloc(&l->a, sizeof *o);
    if (!o) return NULL;
    o->kind = kind;
    o->m = m;
    if (l->last) l->last->next = o; else l->first = o;
    l->last = o;
    return o;
}
static void *copy(pk_device *p, const void *v, size_t n) { void *o = v && n ? pk_aalloc(&((rec *)p)->l->a, n) : NULL; if (o) memcpy(o, v, n); return o; }
static void path(pk_device *p, op *o, const pk_path *q) {
    if (!o) return;
    o->path = (pk_path){ .ctx = p->ctx, .cmd = copy(p, q->cmd, (size_t)q->n_cmd), .xy = copy(p, q->xy, (size_t)q->n_xy * sizeof *q->xy) };
    if (o->path.cmd && o->path.xy) { o->path.face = q->face; o->path.gid = q->gid; o->path.n_cmd = q->n_cmd; o->path.n_xy = q->n_xy; }
}
static void r_fill(pk_device *p, const pk_path *q, int eo, const pk_stroke *pen, pk_matrix m, const pk_paint *c) { op *o = add(p, L_FILL, m); path(p, o, q); if (o) { o->a = eo; o->pen = copy(p, pen, sizeof *pen); o->p = *c; } }
static void r_clip(pk_device *p, const pk_path *q, int eo, const pk_stroke *pen, pk_matrix m) { op *o = add(p, L_CLIP, m); path(p, o, q); if (o) { o->a = eo; o->pen = copy(p, pen, sizeof *pen); } }
static void r_pop(pk_device *p) { add(p, L_POP, pk_identity); }
static void r_image(pk_device *p, const pk_image *im, pk_matrix m, const pk_paint *c) {
    op *o = add(p, L_IMAGE, m);
    if (!o) return;
    o->im = *im;
    o->p = *c;
    o->im.px = copy(p, im->px, (size_t)im->w * (size_t)im->h * (size_t)im->n);
    o->im.alpha = copy(p, im->alpha, (size_t)im->aw * (size_t)im->ah);
}
static void r_shade(pk_device *p, const pk_shade *s, pk_matrix m, const pk_paint *c, int bg) { op *o = add(p, L_SHADE, m); if (o) { o->shade = s; o->p = *c; o->a = bg; } }
/* Boxes of groups and masks are where they were drawn: kept with no matrix but the next one. */
static void r_group(pk_device *p, pk_rect r, int iso, int ko, double alpha, pk_blend m) { op *o = add(p, L_GROUP, pk_identity); if (o) { o->r = r; o->a = iso; o->b = ko; o->p.alpha = alpha; o->p.blend = m; } }
static void r_end_group(pk_device *p) { add(p, L_END_GROUP, pk_identity); }
static void r_mask(pk_device *p, pk_rect r, int lum, const float b[3]) { op *o = add(p, L_MASK, pk_identity); if (o) { o->r = r; o->a = lum; if (b) memcpy(o->back, b, sizeof o->back); } }
static void r_end_mask(pk_device *p, const uint8_t t[256]) { op *o = add(p, L_END_MASK, pk_identity); if (o) o->tr = copy(p, t, 256); }
static int r_tile(pk_device *p, pk_rect area, pk_rect cell, double xs, double ys, pk_matrix m) { op *o = add(p, L_TILE, m); if (o) { o->r = area; o->s = cell; o->x = xs; o->y = ys; } return o != NULL; }
static void r_end_tile(pk_device *p) { add(p, L_END_TILE, pk_identity); }
static void r_drop(pk_device *p) { pk_free(p->ctx, p); }

pk_display_list *pk_new_display_list(pk_context *c) { pk_display_list *l = pk_calloc(c, 1, sizeof *l); if (l) { l->c = c; l->a.ctx = c; } return l; }
void pk_drop_display_list(pk_display_list *l) { if (l) { pk_arena_drop(&l->a); pk_free(l->c, l); } }
pk_device *pk_new_list_device(pk_context *c, pk_display_list *l) {
    rec *r = pk_calloc(c, 1, sizeof *r);
    if (!r) return NULL;
    r->d = (pk_device){ c, r_fill, r_clip, r_pop, r_image, r_shade, r_group, r_end_group, r_mask, r_end_mask, r_tile, r_end_tile, r_drop };
    r->l = l;
    return &r->d;
}

pk_err pk_run_display_list(pk_display_list *l, pk_device *d, pk_matrix ctm) {
    int skip = 0;
    if (!d) { pk_err e = pk_take_error(l->c); return e ? e : PK_E_MEMORY; }
    for (op *o = l->first; o && pk_ok(l->c); o = o->next) {
        pk_matrix m = pk_concat(o->m, ctm);
        if (skip) { skip += (o->kind == L_TILE) - (o->kind == L_END_TILE); continue; }
        switch (o->kind) {
        case L_FILL: d->fill_path(d, &o->path, o->a, o->pen, m, &o->p); break;
        case L_CLIP: d->clip_path(d, &o->path, o->a, o->pen, m); break;
        case L_POP: d->pop_clip(d); break;
        case L_IMAGE: if (o->im.px) d->fill_image(d, &o->im, m, &o->p); break;
        case L_SHADE: d->fill_shade(d, o->shade, m, &o->p, o->a); break;
        case L_GROUP: d->begin_group(d, pk_rect_by(o->r, ctm), o->a, o->b, o->p.alpha, o->p.blend); break;
        case L_END_GROUP: d->end_group(d); break;
        case L_MASK: d->begin_mask(d, pk_rect_by(o->r, ctm), o->a, o->back); break;
        case L_END_MASK: d->end_mask(d, o->tr); break;
        case L_TILE: skip = !d->begin_tile(d, o->r, o->s, o->x, o->y, m); break;
        case L_END_TILE: d->end_tile(d); break;
        }
    }
    return pk_take_error(l->c);
}
