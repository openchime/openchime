/*
 * JPEG 2000 (ITU-T T.800) as a PDF carries it: a JP2 file or its codestream alone, Part 1
 * -- every progression, both wavelets, the colour transforms, the code-block styles,
 * regions of interest by shifting, palettes and channel definitions. Components of
 * different sizes are brought to the picture's. Out come 8 bits a sample.
 */
#include "pk/pdfkit.priv.h"
#include "pk/pdfkit.mq.h"

#include <stdlib.h>

#define MAX_COMPS 16
#define MAX_RES   33

typedef struct { int style, prog, layers, mct; int levels, xcb, ycb, cbstyle, wavelet; uint8_t pp[MAX_RES]; } cod;
typedef struct { int style, guard; uint16_t step[3 * MAX_RES + 1]; int n; } qcd;
typedef struct { int prec, sgnd, dx, dy; } comp;

typedef struct { int x0, y0, x1, y1; } box;
typedef struct {
    box b;
    int inc, zero, lblock, passes, n_seg;            /* inc: the layer it is first in, -1 not yet */
    struct cseg { uint8_t *p; uint32_t len; int passes; } *seg;
} block;
typedef struct { int w, h, levels; int lw[12], lh[12]; struct node { int v, low; uint8_t known; } *n[12]; } tree;
typedef struct { box b; block *blk; int cw, ch; tree inc, zero; } precinct;
typedef struct { box b; int orient, expn, mant, gain; int numbps; precinct *prec; } band;
typedef struct { box b; int pw, ph, ppx, ppy; band bands[3]; int n_bands; } res;
typedef struct { box b; res *r; int levels; cod c; qcd q; int roi; float *f; int32_t *i; } tcomp;

typedef struct { const uint8_t *p; size_t n; } span;
typedef struct {
    pk_context *c;
    pk_arena a;
    int x0, y0, x1, y1, tx, ty, tw, th, nc;
    comp comps[MAX_COMPS];
    cod cods[MAX_COMPS];
    qcd qcds[MAX_COMPS];
    uint8_t cod_own[MAX_COMPS], qcd_own[MAX_COMPS];
    int roi[MAX_COMPS];
    int32_t *out[MAX_COMPS];                          /* each component, its own size */
    int cw[MAX_COMPS], ch[MAX_COMPS], cx[MAX_COMPS], cy[MAX_COMPS];
} jpx;

static int u16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int cdiv(int64_t a, int64_t b) { return (int)((a + b - 1) / b); }
static int cshift(int64_t a, int s) { return (int)((a + ((int64_t)1 << s) - 1) >> s); }

/* --- tag trees (B.10.2) ------------------------------------------------------------------------------ */

typedef struct { const uint8_t *p, *end; int ct; uint32_t b; } bits;
static int bit(bits *b) {
    if (!b->ct) { int prev = (int)b->b; b->b = b->p < b->end ? *b->p : 0xFF; if (b->p < b->end) b->p++; b->ct = (prev & 0xFF) == 0xFF ? 7 : 8; }
    return (int)(b->b >> --b->ct & 1);
}
static int nbits(bits *b, int n) { int v = 0; while (n--) v = v << 1 | bit(b); return v; }

static int tree_make(pk_arena *a, tree *t, int w, int h) {
    t->w = w; t->h = h; t->levels = 0;
    if (!w || !h) return 0;
    for (;;) {
        int l = t->levels;
        if (l >= 12) return -1;
        t->lw[l] = w; t->lh[l] = h;
        if (!(t->n[l] = pk_aalloc(a, (size_t)w * (size_t)h * sizeof *t->n[l]))) return -1;
        t->levels++;
        if (w == 1 && h == 1) return 0;
        w = (w + 1) / 2; h = (h + 1) / 2;
    }
}
/* Whether the value at (x, y) is under `under`; when it is, it is known. */
static int tree_ask(bits *b, tree *t, int x, int y, int under, int *value) {
    int low = 0;
    for (int l = t->levels - 1; l >= 0; l--) {
        struct node *n = &t->n[l][(size_t)(y >> l) * (size_t)t->lw[l] + (size_t)(x >> l)];
        if (n->low < low) n->low = low;
        while (n->low < under && !n->known) { if (bit(b)) { n->known = 1; n->v = n->low; } else n->low++; }
        low = n->low;
        if (!n->known) return 0;
    }
    *value = t->n[0][(size_t)y * (size_t)t->w + (size_t)x].v;
    return *value < under;
}

/* --- a tile's parts (B.5 to B.7) ------------------------------------------------------------------------------ */

