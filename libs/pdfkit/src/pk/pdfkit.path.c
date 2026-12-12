/*
 * Paths, and the outline of a stroked one (ISO 32000-2 §8.5.3): width, caps, joins and
 * dashes, worked out in the path's own space so a pen stretched by the page is an ellipse.
 */
#include "pk/pdfkit.priv.h"

static int grow(pk_path *p, int cmds, int xys) {
    if (p->n_cmd + cmds > p->cap_cmd) {
        int cap = p->cap_cmd ? p->cap_cmd * 2 : 32;
        while (cap < p->n_cmd + cmds) cap *= 2;
        uint8_t *g = cap > 1 << 28 ? NULL : pk_realloc(p->ctx, p->cmd, (size_t)cap);
        if (!g) { pk_fail(p->ctx, PK_E_MEMORY); return -1; }
        p->cmd = g;
        p->cap_cmd = cap;
    }
    if (p->n_xy + xys > p->cap_xy) {
        int cap = p->cap_xy ? p->cap_xy * 2 : 64;
        while (cap < p->n_xy + xys) cap *= 2;
        double *g = cap > 1 << 28 ? NULL : pk_realloc(p->ctx, p->xy, (size_t)cap * sizeof *g);
        if (!g) { pk_fail(p->ctx, PK_E_MEMORY); return -1; }
        p->xy = g;
        p->cap_xy = cap;
    }
    return 0;
}
static double sane(double v) { return v != v ? 0 : v > 1e12 ? 1e12 : v < -1e12 ? -1e12 : v; }
static void add(pk_path *p, int cmd, const double *xy, int n) {
    if (grow(p, 1, n) != 0) return;
    p->cmd[p->n_cmd++] = (uint8_t)cmd;
    for (int i = 0; i < n; i++) p->xy[p->n_xy++] = sane(xy[i]);
    if (n) { p->cx = p->xy[p->n_xy - 2]; p->cy = p->xy[p->n_xy - 1]; }
}
void pk_moveto(pk_path *p, double x, double y) {
    /* One after another: only the last counts. */
    if (p->n_cmd && p->cmd[p->n_cmd - 1] == PK_MOVE) { p->n_cmd--; p->n_xy -= 2; }
    add(p, PK_MOVE, (double[]){ x, y }, 2);
    p->sx = p->cx; p->sy = p->cy;
}
static void begun(pk_path *p, double x, double y) { if (!p->n_cmd) pk_moveto(p, x, y); else if (p->cmd[p->n_cmd - 1] == PK_CLOSE) pk_moveto(p, p->sx, p->sy); }
void pk_lineto(pk_path *p, double x, double y) { begun(p, x, y); add(p, PK_LINE, (double[]){ x, y }, 2); }
void pk_curveto(pk_path *p, double a, double b, double c, double d, double e, double f) { begun(p, a, b); add(p, PK_CURVE, (double[]){ a, b, c, d, e, f }, 6); }
void pk_closepath(pk_path *p) { if (p->n_cmd && p->cmd[p->n_cmd - 1] != PK_CLOSE) { add(p, PK_CLOSE, NULL, 0); p->cx = p->sx; p->cy = p->sy; } }
void pk_rectto(pk_path *p, double x, double y, double w, double h) { pk_moveto(p, x, y); pk_lineto(p, x + w, y); pk_lineto(p, x + w, y + h); pk_lineto(p, x, y + h); pk_closepath(p); }
void pk_path_clear(pk_path *p) { p->n_cmd = p->n_xy = 0; p->cx = p->cy = p->sx = p->sy = 0; }
void pk_path_drop(pk_path *p) { pk_free(p->ctx, p->cmd); pk_free(p->ctx, p->xy); pk_context *c = p->ctx; memset(p, 0, sizeof *p); p->ctx = c; }
int pk_path_add(pk_path *to, const pk_path *f, pk_matrix m) {
    if (grow(to, f->n_cmd, f->n_xy) != 0) return -1;
    memcpy(to->cmd + to->n_cmd, f->cmd, (size_t)f->n_cmd);
    for (int i = 0; i < f->n_xy; i += 2) { double x, y; pk_apply(m, f->xy[i], f->xy[i + 1], &x, &y); to->xy[to->n_xy + i] = sane(x); to->xy[to->n_xy + i + 1] = sane(y); }
    to->n_cmd += f->n_cmd;
    to->n_xy += f->n_xy;
    return 0;
}
pk_rect pk_bound_path(const pk_path *p, pk_matrix m) {
    pk_rect r = { 0, 0, 0, 0 };
    for (int i = 0; i < p->n_xy; i += 2) {
        double x, y;
        pk_apply(m, p->xy[i], p->xy[i + 1], &x, &y);
        if (!i || x < r.x0) r.x0 = x;
        if (!i || x > r.x1) r.x1 = x;
        if (!i || y < r.y0) r.y0 = y;
        if (!i || y > r.y1) r.y1 = y;
    }
    return r;
}

/* --- stroking ------------------------------------------------------------------------------------------ */