static int build(jpx *j, tcomp *t, int c, box tile) {
    const comp *k = &j->comps[c];
    t->b = (box){ cdiv(tile.x0, k->dx), cdiv(tile.y0, k->dy), cdiv(tile.x1, k->dx), cdiv(tile.y1, k->dy) };
    t->levels = t->c.levels;
    if (!(t->r = pk_aalloc(&j->a, (size_t)(t->levels + 1) * sizeof *t->r))) return -1;
    for (int r = 0; r <= t->levels; r++) {
        res *s = &t->r[r];
        int nd = t->levels - r;
        s->b = (box){ cshift(t->b.x0, nd), cshift(t->b.y0, nd), cshift(t->b.x1, nd), cshift(t->b.y1, nd) };
        s->ppx = t->c.style & 1 ? t->c.pp[r] & 15 : 15;
        s->ppy = t->c.style & 1 ? t->c.pp[r] >> 4 : 15;
        if (r && (!s->ppx || !s->ppy)) return -1;
        int px0 = s->b.x0 >> s->ppx, py0 = s->b.y0 >> s->ppy;
        s->pw = s->b.x1 > s->b.x0 ? cshift(s->b.x1, s->ppx) - px0 : 0;
        s->ph = s->b.y1 > s->b.y0 ? cshift(s->b.y1, s->ppy) - py0 : 0;
        s->n_bands = r ? 3 : 1;
        for (int q = 0; q < s->n_bands; q++) {
            band *d = &s->bands[q];
            int o = d->orient = r ? q + 1 : 0, nb = r ? nd + 1 : nd, xo = o & 1, yo = o >> 1;          /* 0 LL, 1 HL, 2 LH, 3 HH */
            int64_t hx = nb ? (int64_t)xo << (nb - 1) : 0, hy = nb ? (int64_t)yo << (nb - 1) : 0;
            d->b = (box){ cshift(t->b.x0 - hx, nb), cshift(t->b.y0 - hy, nb), cshift(t->b.x1 - hx, nb), cshift(t->b.y1 - hy, nb) };
            int idx = r ? 3 * (r - 1) + q + 1 : 0, step;
            d->gain = o == 0 ? 0 : o == 3 ? 2 : 1;
            if (t->q.style == 1) { int s0 = t->q.step[0]; d->expn = (s0 >> 11) - (r ? r - 1 : 0); d->mant = s0 & 2047; if (d->expn < 0) d->expn = 0; }
            else { step = idx < t->q.n ? t->q.step[idx] : 0; d->expn = t->q.style ? step >> 11 : step >> 3; d->mant = t->q.style ? step & 2047 : 0; }
            d->numbps = d->expn + t->q.guard - 1;
            size_t np = (size_t)s->pw * (size_t)s->ph;
            if (np > 1 << 22 || !(d->prec = pk_aalloc(&j->a, np * sizeof *d->prec + 1))) return -1;
            int bx = r ? s->ppx - 1 : s->ppx, by = r ? s->ppy - 1 : s->ppy, xcb = t->c.xcb < bx ? t->c.xcb : bx, ycb = t->c.ycb < by ? t->c.ycb : by;
            for (int p = 0; p < (int)np; p++) {
                precinct *e = &d->prec[p];
                int gx = px0 + p % s->pw, gy = py0 + p / s->pw;
                box pb = { gx << bx, gy << by, (int)(((int64_t)gx + 1) << bx > INT_MAX ? INT_MAX : ((int64_t)gx + 1) << bx), (int)(((int64_t)gy + 1) << by > INT_MAX ? INT_MAX : ((int64_t)gy + 1) << by) };
                e->b = (box){ pb.x0 > d->b.x0 ? pb.x0 : d->b.x0, pb.y0 > d->b.y0 ? pb.y0 : d->b.y0, pb.x1 < d->b.x1 ? pb.x1 : d->b.x1, pb.y1 < d->b.y1 ? pb.y1 : d->b.y1 };
                if (e->b.x1 <= e->b.x0 || e->b.y1 <= e->b.y0) continue;
                int cx0 = e->b.x0 >> xcb, cy0 = e->b.y0 >> ycb;
                e->cw = cshift(e->b.x1, xcb) - cx0;
                e->ch = cshift(e->b.y1, ycb) - cy0;
                if ((size_t)e->cw * (size_t)e->ch > 1 << 22 || !(e->blk = pk_aalloc(&j->a, (size_t)e->cw * (size_t)e->ch * sizeof *e->blk)) || tree_make(&j->a, &e->inc, e->cw, e->ch) != 0 || tree_make(&j->a, &e->zero, e->cw, e->ch) != 0) return -1;
                for (int i = 0; i < e->cw * e->ch; i++) {
                    block *b = &e->blk[i];
                    int x = cx0 + i % e->cw, y = cy0 + i / e->cw;
                    b->b = (box){ x << xcb > e->b.x0 ? x << xcb : e->b.x0, y << ycb > e->b.y0 ? y << ycb : e->b.y0, (x + 1) << xcb < e->b.x1 ? (x + 1) << xcb : e->b.x1, (y + 1) << ycb < e->b.y1 ? (y + 1) << ycb : e->b.y1 };
                    b->inc = -1;
                    b->lblock = 3;
                }
            }
            if (!pk_ok(j->c)) return -1;
        }
    }
    return 0;
}

/* --- packets (B.9, B.10) --------------------------------------------------------------------------------------------- */

static int lg(int n) { int l = 0; while (n > 1) { n >>= 1; l++; } return l; }

/* The codes between this pass and where its piece ends. */
static int until_end(const cod *c, int pass) {
    if (c->cbstyle & 4) return 1;                                /* each pass ends */
    if (c->cbstyle & 1) return pass < 10 ? 10 - pass : (pass - 10) % 3 == 0 ? 2 : (pass - 10) % 3 == 1 ? 1 : 1;
    return 1000;
}

static int packet(jpx *j, tcomp *t, int r, int p, int layer, span *s, span *hdr) {
    res *q = &t->r[r];
    if (p >= q->pw * q->ph) return 0;
    if (t->c.style & 2 && s->n >= 6 && s->p[0] == 0xFF && s->p[1] == 0x91) { s->p += 6; s->n -= 6; }
    span *h = hdr->p ? hdr : s;
    if (!h->n) return -1;
    bits b = { h->p, h->p + h->n, 0, 0 };
    struct { block *b; int passes; uint32_t len; } *todo = NULL;
    int n = 0, cap = 0, bad = 0;
    if (bit(&b)) for (int d = 0; d < q->n_bands && !bad; d++) {
        precinct *e = &q->bands[d].prec[p];
        for (int i = 0; i < e->cw * e->ch && !bad; i++) {
            block *k = &e->blk[i];
            int x = i % e->cw, y = i / e->cw, v, in;
            if (k->inc >= 0) in = bit(&b);
            else {
                in = tree_ask(&b, &e->inc, x, y, layer + 1, &v);
                if (in) {
                    k->inc = v;
                    int z = 1;
                    while (!tree_ask(&b, &e->zero, x, y, z, &v)) if (++z > 80 || b.p >= b.end + 1) { bad = 1; break; }
                    k->zero = v;
                }
            }
            if (!in || bad) continue;
            int np = 1;
            if (bit(&b)) { np = 2; if (bit(&b)) { v = nbits(&b, 2); np = 3 + v; if (v == 3) { v = nbits(&b, 5); np = 6 + v; if (v == 31) np = 37 + nbits(&b, 7); } } }
            while (bit(&b)) if (++k->lblock > 32) { bad = 1; break; }
            while (np > 0 && !bad) {
                int m = until_end(&t->c, k->passes), bitsn;
                if (m > np) m = np;
                bitsn = k->lblock + lg(m);
                if (bitsn > 31) { bad = 1; break; }
                if (n == cap) { void *g = pk_realloc(j->c, todo, (size_t)(cap ? cap * 2 : 64) * sizeof *todo); if (!g) { bad = 1; break; } todo = g; cap = cap ? cap * 2 : 64; }
                todo[n].b = k; todo[n].passes = m; todo[n++].len = (uint32_t)nbits(&b, bitsn);
                k->passes += m;
                np -= m;
            }
        }
    }
    if ((b.b & 0xFF) == 0xFF && b.p > h->p && b.p < b.end && b.p[-1] == 0xFF) b.p++;        /* a stuffed bit's byte */
    h->n -= (size_t)(b.p - h->p);
    h->p = b.p;
    if (t->c.style & 4 && h->n >= 2 && h->p[0] == 0xFF && h->p[1] == 0x92) { h->p += 2; h->n -= 2; }
    for (int i = 0; i < n; i++) {
        block *k = todo[i].b;
        uint32_t len = todo[i].len;
        if (len > s->n) { len = (uint32_t)s->n; bad = 1; }
        /* A piece goes on through the layers until it ends; which is by the passes it has. */
        struct cseg *g = k->n_seg ? &k->seg[k->n_seg - 1] : NULL;
        int before = 0;
        for (int z = 0; z < k->n_seg; z++) before += k->seg[z].passes;
        int whole = g ? until_end(&t->c, before - g->passes) : 0;
        if (!g || g->passes >= whole) {
            if (!(k->n_seg & 3)) { struct cseg *m = pk_aalloc(&j->a, (size_t)(k->n_seg + 4) * 2 * sizeof *m); if (!m) { bad = 1; break; } if (k->n_seg) memcpy(m, k->seg, (size_t)k->n_seg * sizeof *m); k->seg = m; }
            g = &k->seg[k->n_seg++];
            memset(g, 0, sizeof *g);
        }
        if (len) {
            uint8_t *m = pk_aalloc(&j->a, (size_t)g->len + len);
            if (!m) { bad = 1; break; }
            if (g->len) memcpy(m, g->p, g->len);
            memcpy(m + g->len, s->p, len);
            g->p = m;
        }
        g->len += len;
        g->passes += todo[i].passes;
        s->p += len;
        s->n -= len;
    }
    pk_free(j->c, todo);
    return bad ? -1 : 0;
}

/* Every packet, in the order the file says (B.12), by whichever of the five. */
typedef struct { int rs, cs, le, re, ce, prog; } poc;

static int packets(jpx *j, tcomp *t, box tile, const poc *o, int n_poc, span *s, span *hdr) {
    int layers = t[0].c.layers;
    /* How many layers of each precinct have been seen: a later progression skips them. */
    size_t total = 0, *at[MAX_COMPS];
    for (int c = 0; c < j->nc; c++) { if (!(at[c] = pk_aalloc(&j->a, (size_t)(t[c].levels + 2) * sizeof(size_t)))) return -1; for (int r = 0; r <= t[c].levels; r++) { at[c][r] = total; total += (size_t)t[c].r[r].pw * (size_t)t[c].r[r].ph; } }
    uint16_t *seen = pk_aalloc(&j->a, (total + 1) * sizeof *seen);
    if (!seen) return -1;
    for (int k = 0; k < n_poc; k++) {
        poc p = o[k];
        int maxr = 0;
        if (p.ce > j->nc || !p.ce) p.ce = j->nc;
        if (p.le > layers) p.le = layers;
        for (int c = 0; c < j->nc; c++) if (t[c].levels + 1 > maxr) maxr = t[c].levels + 1;
        if (p.re > maxr) p.re = maxr;
        #define ONE(c, r, q, l) do { if (!pk_ok(j->c)) return -1; size_t i_ = at[c][r] + (size_t)(q); if (seen[i_] == (l)) { seen[i_]++; if (packet(j, &t[c], r, q, l, s, hdr) != 0) return -1; } if (!s->n && !hdr->n) return 0; } while (0)
        if (p.prog == 0) { for (int l = 0; l < p.le; l++) for (int r = p.rs; r < p.re; r++) for (int c = p.cs; c < p.ce; c++) if (r <= t[c].levels) for (int q = 0; q < t[c].r[r].pw * t[c].r[r].ph; q++) ONE(c, r, q, l); continue; }
        if (p.prog == 1) { for (int r = p.rs; r < p.re; r++) for (int l = 0; l < p.le; l++) for (int c = p.cs; c < p.ce; c++) if (r <= t[c].levels) for (int q = 0; q < t[c].r[r].pw * t[c].r[r].ph; q++) ONE(c, r, q, l); continue; }
        /* By place: the precincts whose corner is at each point, in turn. The points worth
         * stopping at are the finest precincts' corners. */
        int64_t sx = INT_MAX, sy = INT_MAX;
        for (int c = p.cs; c < p.ce; c++) for (int r = p.rs; r < p.re && r <= t[c].levels; r++) {
            int64_t ex = (int64_t)j->comps[c].dx << (t[c].r[r].ppx + t[c].levels - r), ey = (int64_t)j->comps[c].dy << (t[c].r[r].ppy + t[c].levels - r);
            if (ex < sx) sx = ex;
            if (ey < sy) sy = ey;
        }
        int c0 = p.prog == 4 ? p.cs : 0, c1 = p.prog == 4 ? p.ce : 1, r0 = p.prog == 2 ? p.rs : 0, r1 = p.prog == 2 ? p.re : 1;
        for (int oc = c0; oc < c1; oc++) for (int or = r0; or < r1; or++)
            for (int64_t y = tile.y0; y < tile.y1; y += sy - y % sy) for (int64_t x = tile.x0; x < tile.x1; x += sx - x % sx) {
                if (!pk_ok(j->c)) return -1;
                for (int c = p.prog == 4 ? oc : p.cs; c < (p.prog == 4 ? oc + 1 : p.ce); c++) for (int r = p.prog == 2 ? or : p.rs; r < (p.prog == 2 ? or + 1 : p.re); r++) {
                    if (r > t[c].levels) continue;
                    const res *q = &t[c].r[r];
                    int nd = t[c].levels - r;
                    int64_t dx = j->comps[c].dx, dy = j->comps[c].dy;
                    if (!q->pw || !q->ph) continue;
                    if (!(y % (dy << (q->ppy + nd)) == 0 || (y == tile.y0 && ((int64_t)q->b.y0 << nd) % ((int64_t)1 << (q->ppy + nd))))) continue;
                    if (!(x % (dx << (q->ppx + nd)) == 0 || (x == tile.x0 && ((int64_t)q->b.x0 << nd) % ((int64_t)1 << (q->ppx + nd))))) continue;
                    int px = (cshift(cdiv(x, dx), nd) >> q->ppx) - (q->b.x0 >> q->ppx), py = (cshift(cdiv(y, dy), nd) >> q->ppy) - (q->b.y0 >> q->ppy);
                    if (px < 0 || py < 0 || px >= q->pw || py >= q->ph) continue;
                    for (int l = 0; l < p.le; l++) ONE(c, r, py * q->pw + px, l);
                }
            }
        #undef ONE
    }
    return 0;
}

/* --- a block's bits (Annex D) -------------------------------------------------------------------------------------------- */

enum { SIG = 1, VISIT = 2, REFINED = 4, NEG = 8 };

/* How a coefficient's neighbours make its context, by band. */
static int zc(int o, int h, int v, int d) {
    if (o == 1) { int s = h; h = v; v = s; }
    if (o == 3) { int hv = h + v; return d >= 3 ? 8 : d == 2 ? (hv ? 7 : 6) : d == 1 ? (hv >= 2 ? 5 : hv ? 4 : 3) : hv >= 2 ? 2 : hv; }
    return h == 2 ? 8 : h == 1 ? (v ? 7 : d ? 6 : 5) : v == 2 ? 4 : v ? 3 : d >= 2 ? 2 : d;
}
static const uint8_t SC[3][3][2] = { { {13,1},{12,1},{11,1} }, { {10,1},{9,0},{10,0} }, { {11,0},{12,0},{13,0} } };       /* by h and v: context, flip */

typedef struct { pk_mq m; pk_mqcx cx[19]; const uint8_t *raw, *raw_end; uint32_t rb; int rct; int w, h, o, causal; uint8_t *f; uint32_t *v; int raw_on; } coder;