typedef struct { double x, y; } pt;
typedef struct { pt *v; int n, cap; pk_context *c; } line;
static void push(line *l, double x, double y) {
    if (l->n && l->v[l->n - 1].x == x && l->v[l->n - 1].y == y) return;
    if (l->n == l->cap) { int cap = l->cap ? l->cap * 2 : 64; pt *g = cap > 1 << 26 ? NULL : pk_realloc(l->c, l->v, (size_t)cap * sizeof *g); if (!g) { pk_fail(l->c, PK_E_MEMORY); return; } l->v = g; l->cap = cap; }
    l->v[l->n++] = (pt){ x, y };
}

/* A curve as lines no more than `tol` from it. */
static void flat(line *l, const double *q, double x0, double y0, double tol) {
    double ux = 3 * q[0] - 2 * x0 - q[4], uy = 3 * q[1] - 2 * y0 - q[5], vx = 3 * q[2] - 2 * q[4] - x0, vy = 3 * q[3] - 2 * q[5] - y0;
    ux *= ux; uy *= uy; vx *= vx; vy *= vy;
    double e = (ux > vx ? ux : vx) + (uy > vy ? uy : vy);
    int n = (int)pk_clamp(pk_sqrt(pk_sqrt(e) / (4 * tol)) + 1, 1, 200);
    for (int i = 1; i <= n; i++) {
        double t = (double)i / n, s = 1 - t, a = s * s * s, b = 3 * s * s * t, c = 3 * s * t * t, d = t * t * t;
        push(l, a * x0 + b * q[0] + c * q[2] + d * q[4], a * y0 + b * q[1] + c * q[3] + d * q[5]);
    }
}

typedef struct { const pk_stroke *s; pk_matrix m; pk_path *o; double r; int steps; } pen;

static void go(pen *p, int first, double x, double y) { double u, v; pk_apply(p->m, x, y, &u, &v); if (first) pk_moveto(p->o, u, v); else pk_lineto(p->o, u, v); }

/* Each piece of the stroke is a shape of its own, all turned the same way: filled
 * together, what they share is one ink. */
static void quad(pen *p, pt a, pt b, double nx, double ny) {
    go(p, 1, a.x + nx, a.y + ny); go(p, 0, b.x + nx, b.y + ny); go(p, 0, b.x - nx, b.y - ny); go(p, 0, a.x - nx, a.y - ny);
    pk_closepath(p->o);
}
static void disc(pen *p, pt c) {
    for (int i = 0; i < p->steps; i++) { double t = -6.283185307179586 * i / p->steps; go(p, !i, c.x + p->r * pk_cos(t), c.y + p->r * pk_sin(t)); }
    pk_closepath(p->o);
}
/* `d` the unit way into the corner, `e` out of it. */
static void join(pen *p, pt c, pt d, pt e) {
    double cr = d.x * e.y - d.y * e.x, dt = d.x * e.x + d.y * e.y, r = p->r, s = cr > 0 ? -1 : 1;
    if (cr == 0 && dt > 0) return;
    if (p->s->join == 1) { disc(p, c); return; }
    pt a = { c.x - s * d.y * r, c.y + s * d.x * r }, b = { c.x - s * e.y * r, c.y + s * e.x * r };
    double in = (1 + dt) / 2;                                        /* sin squared of half the angle between them */
    int miter = p->s->join == 0 && in > 0 && 1 <= p->s->miter * p->s->miter * in;
    pt q[4] = { c, a, b, b };
    int n = 3;
    if (miter) { double k = r / in / 2; q[2] = (pt){ c.x - s * (d.y + e.y) * k, c.y + s * (d.x + e.x) * k }; q[3] = b; n = 4; }
    for (int i = 0; i < n; i++) { pt v = q[s < 0 ? i : n - 1 - i]; go(p, !i, v.x, v.y); }
    pk_closepath(p->o);
}
static void cap(pen *p, pt c, pt out) {                              /* `out` the unit way off the end */
    if (p->s->cap == 1) disc(p, c);
    else if (p->s->cap == 2) quad(p, c, (pt){ c.x + out.x * p->r, c.y + out.y * p->r }, -out.y * p->r, out.x * p->r);
}

static pt unit(pt a, pt b) { double x = b.x - a.x, y = b.y - a.y, l = pk_sqrt(x * x + y * y); return l > 0 ? (pt){ x / l, y / l } : (pt){ 1, 0 }; }

static void draw(pen *p, const pt *v, int n, int closed) {
    if (n == 1 || (n == 2 && closed && v[0].x == v[1].x && v[0].y == v[1].y)) {        /* a dot, with caps that make one */
        if (p->s->cap == 1) disc(p, v[0]);
        else if (p->s->cap == 2) quad(p, (pt){ v[0].x - p->r, v[0].y }, (pt){ v[0].x + p->r, v[0].y }, 0, p->r);
        return;
    }
    if (closed && n > 2 && v[0].x == v[n - 1].x && v[0].y == v[n - 1].y) n--;
    int segs = closed ? n : n - 1;
    pt prev = { 0, 0 }, first = { 0, 0 };
    for (int i = 0; i < segs; i++) {
        pt a = v[i], b = v[(i + 1) % n], d = unit(a, b);
        quad(p, a, b, -d.y * p->r, d.x * p->r);
        if (i) join(p, a, prev, d); else first = d;
        prev = d;
        if ((i & 1023) == 1023 && !pk_ok(p->o->ctx)) return;
    }
    if (closed) join(p, v[0], prev, first);
    else { cap(p, v[0], (pt){ -first.x, -first.y }); cap(p, v[n - 1], prev); }
}

/* `v` cut by the dashes, each piece drawn. */
static void dashed(pen *p, const pt *v, int n, int closed, line *tmp) {
    const pk_stroke *s = p->s;
    double total = 0, left;
    int i = 0, on;
    for (int k = 0; k < s->n_dash; k++) total += s->dash[k];
    if (!(total > 0)) { draw(p, v, n, closed); return; }
    double ph = s->phase;
    if (ph < 0) ph += total * 2 * (1 + pk_floor(-ph / (total * 2)));
    ph -= pk_floor(ph / (total * (s->n_dash & 1 ? 2 : 1))) * total * (s->n_dash & 1 ? 2 : 1);
    for (on = 1; ph >= s->dash[i] && ph > 0; i = (i + 1) % s->n_dash) { ph -= s->dash[i]; on = !on; if (total <= 0) break; }
    left = s->dash[i] - ph;
    tmp->n = 0;
    int segs = closed && !(v[0].x == v[n - 1].x && v[0].y == v[n - 1].y) ? n : n - 1;
    double run = 0;
    if (on) push(tmp, v[0].x, v[0].y);
    for (int k = 0; k < segs; k++) {
        pt a = v[k], b = v[(k + 1) % n], d = unit(a, b);
        double len = pk_sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y)), at = 0;
        if (!(len > 0)) continue;
        while (len - at > left) {
            at += left;
            pt c = { a.x + d.x * at, a.y + d.y * at };
            if (on) { push(tmp, c.x, c.y); draw(p, tmp->v, tmp->n, 0); tmp->n = 0; }
            on = !on;
            i = (i + 1) % s->n_dash;
            left = s->dash[i];
            if (on) { tmp->n = 0; push(tmp, c.x, c.y); }
            if (++run > 200000 || !pk_ok(p->o->ctx)) return;
        }
        left -= len - at;
        if (on) push(tmp, b.x, b.y);
    }
    if (on && tmp->n) draw(p, tmp->v, tmp->n, 0);
}

int pk_stroke_path(const pk_path *f, const pk_stroke *s, pk_matrix m, pk_path *out) {
    double det = m.a * m.d - m.b * m.c, scale = pk_sqrt(det < 0 ? -det : det), w = s->width;
    double big = pk_sqrt((m.a * m.a + m.b * m.b > m.c * m.c + m.d * m.d) ? m.a * m.a + m.b * m.b : m.c * m.c + m.d * m.d);
    if (!(big > 0)) return 0;
    if (!(scale > big * 1e-3)) scale = big;
    /* A line thinner than a pixel is a pixel wide: the spec's thinnest, and seen. */
    if (!(w * scale > 1)) w = 1 / scale;
    pen p = { s, m, out, w / 2, 8 };
    p.steps = (int)pk_clamp(pk_sqrt(p.r * big) * 8, 8, 200);
    line l = { .c = out->ctx }, t = { .c = out->ctx };
    double tol = 0.1 / big;
    int xy = 0;
    for (int i = 0; i <= f->n_cmd; i++) {
        int c = i < f->n_cmd ? f->cmd[i] : PK_MOVE, closed = c == PK_CLOSE;
        if (c == PK_MOVE || closed) {
            if (l.n && (l.n > 1 || closed || (i && f->cmd[i - 1] != PK_MOVE))) { if (s->n_dash) dashed(&p, l.v, l.n, closed, &t); else draw(&p, l.v, l.n, closed); }
            pt st = l.n ? l.v[0] : (pt){ 0, 0 };
            l.n = 0;
            if (i == f->n_cmd) break;
            if (closed) { push(&l, st.x, st.y); if (i + 1 >= f->n_cmd || f->cmd[i + 1] == PK_MOVE) l.n = 0; }
            else { push(&l, f->xy[xy], f->xy[xy + 1]); xy += 2; }
        } else if (c == PK_LINE) { push(&l, f->xy[xy], f->xy[xy + 1]); xy += 2; }
        else { double x = l.n ? l.v[l.n - 1].x : 0, y = l.n ? l.v[l.n - 1].y : 0; flat(&l, f->xy + xy, x, y, tol); xy += 6; }
        if (!pk_ok(out->ctx)) break;
    }
    pk_free(out->ctx, l.v);
    pk_free(out->ctx, t.v);
    return out->ctx->err ? -1 : 0;
}