static int rawbit(coder *k) {
    if (!k->rct) { uint32_t prev = k->rb; k->rb = k->raw < k->raw_end ? *k->raw++ : 0xFF; k->rct = prev == 0xFF ? 7 : 8; }
    return (int)(k->rb >> --k->rct & 1);
}
/* The flags have a border of one all round. */
static inline uint8_t *at(coder *k, int x, int y) { return k->f + (size_t)(y + 1) * (size_t)(k->w + 2) + (size_t)(x + 1); }

static void near(coder *k, int x, int y, int *h, int *v, int *d) {
    uint8_t *f = at(k, x, y);
    int s = k->w + 2, below = !(k->causal && (y & 3) == 3);
    *h = (f[-1] & 1) + (f[1] & 1);
    *v = (f[-s] & 1) + (below ? f[s] & 1 : 0);
    *d = (f[-s - 1] & 1) + (f[-s + 1] & 1) + (below ? (f[s - 1] & 1) + (f[s + 1] & 1) : 0);
}
static int sgn(const uint8_t *f) { return *f & SIG ? (*f & NEG ? -1 : 1) : 0; }
static void sign(coder *k, int x, int y, uint32_t one) {
    uint8_t *f = at(k, x, y);
    int s = k->w + 2, below = !(k->causal && (y & 3) == 3), neg;
    if (k->raw_on) neg = rawbit(k);
    else {
        int h = sgn(f - 1) + sgn(f + 1), v = sgn(f - s) + (below ? sgn(f + s) : 0);
        h = h > 1 ? 1 : h < -1 ? -1 : h;
        v = v > 1 ? 1 : v < -1 ? -1 : v;
        const uint8_t *c = SC[h + 1][v + 1];
        neg = pk_mq_bit(&k->m, &k->cx[c[0]]) ^ c[1];
    }
    *f |= (uint8_t)(SIG | (neg ? NEG : 0));
    k->v[(size_t)y * (size_t)k->w + (size_t)x] |= one;
}

static void significance(coder *k, uint32_t one) {
    for (int y0 = 0; y0 < k->h; y0 += 4) for (int x = 0; x < k->w; x++) for (int y = y0; y < y0 + 4 && y < k->h; y++) {
        uint8_t *f = at(k, x, y);
        int h, v, d;
        if (*f & SIG) continue;
        near(k, x, y, &h, &v, &d);
        if (!(h + v + d)) continue;
        if (k->raw_on ? rawbit(k) : pk_mq_bit(&k->m, &k->cx[zc(k->o, h, v, d)])) sign(k, x, y, one);
        *f |= VISIT;
    }
}
static void refinement(coder *k, uint32_t one) {
    for (int y0 = 0; y0 < k->h; y0 += 4) for (int x = 0; x < k->w; x++) for (int y = y0; y < y0 + 4 && y < k->h; y++) {
        uint8_t *f = at(k, x, y);
        if ((*f & (SIG | VISIT)) != SIG) continue;
        int b;
        if (k->raw_on) b = rawbit(k);
        else { int h, v, d, c = 16; if (!(*f & REFINED)) { near(k, x, y, &h, &v, &d); c = h + v + d ? 15 : 14; } b = pk_mq_bit(&k->m, &k->cx[c]); }
        if (b) k->v[(size_t)y * (size_t)k->w + (size_t)x] |= one;
        *f |= REFINED;
    }
}
static void cleanup(coder *k, uint32_t one) {
    for (int y0 = 0; y0 < k->h; y0 += 4) for (int x = 0; x < k->w; x++) {
        int y = y0, h, v, d, first = 0;
        if (y0 + 4 <= k->h) {                                    /* four with nothing about them go as one */
            int quiet = 1;
            for (int i = 0; i < 4 && quiet; i++) { near(k, x, y0 + i, &h, &v, &d); quiet = !(*at(k, x, y0 + i) & (SIG | VISIT)) && !(h + v + d); }
            if (quiet) {
                if (!pk_mq_bit(&k->m, &k->cx[17])) continue;
                int r = pk_mq_bit(&k->m, &k->cx[18]) << 1;
                r |= pk_mq_bit(&k->m, &k->cx[18]);
                y = y0 + r;
                first = 1;
            }
        }
        for (; y < y0 + 4 && y < k->h; y++) {
            uint8_t *f = at(k, x, y);
            if (!first && *f & (SIG | VISIT)) continue;
            if (!first) near(k, x, y, &h, &v, &d);
            if (first || pk_mq_bit(&k->m, &k->cx[zc(k->o, h, v, d)])) sign(k, x, y, one);
            first = 0;
        }
    }
    for (int y = 0; y < k->h; y++) { uint8_t *f = at(k, 0, y); for (int x = 0; x < k->w; x++) f[x] &= (uint8_t)~VISIT; }
}

static void contexts(coder *k) { memset(k->cx, 0, sizeof k->cx); k->cx[0].i = 4; k->cx[17].i = 3; k->cx[18].i = 46; }

/* The block decoded into `v`, magnitudes with half a bit below the last plane read; `f`
 * has the signs. Returns the planes that were not there. */
static int decode(jpx *j, const tcomp *t, const band *bd, block *b, uint32_t *v, uint8_t *f) {
    coder k = { .w = b->b.x1 - b->b.x0, .h = b->b.y1 - b->b.y0, .o = bd->orient, .causal = t->c.cbstyle >> 3 & 1, .f = f, .v = v };
    int planes = bd->numbps - b->zero + t->roi, plane = planes - 1, pass = 2, done = 0;
    memset(f, 0, (size_t)(k.w + 2) * (size_t)(k.h + 2));
    memset(v, 0, (size_t)k.w * (size_t)k.h * sizeof *v);
    if (planes <= 0 || planes > 31) return 0;
    contexts(&k);
    for (int s = 0; s < b->n_seg && plane >= 0; s++) {
        struct cseg *g = &b->seg[s];
        const uint8_t *at = g->p ? g->p : (const uint8_t *)"";
        k.raw_on = (t->c.cbstyle & 1) && done >= 10 && pass != 2;
        if (k.raw_on) { k.raw = at; k.raw_end = at + g->len; k.rct = 0; k.rb = 0; }
        else pk_mq_init(&k.m, at, g->len);
        for (int i = 0; i < g->passes && plane >= 0; i++) {
            uint32_t one = 1u << plane;
            if (!pk_ok(j->c)) return 0;
            if (pass == 0) significance(&k, one); else if (pass == 1) refinement(&k, one); else { cleanup(&k, one); if (t->c.cbstyle & 32) for (int z = 0; z < 4; z++) pk_mq_bit(&k.m, &k.cx[18]); }
            if (t->c.cbstyle & 2) contexts(&k);
            done++;
            if (++pass == 3) { pass = 0; plane--; }
        }
    }
    return plane + 1;
}

/* --- the wavelets (Annex F) -------------------------------------------------------------------------------------------------- */

/* Over `a`, `n` long with four to spare each end, its first at an odd place when `odd`. */
static void extend(float *a, int n) { for (int i = 1; i <= 4; i++) { int p = 2 * (n - 1), l = ((i % p) + p) % p, r = (n - 1 + i) % p; a[-i] = a[l < n ? l : p - l]; a[n - 1 + i] = a[r < n ? r : p - r]; } }
static void extend_i(int32_t *a, int n) { for (int i = 1; i <= 4; i++) { int p = 2 * (n - 1), l = ((i % p) + p) % p, r = (n - 1 + i) % p; a[-i] = a[l < n ? l : p - l]; a[n - 1 + i] = a[r < n ? r : p - r]; } }

static void up97(float *a, int n, int odd) {
    if (n == 1) { if (odd) a[0] *= 0.5f; return; }
    const float A = -1.586134342059924f, B = -0.052980118572961f, G = 0.882911075530934f, D = 0.443506852043971f, K = 1.230174104914001f;
    /* Even places are low: in `a`, those of `odd`'s parity. */
    for (int i = 0; i < n; i++) a[i] *= ((i ^ odd) & 1) ? 1 / K : K;
    extend(a, n);
    #define STEP(from, to, par, c) for (int i = from; i < to; i++) if (((i + 8) ^ odd ^ (par)) % 2 == 0) a[i] -= (c) * (a[i - 1] + a[i + 1])
    STEP(-3, n + 3, 0, D);
    STEP(-2, n + 2, 1, G);
    STEP(-1, n + 1, 0, B);
    STEP(0, n, 1, A);
    #undef STEP
}
static void up53(int32_t *a, int n, int odd) {
    if (n == 1) { if (odd) a[0] /= 2; return; }
    extend_i(a, n);
    for (int i = -1; i < n + 1; i++) if (((i + 8) ^ odd) % 2 == 0) a[i] -= (a[i - 1] + a[i + 1] + 2) >> 2;
    for (int i = 0; i < n; i++) if (((i + 8) ^ odd) % 2) a[i] += (a[i - 1] + a[i + 1]) >> 1;
}

static int inverse(jpx *j, tcomp *t) {
    int W = t->b.x1 - t->b.x0, H = t->b.y1 - t->b.y0, n = W > H ? W : H;
    void *tmp = pk_malloc(j->c, ((size_t)n + 16) * sizeof(float));
    if (!tmp) return -1;
    float *f = (float *)tmp + 8;
    int32_t *q = (int32_t *)tmp + 8;
    for (int r = 1; r <= t->levels; r++) {
        box b = t->r[r].b;
        int w = b.x1 - b.x0, h = b.y1 - b.y0, lw = t->r[r - 1].b.x1 - t->r[r - 1].b.x0, lh = t->r[r - 1].b.y1 - t->r[r - 1].b.y0;
        if (!pk_ok(j->c)) { pk_free(j->c, tmp); return -1; }
        #define PASS(A, buf, up, len, low, odd, idx) do { \
            for (int i = 0, l = 0, g = low; i < len; i++) { int k_ = ((i ^ (odd)) & 1) ? g++ : l++; buf[i] = A[idx(k_)]; } \
            up(buf, len, odd); \
            for (int i = 0; i < len; i++) A[idx(i)] = buf[i]; } while (0)
        for (int y = 0; y < h && w; y++) {
            #define AT(k) ((size_t)y * (size_t)W + (size_t)(k))
            if (t->c.wavelet) PASS(t->i, q, up53, w, lw, b.x0 & 1, AT); else PASS(t->f, f, up97, w, lw, b.x0 & 1, AT);
            #undef AT
        }
        for (int x = 0; x < w && h; x++) {
            #define AT(k) ((size_t)(k) * (size_t)W + (size_t)x)
            if (t->c.wavelet) PASS(t->i, q, up53, h, lh, b.y0 & 1, AT); else PASS(t->f, f, up97, h, lh, b.y0 & 1, AT);
            #undef AT
        }
        #undef PASS
    }
    pk_free(j->c, tmp);
    return 0;
}

/* --- a tile ----------------------------------------------------------------------------------------------------------------------- */

static int place(jpx *j, tcomp *t, int c) {
    int W = t->b.x1 - t->b.x0, H = t->b.y1 - t->b.y0;
    size_t n = (size_t)W * (size_t)H;
    if (n > j->c->lim.max_pixels) { pk_fail(j->c, PK_E_MEMORY); return -1; }
    if (t->c.wavelet) t->i = pk_aalloc(&j->a, n * 4 + 4); else t->f = pk_aalloc(&j->a, n * 4 + 4);
    uint32_t *v = pk_malloc(j->c, 4096 * 4);
    uint8_t *fl = pk_malloc(j->c, 4096 * 2 + 4096);
    if (!(t->i || t->f) || !v || !fl) { pk_free(j->c, v); pk_free(j->c, fl); return -1; }
    for (int r = 0; r <= t->levels; r++) for (int d = 0; d < t->r[r].n_bands; d++) {
        const band *bd = &t->r[r].bands[d];
        /* The band's corner in the picture being put together: the low parts first. */
        int ox = bd->orient & 1 ? t->r[r - 1].b.x1 - t->r[r - 1].b.x0 : 0, oy = bd->orient & 2 ? t->r[r - 1].b.y1 - t->r[r - 1].b.y0 : 0;
        int rb = j->comps[c].prec + bd->gain, e = rb - bd->expn;
        double step = 1.0 + bd->mant / 2048.0;
        for (; e > 0; e--) step *= 2;
        for (; e < 0; e++) step /= 2;
        for (int p = 0; p < t->r[r].pw * t->r[r].ph; p++) for (int i = 0; i < bd->prec[p].cw * bd->prec[p].ch; i++) {
            block *b = &bd->prec[p].blk[i];
            int w = b->b.x1 - b->b.x0, h = b->b.y1 - b->b.y0;
            if (!b->n_seg || w <= 0 || h <= 0 || w * h > 4096) continue;
            int left = decode(j, t, bd, b, v, fl);
            if (j->c->err) { pk_free(j->c, v); pk_free(j->c, fl); return -1; }
            for (int y = 0; y < h; y++) {
                size_t o = (size_t)(b->b.y0 - bd->b.y0 + oy + y) * (size_t)W + (size_t)(b->b.x0 - bd->b.x0 + ox);
                for (int x = 0; x < w; x++) {
                    uint32_t m = v[(size_t)y * (size_t)w + (size_t)x];
                    int neg = fl[(size_t)(y + 1) * (size_t)(w + 2) + (size_t)(x + 1)] & NEG, lost = left;
                    if (!m) continue;
                    if (t->roi && m >= 1u << t->roi) { m >>= t->roi; lost = left > t->roi ? left - t->roi : 0; }
                    if (t->c.wavelet) t->i[o + (size_t)x] = neg ? -(int32_t)m : (int32_t)m;
                    else { double q = ((double)m + (lost ? (double)(1u << (lost - 1)) : 0.5)) * step; t->f[o + (size_t)x] = (float)(neg ? -q : q); }
                }
            }
        }
    }
    pk_free(j->c, v);
    pk_free(j->c, fl);
    return inverse(j, t);
}

static int params_cod(const uint8_t *p, size_t n, cod *c, int comp_) {
    size_t at = comp_ ? 0 : 4;
    if (!comp_) { if (n < 10) return -1; c->style = p[0]; c->prog = p[1]; c->layers = u16(p + 2); c->mct = p[4]; at = 5; if (!c->layers) return -1; }
    if (n < at + 5) return -1;
    c->levels = p[at]; c->xcb = (p[at + 1] & 15) + 2; c->ycb = (p[at + 2] & 15) + 2; c->cbstyle = p[at + 3]; c->wavelet = p[at + 4];
    if (c->levels > 32 || c->xcb > 10 || c->ycb > 10 || c->xcb + c->ycb > 12 || c->wavelet > 1) return -1;
    if (c->style & 1) { if (n < at + 5 + (size_t)c->levels + 1) return -1; memcpy(c->pp, p + at + 5, (size_t)c->levels + 1); }
    return 0;
}
static int params_qcd(const uint8_t *p, size_t n, qcd *q) {
    if (n < 1) return -1;
    q->style = p[0] & 31; q->guard = p[0] >> 5; q->n = 0;
    if (q->style > 2) return -1;
    if (!q->style) for (size_t i = 1; i < n && q->n < 3 * MAX_RES + 1; i++) q->step[q->n++] = p[i];
    else for (size_t i = 1; i + 1 < n && q->n < 3 * MAX_RES + 1; i += 2) q->step[q->n++] = (uint16_t)u16(p + i);
    return q->n ? 0 : -1;
}
static int params_poc(const jpx *j, const uint8_t *p, size_t n, poc *o, int have) {
    size_t cs = j->nc > 256 ? 2 : 1, one = 5 + 2 * cs;
    for (size_t at = 0; at + one <= n && have < 32; at += one) {
        const uint8_t *q = p + at;
        int ce = cs == 2 ? u16(q + 6) : q[5 + 0];
        o[have++] = (poc){ q[0], cs == 2 ? u16(q + 1) : q[1], u16(q + 1 + cs), q[3 + cs], cs == 2 ? ce : q[5], q[one - 1] };
    }
    return have;
}

typedef struct { pk_buf data, ppt; cod cods[MAX_COMPS]; qcd qcds[MAX_COMPS]; int roi[MAX_COMPS]; uint8_t cod_own[MAX_COMPS], qcd_own[MAX_COMPS]; poc pocs[32]; int n_poc, begun; } tilepart;

static int tile(jpx *j, int index, tilepart *tp, const poc *mp, int n_mp) {
    int across = cdiv((int64_t)j->x1 - j->tx, j->tw), p = index % across, q = index / across;
    int64_t a0 = (int64_t)j->tx + (int64_t)p * j->tw, b0 = (int64_t)j->ty + (int64_t)q * j->th;
    box b = { (int)(a0 > j->x0 ? a0 : j->x0), (int)(b0 > j->y0 ? b0 : j->y0), (int)(a0 + j->tw < j->x1 ? a0 + j->tw : j->x1), (int)(b0 + j->th < j->y1 ? b0 + j->th : j->y1) };
    if (b.x1 <= b.x0 || b.y1 <= b.y0) return 0;
    pk_arena keep = j->a;
    j->a.blocks = NULL;
    tcomp *t = pk_aalloc(&j->a, (size_t)j->nc * sizeof *t);
    int rc = t ? 0 : -1;
    for (int c = 0; c < j->nc && !rc; c++) { t[c].c = tp->cods[c]; t[c].q = tp->qcds[c]; t[c].roi = tp->roi[c]; rc = build(j, &t[c], c, b); }
    if (!rc) {
        span s = { tp->data.p, tp->data.n }, h = { tp->ppt.p, tp->ppt.n };
        poc all = { 0, 0, t[0].c.layers, 33, j->nc, t[0].c.prog };
        const poc *o = tp->n_poc ? tp->pocs : n_mp ? mp : &all;
        packets(j, t, b, o, tp->n_poc ? tp->n_poc : n_mp ? n_mp : 1, &s, &h);      /* cut short, what came is shown */
        for (int c = 0; c < j->nc && !rc; c++) rc = place(j, &t[c], c);
    }
    if (!rc && t[0].c.mct && j->nc >= 3) {
        size_t n = (size_t)(t[0].b.x1 - t[0].b.x0) * (size_t)(t[0].b.y1 - t[0].b.y0);
        int same = 1;
        for (int c = 1; c < 3; c++) same &= t[c].b.x1 - t[c].b.x0 == t[0].b.x1 - t[0].b.x0 && t[c].b.y1 - t[c].b.y0 == t[0].b.y1 - t[0].b.y0 && t[c].c.wavelet == t[0].c.wavelet;
        if (same && t[0].c.wavelet) for (size_t i = 0; i < n; i++) { int32_t y = t[0].i[i], u = t[1].i[i], v = t[2].i[i], g = y - ((u + v) >> 2); t[0].i[i] = v + g; t[1].i[i] = g; t[2].i[i] = u + g; }
        else if (same) for (size_t i = 0; i < n; i++) { float y = t[0].f[i], u = t[1].f[i], v = t[2].f[i]; t[0].f[i] = y + 1.402f * v; t[1].f[i] = y - 0.344136f * u - 0.714136f * v; t[2].f[i] = y + 1.772f * u; }
    }
    for (int c = 0; c < j->nc && !rc; c++) {
        int w = t[c].b.x1 - t[c].b.x0, h = t[c].b.y1 - t[c].b.y0, dc = j->comps[c].sgnd ? 0 : 1 << (j->comps[c].prec - 1), lo = j->comps[c].sgnd ? -(1 << (j->comps[c].prec - 1)) : 0, hi = lo + (int)((1ll << j->comps[c].prec) - 1);
        for (int y = 0; y < h; y++) {
            int32_t *o = j->out[c] + (size_t)(t[c].b.y0 - j->cy[c] + y) * (size_t)j->cw[c] + (size_t)(t[c].b.x0 - j->cx[c]);
            for (int x = 0; x < w; x++) {
                size_t i = (size_t)y * (size_t)w + (size_t)x;
                double v = t[c].c.wavelet ? t[c].i[i] : pk_floor((double)t[c].f[i] + 0.5);
                v += dc;
                o[x] = v < lo ? lo : v > hi ? hi : (int32_t)v;
            }
        }
    }
    pk_arena_drop(&j->a);
    j->a = keep;
    return rc;
}

/* --- the codestream (Annex A) ---------------------------------------------------------------------------------------------------------- */

static int stream(jpx *j, const uint8_t *p, size_t n) {
    size_t at = 2;
    poc mp[32];
    int n_mp = 0, tiles = 0, rc = -1;
    tilepart *tp = NULL;
    if (n < 4 || p[0] != 0xFF || p[1] != 0x4F) return -1;
    while (n - at >= 4 && pk_ok(j->c)) {
        int m = u16(p + at);
        if (m == 0xFFD9) break;
        size_t len = (size_t)u16(p + at + 2);
        if (len < 2 || len > n - at - 2) break;
        const uint8_t *b = p + at + 4;
        size_t bn = len - 2;
        if (m == 0xFF51) {                                       /* SIZ */
            if (bn < 36 || j->nc) goto out;                      /* a second one, too */
            uint32_t v[8];
            for (int i = 0; i < 8; i++) { v[i] = u32(b + 2 + 4 * i); if (v[i] > INT_MAX / 2) { if (i == 4 || i == 5) v[i] = INT_MAX / 2; else return -1; } }
            j->x1 = (int)v[0]; j->y1 = (int)v[1]; j->x0 = (int)v[2]; j->y0 = (int)v[3]; j->tw = (int)v[4]; j->th = (int)v[5]; j->tx = (int)v[6]; j->ty = (int)v[7];
            j->nc = u16(b + 34);
            if (j->nc < 1 || j->nc > MAX_COMPS || bn < 36 + 3 * (size_t)j->nc || j->x1 <= j->x0 || j->y1 <= j->y0 || !j->tw || !j->th || j->tx > j->x0 || j->ty > j->y0 ||
                (int64_t)j->tx + j->tw <= j->x0 || (int64_t)j->ty + j->th <= j->y0) { j->nc = 0; return -1; }
            if ((size_t)(j->x1 - j->x0) > j->c->lim.max_pixels / (size_t)(j->y1 - j->y0)) { pk_fail(j->c, PK_E_MEMORY); return -1; }
            for (int c = 0; c < j->nc; c++) {
                const uint8_t *q = b + 36 + 3 * c;
                j->comps[c] = (comp){ (q[0] & 127) + 1, q[0] >> 7, q[1], q[2] };
                if (!q[1] || !q[2] || j->comps[c].prec > 24) { j->nc = 0; return -1; }
                j->cx[c] = cdiv(j->x0, q[1]); j->cy[c] = cdiv(j->y0, q[2]);
                j->cw[c] = cdiv(j->x1, q[1]) - j->cx[c]; j->ch[c] = cdiv(j->y1, q[2]) - j->cy[c];
                if (j->cw[c] < 1 || j->ch[c] < 1 || !(j->out[c] = pk_calloc(j->c, (size_t)j->cw[c] * (size_t)j->ch[c], 4))) { j->nc = c + 1; return -1; }
            }
            int64_t t = (int64_t)cdiv((int64_t)j->x1 - j->tx, j->tw) * cdiv((int64_t)j->y1 - j->ty, j->th);
            if (t > 65535) return -1;
            tiles = (int)t;
            if (!(tp = pk_calloc(j->c, (size_t)tiles, sizeof *tp))) return -1;
        } else if (!j->nc) return -1;
        else if (m == 0xFF52) { cod c = { 0 }; if (params_cod(b, bn, &c, 0) != 0) goto out; for (int i = 0; i < j->nc; i++) if (!j->cod_own[i]) j->cods[i] = c; else { j->cods[i].prog = c.prog; j->cods[i].layers = c.layers; j->cods[i].mct = c.mct; } }
        else if (m == 0xFF53 && bn >= 2) { int c = b[0]; if (c < j->nc) { cod k = j->cods[c]; k.style = (k.style & 6) | (b[1] & 1); if (params_cod(b + 2, bn - 2, &k, 1) != 0) goto out; j->cods[c] = k; j->cod_own[c] = 1; } }
        else if (m == 0xFF5C) { qcd q; if (params_qcd(b, bn, &q) != 0) goto out; for (int i = 0; i < j->nc; i++) if (!j->qcd_own[i]) j->qcds[i] = q; }
        else if (m == 0xFF5D && bn >= 2) { int c = b[0]; if (c < j->nc) { if (params_qcd(b + 1, bn - 1, &j->qcds[c]) != 0) goto out; j->qcd_own[c] = 1; } }
        else if (m == 0xFF5E && bn >= 3) { if (b[0] < j->nc && b[2] < 32) j->roi[b[0]] = b[2]; }
        else if (m == 0xFF5F) n_mp = params_poc(j, b, bn, mp, n_mp);
        else if (m == 0xFF90) {                                  /* SOT */
            if (bn < 8) break;
            int idx = u16(b);
            size_t psot = u32(b + 2), end = psot ? at + psot : n;
            if (end > n || end < at + 12) end = n;
            if (idx >= tiles) { at = end; continue; }
            tilepart *t = &tp[idx];
            if (!t->begun) { memcpy(t->cods, j->cods, sizeof t->cods); memcpy(t->qcds, j->qcds, sizeof t->qcds); memcpy(t->roi, j->roi, sizeof t->roi); t->begun = 1; }
            at += 12;
            while (end - at >= 4 && u16(p + at) != 0xFF93) {
                int k = u16(p + at);
                size_t l = (size_t)u16(p + at + 2);
                if (l < 2 || l > end - at - 2) { at = end; break; }
                const uint8_t *d = p + at + 4;
                size_t dn = l - 2;
                if (k == 0xFF52) { cod c = { 0 }; if (params_cod(d, dn, &c, 0) == 0) for (int i = 0; i < j->nc; i++) if (!t->cod_own[i]) t->cods[i] = c; }
                else if (k == 0xFF53 && dn >= 2 && d[0] < j->nc) { cod c = t->cods[d[0]]; c.style = (c.style & 6) | (d[1] & 1); if (params_cod(d + 2, dn - 2, &c, 1) == 0) { t->cods[d[0]] = c; t->cod_own[d[0]] = 1; } }
                else if (k == 0xFF5C) { qcd q; if (params_qcd(d, dn, &q) == 0) for (int i = 0; i < j->nc; i++) if (!t->qcd_own[i]) t->qcds[i] = q; }
                else if (k == 0xFF5D && dn >= 2 && d[0] < j->nc) { if (params_qcd(d + 1, dn - 1, &t->qcds[d[0]]) == 0) t->qcd_own[d[0]] = 1; }
                else if (k == 0xFF5E && dn >= 3 && d[0] < j->nc && d[2] < 32) t->roi[d[0]] = d[2];
                else if (k == 0xFF5F) t->n_poc = params_poc(j, d, dn, t->pocs, t->n_poc);
                else if (k == 0xFF61 && dn > 1) pk_buf_add(j->c, &t->ppt, d + 1, dn - 1);
                at += 2 + l;
            }
            if (end - at > 2) pk_buf_add(j->c, &t->data, p + at + 2, end - at - 2);
            at = end;
            continue;
        }
        at += 2 + len;
    }
    for (int i = 0; i < tiles && pk_ok(j->c); i++) if (tp[i].begun && tp[i].cods[0].layers && tp[i].qcds[0].n && tile(j, i, &tp[i], mp, n_mp) == 0) rc = 0;
out:
    for (int i = 0; tp && i < tiles; i++) { pk_buf_drop(j->c, &tp[i].data); pk_buf_drop(j->c, &tp[i].ppt); }
    pk_free(j->c, tp);
    return rc;
}

/* --- the file around it (Annex I) ------------------------------------------------------------------------------------------------------------ */

int pk_jpx(pk_context *c, const uint8_t *in, size_t n, pk_buf *out, pk_imginfo *info) {
    jpx j = { .c = c, .a = { c, NULL } };
    const uint8_t *cs = in, *pal = NULL, *cmap = NULL, *cdef = NULL;
    size_t csn = n, paln = 0, cmapn = 0, cdefn = 0;
    int enumcs = 0, rc;
    if (n >= 12 && memcmp(in, "\0\0\0\x0CjP  ", 8) == 0) {
        cs = NULL;
        const uint8_t *p = in, *end = in + n, *up = NULL;
        while (end - p >= 8) {
            uint64_t len = u32(p);
            size_t h = 8;
            const uint8_t *t = p + 4;
            if (len == 1 && end - p >= 16) { len = (uint64_t)u32(p + 8) << 32 | u32(p + 12); h = 16; }
            if (!len || len > (uint64_t)(end - p)) len = (uint64_t)(end - p);
            if (len < h) break;
            const uint8_t *b = p + h;
            size_t bn = (size_t)len - h;
            if (memcmp(t, "jp2c", 4) == 0) { cs = b; csn = bn; break; }
            if (memcmp(t, "jp2h", 4) == 0 && !up) { up = p + len; p = b; end = up; continue; }
            if (memcmp(t, "pclr", 4) == 0) { pal = b; paln = bn; }
            else if (memcmp(t, "cmap", 4) == 0) { cmap = b; cmapn = bn; }
            else if (memcmp(t, "cdef", 4) == 0) { cdef = b; cdefn = bn; }
            else if (memcmp(t, "colr", 4) == 0 && bn >= 7 && b[0] == 1 && !enumcs) enumcs = (int)(u32(b + 3) & 0xFFFF);
            p += len;
            if (up && end - p < 8) { p = up; end = in + n; up = in + n; }
        }
        if (!cs) return -1;
    }
    rc = stream(&j, cs, csn);
    int w = j.x1 - j.x0, h = j.y1 - j.y0, chans = j.nc, alpha = -1, order[MAX_COMPS];
    if (rc == 0) {
        struct { int comp, col; } ch[MAX_COMPS];
        int ne = 0, npc = 0;
        for (int i = 0; i < chans; i++) ch[i].comp = i, ch[i].col = -1;
        if (pal && paln >= 3 && cmap) {
            ne = u16(pal); npc = pal[2];
            if (ne < 1 || ne > 1024 || npc < 1 || npc > MAX_COMPS || paln < 3 + (size_t)npc + (size_t)ne * (size_t)npc) ne = npc = 0;
            for (int i = 0; i < npc; i++) if ((pal[3 + i] & 127) > 7) ne = npc = 0;
            if (npc) for (chans = 0; chans < MAX_COMPS && (size_t)chans * 4 + 4 <= cmapn; chans++) {
                const uint8_t *q = cmap + 4 * chans;
                ch[chans].comp = u16(q) < j.nc ? u16(q) : 0;
                ch[chans].col = q[2] == 1 && q[3] < npc ? q[3] : -1;
            }
        }
        for (int i = 0; i < chans; i++) order[i] = i;
        if (cdef && cdefn >= 2) for (int i = 0; i < u16(cdef) && (size_t)i * 6 + 8 <= cdefn; i++) {
            int k = u16(cdef + 2 + 6 * i), type = u16(cdef + 4 + 6 * i), as = u16(cdef + 6 + 6 * i);
            if (k >= chans) continue;
            if (type == 1 && as == 0) alpha = k; else if (type == 0 && as >= 1 && as <= chans) order[as - 1] = k;
        }
        int color = alpha >= 0 ? chans - 1 : chans;
        if (color == 2) color = 1;
        if (color > 4) color = 4;
        uint8_t *row = pk_malloc(c, (size_t)w * (size_t)(color ? color : 1));
        uint8_t *al = alpha >= 0 && info ? pk_malloc(c, (size_t)w * (size_t)h) : NULL;
        if (!row || !color) rc = -1;
        for (int y = 0; y < h && !rc; y++) {
            for (int k = 0; k < (al ? color + 1 : color); k++) {
                int q = k == color ? alpha : order[k], cc = ch[q].comp, col = ch[q].col, pr = j.comps[cc].prec, off = j.comps[cc].sgnd ? 1 << (pr - 1) : 0;
                int sy = (int)((int64_t)y * j.ch[cc] / h);
                const int32_t *r = j.out[cc] + (size_t)sy * (size_t)j.cw[cc];
                uint8_t *o = k == color ? al + (size_t)y * (size_t)w : row + k;
                int step = k == color ? 1 : color;
                for (int x = 0; x < w; x++, o += step) {
                    int v = r[j.cw[cc] == w ? x : (int)((int64_t)x * j.cw[cc] / w)] + off;
                    if (col >= 0) v = pal[3 + npc + (size_t)(v < 0 ? 0 : v >= ne ? ne - 1 : v) * (size_t)npc + (size_t)col];
                    else if (pr > 8) v >>= pr - 8;
                    else if (pr < 8) v = v * 255 / ((1 << pr) - 1);
                    *o = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
                }
            }
            if (enumcs == 18 && color == 3) for (int x = 0; x < w; x++) {          /* sYCC */
                double Y = row[3 * x], cb = row[3 * x + 1] - 128.0, cr = row[3 * x + 2] - 128.0, v[3] = { Y + 1.402 * cr, Y - 0.344136 * cb - 0.714136 * cr, Y + 1.772 * cb };
                for (int k = 0; k < 3; k++) row[3 * x + k] = (uint8_t)pk_clamp(v[k] + 0.5, 0, 255);
            }
            if (pk_buf_add(c, out, row, (size_t)w * (size_t)color) != 0) rc = -1;
        }
        pk_free(c, row);
        if (info && !rc) { info->w = w; info->h = h; info->n = color; info->bpc = 8; info->jpx = 1; info->alpha = al; } else pk_free(c, al);
    }
    for (int i = 0; i < MAX_COMPS; i++) pk_free(c, j.out[i]);        /* all there are: a bad header stops among them */
    pk_arena_drop(&j.a);
    return rc;
}
