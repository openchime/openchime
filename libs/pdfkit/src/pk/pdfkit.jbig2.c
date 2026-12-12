/*
 * JBIG2 (ITU-T T.88) as a PDF carries it: segments with no file header, one page. Generic
 * regions, their refinement, symbols and the text made of them, patterns and halftones,
 * by the arithmetic coder, by Huffman codes and by fax lines. Comes out a bit a pixel,
 * 0 for black, as a PDF's image has it.
 */
#include "pk/pdfkit.priv.h"
#include "pk/pdfkit.mq.h"

#include <stdlib.h>

#define MAX_SYMS (1 << 20)
#define OOB INT_MAX
#define FAR (1 << 28)                                          /* past any size or place that is let be: what is read is held to it, so sums of two fit */

typedef struct { int w, h; uint8_t *px; } bitmap;                /* a byte a pixel: 1 black */
typedef struct { int32_t low; int pre, rng; int kind; } hline;      /* kind 0, 1 the lower range, 2 the upper, 3 out of band */
typedef struct { hline *v; int n; uint32_t first[34]; int at[34], *order; } htable;      /* by length: the first code, and where its lines begin in `order` */
typedef struct seg { struct seg *next; uint32_t num; int type; bitmap *syms; int n_syms; htable *table; pk_mqcx *gb, *gr; } seg;                             /* gb, gr: how far its coding had learned, kept for the next dictionary */

typedef struct {
    pk_context *c;
    pk_arena a;
    seg *segs;
    bitmap page;
    int have_page, broken;
    const htable *std[16];
    uint8_t def;
} jb;

static int fail(jb *j) { j->broken = 1; return -1; }

static int make(jb *j, bitmap *b, int w, int h, int v) {
    b->w = w; b->h = h; b->px = NULL;
    if (w < 0 || h < 0 || (h && (size_t)w > j->c->lim.max_pixels / (size_t)h)) { pk_fail(j->c, PK_E_MEMORY); return fail(j); }
    if (!w || !h) return 0;
    if (!(b->px = pk_aalloc(&j->a, (size_t)w * (size_t)h))) return fail(j);
    if (v) memset(b->px, 1, (size_t)w * (size_t)h);
    return 0;
}
static inline int get(const bitmap *b, int x, int y) { return (unsigned)x < (unsigned)b->w && (unsigned)y < (unsigned)b->h ? b->px[(size_t)y * (size_t)b->w + (size_t)x] : 0; }

static void put(bitmap *d, const bitmap *s, int x, int y, int op) {
    if (!s->px || !d->px || x >= d->w || y >= d->h || (int64_t)x + s->w <= 0 || (int64_t)y + s->h <= 0) return;
    const int x0 = x < 0 ? -x : 0, x1 = (int64_t)d->w - x < s->w ? d->w - x : s->w;
    for (int r = y < 0 ? -y : 0; r < s->h && y + r < d->h; r++) {
        int dy = y + r;
        uint8_t *o = d->px + (size_t)dy * (size_t)d->w;
        const uint8_t *i = s->px + (size_t)r * (size_t)s->w;
        for (int k = x0; k < x1; k++) {
            uint8_t v = i[k], *t = &o[x + k];
            *t = op == 0 ? *t | v : op == 1 ? *t & v : op == 2 ? *t ^ v : op == 3 ? !(*t ^ v) : v;
        }
    }
}

/* --- integers by the arithmetic coder (Annex A) ------------------------------------------------------- */

typedef struct { pk_mqcx cx[512]; } icx;
static int aint(pk_mq *m, icx *t) {
    static const struct { int bits, base; } R[6] = { {2,0},{4,4},{6,20},{8,84},{12,340},{32,4436} };
    int prev = 1, s, k = 0;
    #define BIT() ({ int b_ = pk_mq_bit(m, &t->cx[prev]); prev = prev < 256 ? prev << 1 | b_ : (((prev << 1 | b_) & 511) | 256); b_; })
    s = BIT();
    while (k < 5 && BIT()) k++;
    int64_t v = 0;
    for (int i = 0; i < R[k].bits; i++) v = v << 1 | BIT();
    #undef BIT
    v += R[k].base;
    if (s && !v) return OOB;
    if (v > FAR) v = FAR;
    return (int)(s ? -v : v);
}
static int aid(pk_mq *m, pk_mqcx *cx, int len) {
    uint32_t prev = 1;
    for (int i = 0; i < len; i++) prev = prev << 1 | (uint32_t)pk_mq_bit(m, &cx[prev]);
    return (int)(prev - (1u << len));
}

/* --- Huffman (Annex B) ------------------------------------------------------------------------------------ */

typedef struct { const uint8_t *p; size_t n, bit; } bits;
static uint32_t take(bits *b, int k) { uint32_t v = 0; for (int i = 0; i < k; i++, b->bit++) v = v << 1 | (b->bit / 8 < b->n ? b->p[b->bit / 8] >> (7 - b->bit % 8) & 1 : 0); return v; }
static void align(bits *b) { b->bit = (b->bit + 7) & ~(size_t)7; }

static htable *table_of(jb *j, int n) {
    htable *t = pk_aalloc(&j->a, sizeof *t);
    if (t) { t->v = pk_aalloc(&j->a, (size_t)(n + 1) * sizeof *t->v); t->order = pk_aalloc(&j->a, (size_t)(n + 1) * sizeof *t->order); }
    if (!t || !t->v || !t->order) { fail(j); return NULL; }
    return t;
}
/* Codes handed out by length, then by place (B.3). */
static void assign(htable *t) {
    int count[34] = { 0 }, put_at[34];
    for (int i = 0; i < t->n; i++) if (t->v[i].pre > 0 && t->v[i].pre <= 32) count[t->v[i].pre]++;
    uint32_t first = 0;
    int at = 0;
    for (int l = 1; l <= 32; l++) {
        first = (first + (l > 1 ? (uint32_t)count[l - 1] : 0)) << 1;
        t->first[l] = first;
        t->at[l] = put_at[l] = at;
        at += count[l];
    }
    t->at[33] = at;
    for (int i = 0; i < t->n; i++) if (t->v[i].pre > 0 && t->v[i].pre <= 32) t->order[put_at[t->v[i].pre]++] = i;
}
static int huff(bits *b, const htable *t) {
    uint32_t v = 0;
    for (int l = 1; l <= 32; l++) {
        v = v << 1 | take(b, 1);
        if (v >= t->first[l] && v - t->first[l] < (uint32_t)(t->at[l + 1] - t->at[l])) {
            const hline *h = &t->v[t->order[t->at[l] + (int)(v - t->first[l])]];
            if (h->kind == 3) return OOB;
            uint32_t off = take(b, h->rng);
            int64_t r = h->kind == 1 ? (int64_t)h->low - off : (int64_t)h->low + off;
            return r > FAR ? FAR : r < -FAR ? -FAR : (int)r;
        }
        if (b->bit > b->n * 8 + 64) break;
    }
    return OOB;
}
/* The fifteen of Annex B.5: low, prefix length, range length, kind. */
static const int16_t STD[][4] = {
    {0,1,4,0},{16,2,8,0},{272,3,16,0},{0,0,0,9}, /* A, its upper range below */
    {0,1,0,0},{1,2,0,0},{2,3,0,0},{3,4,3,0},{11,5,6,0},{75,6,32,2},{0,6,0,3},{0,0,0,9},
    {-256,8,8,0},{0,1,0,0},{1,2,0,0},{2,3,0,0},{3,4,3,0},{11,5,6,0},{-257,8,32,1},{75,7,32,2},{0,6,0,3},{0,0,0,9},
    {1,1,0,0},{2,2,0,0},{3,3,0,0},{4,4,3,0},{12,5,6,0},{76,5,32,2},{0,0,0,9},
    {-255,7,8,0},{1,1,0,0},{2,2,0,0},{3,3,0,0},{4,4,3,0},{12,5,6,0},{-256,7,32,1},{76,6,32,2},{0,0,0,9},
    {-2048,5,10,0},{-1024,4,9,0},{-512,4,8,0},{-256,4,7,0},{-128,5,6,0},{-64,5,5,0},{-32,4,5,0},{0,2,7,0},{128,3,7,0},{256,3,8,0},{512,4,9,0},{1024,4,10,0},{-2049,6,32,1},{2048,6,32,2},{0,0,0,9},
    {-1024,4,9,0},{-512,3,8,0},{-256,4,7,0},{-128,5,6,0},{-64,5,5,0},{-32,4,5,0},{0,4,5,0},{32,5,5,0},{64,5,6,0},{128,4,7,0},{256,3,8,0},{512,3,9,0},{1024,3,10,0},{-1025,5,32,1},{2048,5,32,2},{0,0,0,9},
    {-15,8,3,0},{-7,9,1,0},{-5,8,1,0},{-3,9,0,0},{-2,7,0,0},{-1,4,0,0},{0,2,1,0},{2,5,0,0},{3,6,0,0},{4,3,4,0},{20,6,1,0},{22,4,4,0},{38,4,5,0},{70,5,6,0},{134,5,7,0},{262,6,7,0},{390,7,8,0},{646,6,10,0},{-16,9,32,1},{1670,9,32,2},{0,2,0,3},{0,0,0,9},
    {-31,8,4,0},{-15,9,2,0},{-11,8,2,0},{-7,9,1,0},{-5,7,1,0},{-3,4,1,0},{-1,3,1,0},{1,3,1,0},{3,5,1,0},{5,6,1,0},{7,3,5,0},{39,6,2,0},{43,4,5,0},{75,4,6,0},{139,5,7,0},{267,5,8,0},{523,6,8,0},{779,7,9,0},{1291,6,11,0},{-32,9,32,1},{3339,9,32,2},{0,2,0,3},{0,0,0,9},
    {-21,7,4,0},{-5,8,0,0},{-4,7,0,0},{-3,5,0,0},{-2,2,2,0},{2,5,0,0},{3,6,0,0},{4,7,0,0},{5,8,0,0},{6,2,6,0},{70,5,5,0},{102,6,5,0},{134,6,6,0},{198,6,7,0},{326,6,8,0},{582,6,9,0},{1094,6,10,0},{2118,7,11,0},{-22,8,32,1},{4166,8,32,2},{0,2,0,3},{0,0,0,9},
    {1,1,0,0},{2,2,1,0},{4,4,0,0},{5,4,1,0},{7,5,1,0},{9,5,2,0},{13,6,2,0},{17,7,2,0},{21,7,3,0},{29,7,4,0},{45,7,5,0},{77,7,6,0},{141,7,32,2},{0,0,0,9},
    {1,1,0,0},{2,2,0,0},{3,3,1,0},{5,5,0,0},{6,5,1,0},{8,6,1,0},{10,7,0,0},{11,7,1,0},{13,7,2,0},{17,7,3,0},{25,7,4,0},{41,8,5,0},{73,8,32,2},{0,0,0,9},
    {1,1,0,0},{2,3,0,0},{3,4,0,0},{4,5,0,0},{5,4,1,0},{7,3,3,0},{15,6,1,0},{17,6,2,0},{21,6,3,0},{29,6,4,0},{45,6,5,0},{77,7,6,0},{141,7,32,2},{0,0,0,9},
    {-2,3,0,0},{-1,3,0,0},{0,1,0,0},{1,3,0,0},{2,3,0,0},{0,0,0,9},
    {-24,7,4,0},{-8,6,2,0},{-4,5,1,0},{-2,4,0,0},{-1,3,0,0},{0,1,0,0},{1,3,0,0},{2,4,0,0},{3,5,1,0},{5,6,2,0},{9,7,4,0},{-25,7,32,1},{25,7,32,2},{0,0,0,9},
};
static const htable *standard(jb *j, int which) {                  /* 1 for B.1 ... */
    size_t i = 0;
    if (j->std[which]) return j->std[which];
    for (int k = 1; k < which; k++) { while (STD[i][3] != 9) i++; i++; }
    htable *t = table_of(j, 32);
    if (!t) return NULL;
    for (; STD[i][3] != 9; i++) t->v[t->n++] = (hline){ STD[i][0], STD[i][1], STD[i][2], STD[i][3] };
    if (which == 1) t->v[t->n++] = (hline){ 65808, 3, 32, 2 };
    assign(t);
    return j->std[which] = t;
}

/* --- generic regions (6.2) ----------------------------------------------------------------------------------- */

typedef struct { int tmpl, tpgd, skip_on; int8_t at[8]; const bitmap *skip; } gparm;

static int generic(jb *j, pk_mq *m, pk_mqcx *cx, const gparm *p, bitmap *b) {
    static const uint16_t LTPCX[4] = { 0x9B25, 0x0795, 0x00E5, 0x0195 };
    int ltp = 0;
    if (!b->px) return 0;
    for (int y = 0; y < b->h; y++) {
        if (!pk_spend(j->c, (size_t)b->w)) return fail(j);
        if (p->tpgd) {
            ltp ^= pk_mq_bit(m, &cx[LTPCX[p->tmpl]]);
            if (ltp) { if (y) memcpy(b->px + (size_t)y * (size_t)b->w, b->px + (size_t)(y - 1) * (size_t)b->w, (size_t)b->w); continue; }
        }
        for (int x = 0; x < b->w; x++) {
            uint32_t c = 0;
            if (p->skip && get(p->skip, x, y)) continue;
            /* The pixels around it, in the order each template has them. */
            switch (p->tmpl) {
            case 0:
                c = (uint32_t)(get(b, x - 1, y) | get(b, x - 2, y) << 1 | get(b, x - 3, y) << 2 | get(b, x - 4, y) << 3 | get(b, x + p->at[0], y + p->at[1]) << 4 |
                    get(b, x + 2, y - 1) << 5 | get(b, x + 1, y - 1) << 6 | get(b, x, y - 1) << 7 | get(b, x - 1, y - 1) << 8 | get(b, x - 2, y - 1) << 9 | get(b, x + p->at[2], y + p->at[3]) << 10 |
                    get(b, x + p->at[4], y + p->at[5]) << 11 | get(b, x + 1, y - 2) << 12 | get(b, x, y - 2) << 13 | get(b, x - 1, y - 2) << 14 | get(b, x + p->at[6], y + p->at[7]) << 15);
                break;
            case 1:
                c = (uint32_t)(get(b, x - 1, y) | get(b, x - 2, y) << 1 | get(b, x - 3, y) << 2 | get(b, x + p->at[0], y + p->at[1]) << 3 | get(b, x + 2, y - 1) << 4 | get(b, x + 1, y - 1) << 5 |
                    get(b, x, y - 1) << 6 | get(b, x - 1, y - 1) << 7 | get(b, x - 2, y - 1) << 8 | get(b, x + 2, y - 2) << 9 | get(b, x + 1, y - 2) << 10 | get(b, x, y - 2) << 11 | get(b, x - 1, y - 2) << 12);
                break;
            case 2:
                c = (uint32_t)(get(b, x - 1, y) | get(b, x - 2, y) << 1 | get(b, x + p->at[0], y + p->at[1]) << 2 | get(b, x + 1, y - 1) << 3 | get(b, x, y - 1) << 4 | get(b, x - 1, y - 1) << 5 |
                    get(b, x - 2, y - 1) << 6 | get(b, x + 1, y - 2) << 7 | get(b, x, y - 2) << 8 | get(b, x - 1, y - 2) << 9);
                break;
            default:
                c = (uint32_t)(get(b, x - 1, y) | get(b, x - 2, y) << 1 | get(b, x - 3, y) << 2 | get(b, x - 4, y) << 3 | get(b, x + p->at[0], y + p->at[1]) << 4 | get(b, x + 1, y - 1) << 5 |
                    get(b, x, y - 1) << 6 | get(b, x - 1, y - 1) << 7 | get(b, x - 2, y - 1) << 8 | get(b, x - 3, y - 1) << 9);
            }
            b->px[(size_t)y * (size_t)b->w + (size_t)x] = (uint8_t)pk_mq_bit(m, &cx[c]);
        }
    }
    return 0;
}

/* Fax lines into a region; how many bytes they took is not said, so the region's end ends them. */
static int mmr(jb *j, const uint8_t *p, size_t n, bitmap *b, size_t *used) {
    pk_ccitt_params q = { -1, b->w, b->h, 1, 0, 0, used };
    pk_buf o = { 0 };
    if (!b->w || !b->h) return 0;
    if (pk_ccitt(j->c, p, n, &q, &o) != 0) return fail(j);
    size_t st = ((size_t)b->w + 7) / 8;
    for (int y = 0; y < b->h && ((size_t)y + 1) * st <= o.n; y++) for (int x = 0; x < b->w; x++) b->px[(size_t)y * (size_t)b->w + (size_t)x] = o.p[(size_t)y * st + (size_t)x / 8] >> (7 - (x & 7)) & 1;
    pk_buf_drop(j->c, &o);
    return 0;
}

/* --- refinement (6.3) ---------------------------------------------------------------------------------------------- */

static int refine(jb *j, pk_mq *m, pk_mqcx *cx, int tmpl, const int8_t at[4], int tpgr, const bitmap *r, int dx, int dy, bitmap *b) {
    int ltp = 0;
    for (int y = 0; y < b->h; y++) {
        if (!pk_spend(j->c, (size_t)b->w)) return fail(j);
        if (tpgr) ltp ^= pk_mq_bit(m, &cx[tmpl ? 0x0080 : 0x0100]);
        for (int x = 0; x < b->w; x++) {
            int rx = x - dx, ry = y - dy;
            if (ltp) {
                int v = get(r, rx, ry), same = 1;
                for (int k = 0; k < 9 && same; k++) same = get(r, rx - 1 + k % 3, ry - 1 + k / 3) == v;
                if (same) { b->px[(size_t)y * (size_t)b->w + (size_t)x] = (uint8_t)v; continue; }
            }
            uint32_t c;
            if (!tmpl) c = (uint32_t)(get(b, x - 1, y) | get(b, x + 1, y - 1) << 1 | get(b, x, y - 1) << 2 | get(b, x + at[0], y + at[1]) << 3 |
                get(r, rx + 1, ry + 1) << 4 | get(r, rx, ry + 1) << 5 | get(r, rx - 1, ry + 1) << 6 | get(r, rx + 1, ry) << 7 | get(r, rx, ry) << 8 | get(r, rx - 1, ry) << 9 |
                get(r, rx + 1, ry - 1) << 10 | get(r, rx, ry - 1) << 11 | get(r, rx + at[2], ry + at[3]) << 12);
            else c = (uint32_t)(get(b, x - 1, y) | get(b, x + 1, y - 1) << 1 | get(b, x, y - 1) << 2 | get(b, x - 1, y - 1) << 3 |
                get(r, rx + 1, ry + 1) << 4 | get(r, rx, ry + 1) << 5 | get(r, rx + 1, ry) << 6 | get(r, rx, ry) << 7 | get(r, rx - 1, ry) << 8 | get(r, rx, ry - 1) << 9);
            b->px[(size_t)y * (size_t)b->w + (size_t)x] = (uint8_t)pk_mq_bit(m, &cx[c]);
        }
    }
    return 0;
}

/* --- text (6.4) ----------------------------------------------------------------------------------------------------- */

typedef struct {
    int huffman, refine, log_strips, corner, transposed, op, def, ds_off, rtmpl, n_inst;
    int8_t rat[4];
    const bitmap **syms; int n_syms, idlen;
    const htable *fs, *ds, *dt, *rdw, *rdh, *rdx, *rdy, *rsize, *ids;
    icx *dti, *fsi, *dsi, *iti, *rii, *rdwi, *rdhi, *rdxi, *rdyi;
    pk_mqcx *idcx, *gr;
} tparm;

static int text(jb *j, pk_mq *m, bits *hb, const tparm *t, bitmap *b) {
    int strips = 1 << t->log_strips, done = 0;
    int64_t first = 0;
    int dt = t->huffman ? huff(hb, t->dt) : aint(m, t->dti);
    if (dt == OOB) return fail(j);
    int64_t stript = -(int64_t)dt * strips;
    while (done < t->n_inst) {
        if (!pk_spend(j->c, (size_t)b->w)) return fail(j);
        dt = t->huffman ? huff(hb, t->dt) : aint(m, t->dti);
        if (dt == OOB) return fail(j);
        stript += (int64_t)dt * strips;
        int64_t curs = 0;
        for (int head = 1; ; head = 0) {
            if (head) {
                int df = t->huffman ? huff(hb, t->fs) : aint(m, t->fsi);
                if (df == OOB) return fail(j);
                first += df;
                curs = first;
            } else {
                int ds = t->huffman ? huff(hb, t->ds) : aint(m, t->dsi);
                if (ds == OOB) break;
                curs += (int64_t)ds + t->ds_off;
            }
            int cur = strips == 1 ? 0 : t->huffman ? (int)take(hb, t->log_strips) : aint(m, t->iti);
            if (cur == OOB) return fail(j);
            int64_t ti = stript + cur;
            int id = t->huffman ? huff(hb, t->ids) : aid(m, t->idcx, t->idlen);
            if (id == OOB || id < 0 || id >= t->n_syms) return fail(j);
            const bitmap *s = t->syms[id];
            bitmap rb;
            if (t->refine && (t->huffman ? (int)take(hb, 1) : aint(m, t->rii))) {
                int rw, rh, rx, ry, size = 0;
                if (t->huffman) { rw = huff(hb, t->rdw); rh = huff(hb, t->rdh); rx = huff(hb, t->rdx); ry = huff(hb, t->rdy); size = huff(hb, t->rsize); align(hb); }
                else { rw = aint(m, t->rdwi); rh = aint(m, t->rdhi); rx = aint(m, t->rdxi); ry = aint(m, t->rdyi); }
                if (rw == OOB || rh == OOB || rx == OOB || ry == OOB || size == OOB || size < 0 || rw < -s->w || rh < -s->h || rw > 1 << 20 || rh > 1 << 20) return fail(j);
                if (make(j, &rb, s->w + rw, s->h + rh, 0) != 0) return -1;
                pk_mq own, *use = m;
                if (t->huffman) { size_t at = hb->bit / 8; if (at > hb->n) at = hb->n; pk_mq_init(&own, hb->p + at, hb->n - at); use = &own; }
                if (refine(j, use, t->gr, t->rtmpl, t->rat, 0, s, (rw >> 1) + rx, (rh >> 1) + ry, &rb) != 0) return -1;
                if (t->huffman) hb->bit += (size_t)size * 8;
                s = &rb;
            }
            /* Where its corner goes; what it takes up moves the next one along. */
            if (t->transposed) { if (t->corner == 0 || t->corner == 2) curs += s->h - 1; }        /* a bottom corner */
            else if (t->corner == 2 || t->corner == 3) curs += s->w - 1;                          /* a right one */
            if (curs > 1 << 28 || curs < -(1 << 28) || ti > 1 << 28 || ti < -(1 << 28)) return fail(j);
            int x, y;                                                                             /* 0 bottom left, 1 top left, 2 bottom right, 3 top right */
            if (!t->transposed) { x = (int)curs - (t->corner >= 2 ? s->w - 1 : 0); y = (int)ti - (t->corner == 0 || t->corner == 2 ? s->h - 1 : 0); }
            else { x = (int)ti - (t->corner >= 2 ? s->w - 1 : 0); y = (int)curs - (t->corner == 0 || t->corner == 2 ? s->h - 1 : 0); }
            put(b, s, x, y, t->op);
            if (t->transposed) { if (t->corner == 1 || t->corner == 3) curs += s->h - 1; }
            else if (t->corner < 2) curs += s->w - 1;
            if (++done > t->n_inst) return fail(j);
        }
    }
    return 0;
}

/* --- segments ------------------------------------------------------------------------------------------------------------ */

static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int u16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static seg *segment(jb *j, uint32_t num) { for (seg *s = j->segs; s; s = s->next) if (s->num == num) return s; return NULL; }
static int log2up(int n) { int l = 0; while (l < 31 && (1u << l) < (unsigned)n) l++; return l; }

/* The table a selector names: standard `s`, or the next of the tables referred to. */
static const htable *choose(jb *j, int std, const uint32_t *refs, int nr, int *custom) {
    if (std > 0) return standard(j, std);
    for (int i = 0, k = 0; i < nr; i++) { seg *s = segment(j, refs[i]); if (s && s->type == 53 && s->table && k++ == *custom) { (*custom)++; return s->table; } }
    fail(j);
    return NULL;
}

static int symbols(jb *j, seg *me, const uint8_t *p, size_t n, const uint32_t *refs, int nr) {
    if (n < 10) return fail(j);
    int f = u16(p), huffman = f & 1, refagg = f >> 1 & 1, tmpl = f >> 10 & 3, rtmpl = f >> 12 & 1;
    size_t at = 2;
    gparm g = { .tmpl = tmpl };
    int8_t rat[4] = { 0 };
    if (!huffman) { int k = tmpl ? 2 : 8; if (n < at + (size_t)k) return fail(j); memcpy(g.at, p + at, (size_t)k); at += (size_t)k; }
    if (refagg && !rtmpl) { if (n < at + 4) return fail(j); memcpy(rat, p + at, 4); at += 4; }
    if (n < at + 8) return fail(j);
    uint32_t nex = u32(p + at), nnew = u32(p + at + 4);
    at += 8;
    if (nnew > MAX_SYMS || nex > MAX_SYMS) return fail(j);
    int nin = 0;
    for (int i = 0; i < nr; i++) { seg *s = segment(j, refs[i]); if (s && s->type == 0) nin += s->n_syms; }
    if (nin > MAX_SYMS) return fail(j);
    int total = nin + (int)nnew, idlen = log2up(total);
    if (huffman && !idlen) idlen = 1;
    const bitmap **all = pk_aalloc(&j->a, ((size_t)total + 1) * sizeof *all);
    bitmap *made = pk_aalloc(&j->a, ((size_t)nnew + 1) * sizeof *made);
    int *widths = huffman && !refagg ? pk_aalloc(&j->a, ((size_t)nnew + 1) * sizeof *widths) : NULL;
    icx *ic = pk_aalloc(&j->a, 13 * sizeof *ic);
    pk_mqcx *gb = pk_aalloc(&j->a, 65536 * sizeof *gb), *gr = pk_aalloc(&j->a, 8192 * sizeof *gr), *idcx = pk_aalloc(&j->a, ((size_t)2 << idlen) * sizeof *idcx);
    if (!all || !made || !ic || !gb || !gr || !idcx || (huffman && !refagg && !widths)) return fail(j);
    int k = 0;
    for (int i = 0; i < nr; i++) { seg *s = segment(j, refs[i]); if (s && s->type == 0) for (int q = 0; q < s->n_syms; q++) all[k++] = &s->syms[q]; }
    if (f >> 8 & 1) {                                              /* it goes on from where the last one was */
        seg *was = NULL;
        for (int i = 0; i < nr; i++) { seg *s = segment(j, refs[i]); if (s && s->type == 0) was = s; }
        if (!was || !was->gb || !was->gr) return fail(j);
        memcpy(gb, was->gb, 65536 * sizeof *gb);
        memcpy(gr, was->gr, 8192 * sizeof *gr);
    }
    if (f >> 9 & 1) { me->gb = gb; me->gr = gr; }
    const htable *hdh = NULL, *hdw = NULL, *hbm = NULL, *hagg = NULL, *sidt = NULL;
    if (huffman) {
        int cu = 0, a = f >> 2 & 3, b = f >> 4 & 3;
        hdh = choose(j, a == 0 ? 4 : a == 1 ? 5 : 0, refs, nr, &cu);
        hdw = choose(j, b == 0 ? 2 : b == 1 ? 3 : 0, refs, nr, &cu);
        hbm = choose(j, f >> 6 & 1 ? 0 : 1, refs, nr, &cu);
        hagg = choose(j, f >> 7 & 1 ? 0 : 1, refs, nr, &cu);
        if (j->broken) return -1;
        if (refagg) {                                          /* ids are plain numbers here */
            htable *t = table_of(j, total);
            if (!t) return -1;
            for (int i = 0; i < total; i++) t->v[t->n++] = (hline){ i, idlen, 0, 0 };
            assign(t);
            sidt = t;
        }
    }
    pk_mq m;
    bits hb = { p + at, n - at, 0 };
    if (!huffman) pk_mq_init(&m, p + at, n - at);
    int done = 0, hc = 0;
    while (done < (int)nnew) {
        int dh = huffman ? huff(&hb, hdh) : aint(&m, &ic[0]);
        if (dh == OOB || (hc += dh) < 0 || hc > 1 << 20) return fail(j);
        int w = 0, tw = 0, from = done;
        for (;;) {
            int dw = huffman ? huff(&hb, hdw) : aint(&m, &ic[1]);
            if (dw == OOB) break;
            if (done >= (int)nnew || (w += dw) < 0 || w > 1 << 20) return fail(j);
            tw += w;
            if (huffman && !refagg) { widths[done++] = w; continue; }
            bitmap *b = &made[done];
            if (make(j, b, w, hc, 0) != 0) return -1;
            if (!refagg) { if (generic(j, &m, gb, &g, b) != 0) return -1; }
            else {
                int inst = huffman ? huff(&hb, hagg) : aint(&m, &ic[2]);
                if (inst == OOB || inst < 1) return fail(j);
                if (inst > 1) {
                    tparm t = { .huffman = huffman, .refine = 1, .corner = 1, .rtmpl = rtmpl, .n_inst = inst, .syms = all, .n_syms = nin + done, .idlen = idlen,
                                .dti = &ic[3], .fsi = &ic[4], .dsi = &ic[5], .iti = &ic[6], .rii = &ic[7], .rdwi = &ic[8], .rdhi = &ic[9], .rdxi = &ic[10], .rdyi = &ic[11], .idcx = idcx, .gr = gr };
                    memcpy(t.rat, rat, 4);
                    if (huffman) { t.fs = standard(j, 6); t.ds = standard(j, 8); t.dt = standard(j, 11); t.rdw = t.rdh = t.rdx = t.rdy = standard(j, 15); t.rsize = standard(j, 1); t.ids = sidt; if (j->broken) return -1; }
                    if (text(j, &m, &hb, &t, b) != 0) return -1;
                } else {
                    int id, rx, ry, size = 0;
                    if (huffman) { const htable *o = standard(j, 15), *one = standard(j, 1); if (j->broken) return -1; id = (int)take(&hb, idlen); rx = huff(&hb, o); ry = huff(&hb, o); size = huff(&hb, one); align(&hb); }
                    else { id = aid(&m, idcx, idlen); rx = aint(&m, &ic[10]); ry = aint(&m, &ic[11]); }
                    if (id < 0 || id >= nin + done || rx == OOB || ry == OOB || size == OOB || size < 0) return fail(j);
                    pk_mq own, *use = &m;
                    if (huffman) { size_t b8 = hb.bit / 8 > hb.n ? hb.n : hb.bit / 8; pk_mq_init(&own, hb.p + b8, hb.n - b8); use = &own; }
                    if (refine(j, use, gr, rtmpl, rat, 0, all[id], rx, ry, b) != 0) return -1;
                    if (huffman) hb.bit += (size_t)size * 8;
                }
            }
            all[nin + done++] = b;
        }
        if (huffman && !refagg && done > from) {                /* a row of them in one picture */
            int size = huff(&hb, hbm);
            align(&hb);
            bitmap row;
            size_t b8 = hb.bit / 8 > hb.n ? hb.n : hb.bit / 8;
            if (size == OOB || size < 0 || make(j, &row, tw, hc, 0) != 0) return fail(j);
            if (!size) {
                for (int y = 0; y < hc; y++) { for (int x = 0; x < tw; x++) row.px[(size_t)y * (size_t)tw + (size_t)x] = (uint8_t)take(&hb, 1); align(&hb); if (!pk_spend(j->c, (size_t)tw)) return fail(j); }
            } else { if ((size_t)size > hb.n - b8 || mmr(j, hb.p + b8, (size_t)size, &row, NULL) != 0) return fail(j); hb.bit += (size_t)size * 8; }
            for (int i = from, x = 0; i < done; x += widths[i++]) {
                if (make(j, &made[i], widths[i], hc, 0) != 0) return -1;
                put(&made[i], &row, -x, 0, 4);
                all[nin + i] = &made[i];
            }
        }
    }
    /* Which of them others may use, in runs. */
    me->syms = pk_aalloc(&j->a, ((size_t)nex + 1) * sizeof *me->syms);
    if (!me->syms) return fail(j);
    const htable *run = huffman ? standard(j, 1) : NULL;
    for (int i = 0, on = 0; i < total; on = !on) {
        int r = huffman ? huff(&hb, run) : aint(&m, &ic[12]);
        if (r == OOB || r < 0 || r > total - i || (!r && i && !pk_ok(j->c))) return fail(j);
        for (int q = 0; on && q < r; q++) if (me->n_syms < (int)nex && all[i + q]) me->syms[me->n_syms++] = *all[i + q];
        i += r;
        if (!r && j->c->ticks++ > 1u << 30) return fail(j);
    }
    return 0;
}

/* A region's own header: where, how large, how it is laid on the page. */
typedef struct { int w, h, x, y, op; } rinfo;
static int region(jb *j, const uint8_t *p, size_t n, rinfo *r) {
    if (n < 17) return fail(j);
    *r = (rinfo){ (int)(u32(p) & 0x7FFFFFFF), (int)(u32(p + 4) & 0x7FFFFFFF), (int)u32(p + 8), (int)u32(p + 12), p[16] & 7 };
    return r->op > 4 ? fail(j) : 0;
}
static int page_room(jb *j, int h) {                              /* a page whose height was not said grows */
    if (h <= j->page.h || j->page.w == 0) return 0;
    bitmap b;
    if (make(j, &b, j->page.w, h, j->def & 1) != 0) return -1;
    if (j->page.px) memcpy(b.px, j->page.px, (size_t)j->page.w * (size_t)j->page.h);
    j->page = b;
    return 0;
}
static int lay(jb *j, const rinfo *r, const bitmap *b, int type, seg *me) {
    if ((type & 3) == 0 && type != 0) { me->syms = pk_aalloc(&j->a, sizeof *me->syms); if (!me->syms) return fail(j); me->syms[0] = *b; me->n_syms = 1; return 0; }   /* kept for a refinement */
    if (!j->have_page) return fail(j);
    if (j->def & 2 && r->y >= 0 && r->y < 1 << 28 && page_room(j, r->y + b->h) != 0) return -1;
    put(&j->page, b, r->x, r->y, r->op);
    return 0;
}

static int text_region(jb *j, seg *me, int type, const uint8_t *p, size_t n, const uint32_t *refs, int nr) {
    rinfo r;
    if (region(j, p, n, &r) != 0 || n < 19) return fail(j);
    int f = u16(p + 17), huffman = f & 1, hf = 0;
    size_t at = 19;
    tparm t = { .huffman = huffman, .refine = f >> 1 & 1, .log_strips = f >> 2 & 3, .corner = f >> 4 & 3, .transposed = f >> 6 & 1, .op = f >> 7 & 3, .def = f >> 9 & 1, .ds_off = f >> 10 & 31, .rtmpl = f >> 15 & 1 };
    if (t.ds_off > 15) t.ds_off -= 32;
    if (huffman) { if (n < at + 2) return fail(j); hf = u16(p + at); at += 2; }
    if (t.refine && !t.rtmpl) { if (n < at + 4) return fail(j); memcpy(t.rat, p + at, 4); at += 4; }
    if (n < at + 4 || u32(p + at) > 1u << 24) return fail(j);
    t.n_inst = (int)u32(p + at);
    at += 4;
    for (int i = 0; i < nr; i++) { seg *s = segment(j, refs[i]); if (s && s->type == 0) t.n_syms += s->n_syms; }
    if (t.n_syms > MAX_SYMS) return fail(j);
    t.idlen = log2up(t.n_syms);
    const bitmap **all = pk_aalloc(&j->a, ((size_t)t.n_syms + 1) * sizeof *all);
    icx *ic = pk_aalloc(&j->a, 9 * sizeof *ic);
    pk_mqcx *gr = pk_aalloc(&j->a, 8192 * sizeof *gr), *idcx = pk_aalloc(&j->a, ((size_t)2 << t.idlen) * sizeof *idcx);
    if (!all || !ic || !gr || !idcx) return fail(j);
    int k = 0;
    for (int i = 0; i < nr; i++) { seg *s = segment(j, refs[i]); if (s && s->type == 0) for (int q = 0; q < s->n_syms; q++) all[k++] = &s->syms[q]; }
    t.syms = all;
    t.dti = &ic[0]; t.fsi = &ic[1]; t.dsi = &ic[2]; t.iti = &ic[3]; t.rii = &ic[4]; t.rdwi = &ic[5]; t.rdhi = &ic[6]; t.rdxi = &ic[7]; t.rdyi = &ic[8];
    t.idcx = idcx; t.gr = gr;
    pk_mq m;
    bits hb = { p + at, n - at, 0 };
    if (huffman) {
        int cu = 0;
        static const int FS[4] = { 6, 7, 0, 0 }, DS[4] = { 8, 9, 10, 0 }, DT[4] = { 11, 12, 13, 0 }, RD[4] = { 14, 15, 0, 0 };
        t.fs = choose(j, FS[hf & 3], refs, nr, &cu);
        t.ds = choose(j, DS[hf >> 2 & 3], refs, nr, &cu);
        t.dt = choose(j, DT[hf >> 4 & 3], refs, nr, &cu);
        t.rdw = choose(j, RD[hf >> 6 & 3], refs, nr, &cu);
        t.rdh = choose(j, RD[hf >> 8 & 3], refs, nr, &cu);
        t.rdx = choose(j, RD[hf >> 10 & 3], refs, nr, &cu);
        t.rdy = choose(j, RD[hf >> 12 & 3], refs, nr, &cu);
        t.rsize = choose(j, hf >> 14 & 1 ? 0 : 1, refs, nr, &cu);
        /* The symbols' own codes, their lengths run together (7.4.3.1.7). */
        htable *rc = table_of(j, 35), *ids = table_of(j, t.n_syms);
        if (j->broken || !rc || !ids) return fail(j);
        for (int i = 0; i < 35; i++) rc->v[rc->n++] = (hline){ i, (int)take(&hb, 4), 0, 0 };
        assign(rc);
        while (ids->n < t.n_syms) {
            int v = huff(&hb, rc), times = 1, len = v;
            if (v == OOB) return fail(j);
            if (v == 32) { times = (int)take(&hb, 2) + 3; if (!ids->n) return fail(j); len = ids->v[ids->n - 1].pre; }
            else if (v == 33) { times = (int)take(&hb, 3) + 3; len = 0; }
            else if (v == 34) { times = (int)take(&hb, 7) + 11; len = 0; }
            while (times-- && ids->n < t.n_syms) { ids->v[ids->n] = (hline){ ids->n, len, 0, 0 }; ids->n++; }
        }
        align(&hb);
        assign(ids);
        t.ids = ids;
    } else pk_mq_init(&m, p + at, n - at);
    bitmap b;
    if (make(j, &b, r.w, r.h, t.def) != 0 || text(j, &m, &hb, &t, &b) != 0) return -1;
    return lay(j, &r, &b, type, me);
}

static int pattern_dict(jb *j, seg *me, const uint8_t *p, size_t n) {
    if (n < 7) return fail(j);
    int f = p[0], w = p[1], h = p[2], tmpl = f >> 1 & 3;
    uint32_t max = u32(p + 3);
    bitmap b;
    if (!w || !h || max >= MAX_SYMS || make(j, &b, (int)(max + 1) * w, h, 0) != 0) return fail(j);
    if (f & 1) { if (mmr(j, p + 7, n - 7, &b, NULL) != 0) return -1; }
    else {
        gparm g = { .tmpl = tmpl, .at = { (int8_t)-w, 0, -3, -1, 2, -2, -2, -2 } };
        pk_mqcx *cx = pk_aalloc(&j->a, 65536 * sizeof *cx);
        pk_mq m;
        if (!cx) return fail(j);
        pk_mq_init(&m, p + 7, n - 7);
        if (generic(j, &m, cx, &g, &b) != 0) return -1;
    }
    if (!(me->syms = pk_aalloc(&j->a, ((size_t)max + 1) * sizeof *me->syms))) return fail(j);
    for (uint32_t i = 0; i <= max; i++) { if (make(j, &me->syms[i], w, h, 0) != 0) return -1; put(&me->syms[i], &b, -(int)i * w, 0, 4); me->n_syms++; }
    return 0;
}

static int halftone(jb *j, seg *me, int type, const uint8_t *p, size_t n, const uint32_t *refs, int nr) {
    rinfo r;
    seg *pat = nr ? segment(j, refs[0]) : NULL;
    if (region(j, p, n, &r) != 0 || n < 38 || !pat || pat->type != 16 || !pat->n_syms) return fail(j);
    int f = p[17], tmpl = f >> 1 & 3, bpp = log2up(pat->n_syms);
    uint32_t gw = u32(p + 18), gh = u32(p + 22);
    int32_t gx = (int32_t)u32(p + 26), gy = (int32_t)u32(p + 30);
    int rx = u16(p + 34), ry = u16(p + 36), pw = pat->syms[0].w, ph = pat->syms[0].h;
    bitmap b, plane, above, skip;
    if (gw > 1u << 20 || gh > 1u << 20 || make(j, &b, r.w, r.h, f >> 7) != 0 || make(j, &plane, (int)gw, (int)gh, 0) != 0 || make(j, &above, (int)gw, (int)gh, 0) != 0) return fail(j);
    uint32_t *gray = pk_aalloc(&j->a, (size_t)gw * gh * sizeof *gray + 4);
    if (!gray) return fail(j);
    gparm g = { .tmpl = tmpl, .at = { (int8_t)(tmpl <= 1 ? 3 : 2), -1, -3, -1, 2, -2, -2, -2 } };
    if (f >> 3 & 1) {                                             /* those off the region are not coded */
        if (make(j, &skip, (int)gw, (int)gh, 0) != 0) return -1;
        for (uint32_t y = 0; y < gh; y++) for (uint32_t x = 0; x < gw; x++) {
            int64_t px = ((int64_t)gx + (int64_t)y * ry + (int64_t)x * rx) >> 8, py = ((int64_t)gy + (int64_t)y * rx - (int64_t)x * ry) >> 8;
            skip.px[(size_t)y * gw + x] = px + pw <= 0 || px >= r.w || py + ph <= 0 || py >= r.h;
        }
        g.skip = &skip;
    }
    pk_mqcx *cx = pk_aalloc(&j->a, 65536 * sizeof *cx);
    pk_mq m;
    size_t at = 38;
    if (!cx) return fail(j);
    if (!(f & 1)) pk_mq_init(&m, p + at, n - at);
    for (int k = bpp - 1; k >= 0; k--) {                          /* each plane by the one above, as Gray code */
        if (plane.px) memset(plane.px, 0, (size_t)gw * gh);
        if (f & 1) {
            size_t used = 0;
            if (mmr(j, p + at, n - at, &plane, &used) != 0) return -1;
            at += used;
        } else if (generic(j, &m, cx, &g, &plane) != 0) return -1;
        for (size_t i = 0; i < (size_t)gw * gh; i++) { if (k < bpp - 1) plane.px[i] ^= above.px[i]; gray[i] |= (uint32_t)plane.px[i] << k; }
        bitmap t = above; above = plane; plane = t;
    }
    for (uint32_t y = 0; y < gh; y++) {
        if (!pk_spend(j->c, gw)) return fail(j);
        for (uint32_t x = 0; x < gw; x++) {
            int64_t px = ((int64_t)gx + (int64_t)y * ry + (int64_t)x * rx) >> 8, py = ((int64_t)gy + (int64_t)y * rx - (int64_t)x * ry) >> 8;
            uint32_t v = gray[(size_t)y * gw + x];
            if (v >= (uint32_t)pat->n_syms) v = (uint32_t)pat->n_syms - 1;
            if (px > -pw && px < r.w && py > -ph && py < r.h) put(&b, &pat->syms[v], (int)px, (int)py, f >> 4 & 7);
        }
    }
    return lay(j, &r, &b, type, me);
}

static int generic_region(jb *j, seg *me, int type, const uint8_t *p, size_t n) {
    rinfo r;
    if (region(j, p, n, &r) != 0 || n < 18) return fail(j);
    int f = p[17], tmpl = f >> 1 & 3;
    size_t at = 18;
    gparm g = { .tmpl = tmpl, .tpgd = f >> 3 & 1 };
    if (!(f & 1)) { size_t k = tmpl ? 2 : 8; if (n < at + k) return fail(j); memcpy(g.at, p + at, k); at += k; }
    bitmap b;
    if (make(j, &b, r.w, r.h, 0) != 0) return -1;
    if (f & 1) { if (mmr(j, p + at, n - at, &b, NULL) != 0) return -1; }
    else {
        pk_mqcx *cx = pk_aalloc(&j->a, 65536 * sizeof *cx);
        pk_mq m;
        if (!cx) return fail(j);
        pk_mq_init(&m, p + at, n - at);
        if (generic(j, &m, cx, &g, &b) != 0) return -1;
    }
    return lay(j, &r, &b, type, me);
}

static int refine_region(jb *j, seg *me, int type, const uint8_t *p, size_t n, const uint32_t *refs, int nr) {
    rinfo r;
    if (region(j, p, n, &r) != 0 || n < 18) return fail(j);
    int f = p[17], tmpl = f & 1;
    size_t at = 18;
    int8_t rat[4] = { 0 };
    if (!tmpl) { if (n < at + 4) return fail(j); memcpy(rat, p + at, 4); at += 4; }
    const bitmap *of = NULL;
    for (int i = 0; i < nr && !of; i++) { seg *s = segment(j, refs[i]); if (s && s->n_syms == 1 && s->type != 0 && s->type != 16) of = &s->syms[0]; }
    int dx = 0, dy = 0;
    if (!of) { of = &j->page; dx = -r.x; dy = -r.y; }             /* what is on the page already */
    bitmap b;
    pk_mqcx *cx = pk_aalloc(&j->a, 8192 * sizeof *cx);
    pk_mq m;
    if (!cx || make(j, &b, r.w, r.h, 0) != 0) return fail(j);
    pk_mq_init(&m, p + at, n - at);
    if (refine(j, &m, cx, tmpl, rat, f >> 1 & 1, of, dx, dy, &b) != 0) return -1;
    if (dx || dy || of == &j->page) r.op = 4;
    return lay(j, &r, &b, type, me);
}

static int code_table(jb *j, seg *me, const uint8_t *p, size_t n) {
    if (n < 9) return fail(j);
    int oob = p[0] & 1, ps = (p[0] >> 1 & 7) + 1, rs = (p[0] >> 4 & 7) + 1;
    int64_t low = (int32_t)u32(p + 1), high = (int32_t)u32(p + 5), cur = low;
    bits b = { p + 9, n - 9, 0 };
    htable *t = table_of(j, 4096);
    if (!t) return -1;
    while (cur < high) {
        if (t->n >= 4096 - 3) return fail(j);
        int pre = (int)take(&b, ps), rng = (int)take(&b, rs);
        if (rng > 32) return fail(j);
        t->v[t->n++] = (hline){ (int32_t)cur, pre, rng, 0 };
        cur += (int64_t)1 << rng;
    }
    t->v[t->n++] = (hline){ (int32_t)(low - 1), (int)take(&b, ps), 32, 1 };
    t->v[t->n++] = (hline){ (int32_t)cur, (int)take(&b, ps), 32, 2 };
    if (oob) t->v[t->n++] = (hline){ 0, (int)take(&b, ps), 0, 3 };
    assign(t);
    me->table = t;
    return 0;
}

static void run(jb *j, const uint8_t *p, size_t n) {
    size_t at = 0;
    if (n >= 13 && memcmp(p, "\x97JB2\r\n\x1A\n", 8) == 0) at = p[8] & 2 ? 9 : 13;       /* a file's header, which should not be there */
    while (n - at >= 11 && !j->broken && pk_ok(j->c)) {
        uint32_t num = u32(p + at), refs[256];
        int flags = p[at + 4], type = flags & 63, nr = p[at + 5] >> 5;
        at += 5;
        if (nr == 7) {
            if (n - at < 4) return;
            uint32_t c = u32(p + at) & 0x1FFFFFFF;
            at += 4 + (c + 8) / 8;
            if (c > 256 || at > n) return;
            nr = (int)c;
        } else at++;
        size_t rs = num <= 256 ? 1 : num <= 65536 ? 2 : 4;
        if (n - at < rs * (size_t)nr + (flags & 64 ? 4 : 1) + 4) return;
        for (int i = 0; i < nr; i++, at += rs) refs[i] = rs == 1 ? p[at] : rs == 2 ? (uint32_t)u16(p + at) : u32(p + at);
        at += flags & 64 ? 4 : 1;
        uint32_t len = u32(p + at);
        at += 4;
        if (len == 0xFFFFFFFF || len > n - at) len = (uint32_t)(n - at);      /* unsaid, or cut short: what there is */
        const uint8_t *d = p + at;
        at += len;
        seg *s = pk_aalloc(&j->a, sizeof *s);
        if (!s) return;
        s->num = num;
        s->type = type;
        switch (type) {
        case 0: symbols(j, s, d, len, refs, nr); break;
        case 4: case 6: case 7: text_region(j, s, type, d, len, refs, nr); break;
        case 16: pattern_dict(j, s, d, len); break;
        case 20: case 22: case 23: halftone(j, s, type, d, len, refs, nr); break;
        case 36: case 38: case 39: generic_region(j, s, type, d, len); break;
        case 40: case 42: case 43: refine_region(j, s, type, d, len, refs, nr); break;
        case 48: {
            if (len < 19 || j->have_page) break;
            uint32_t w = u32(d), h = u32(d + 4);
            int striped = h == 0xFFFFFFFF;
            if (w > 1u << 28 || (!striped && h > 1u << 28)) { fail(j); break; }
            j->def = (uint8_t)((d[16] >> 2 & 1) | (striped ? 2 : 0));
            if (make(j, &j->page, (int)w, striped ? 0 : (int)h, j->def & 1) == 0) j->have_page = 1;
            break; }
        case 50: if (len >= 4 && j->def & 2 && u32(d) < 1u << 28) page_room(j, (int)u32(d) + 1); break;
        case 51: return;
        case 53: code_table(j, s, d, len); break;
        default: break;
        }
        s->next = j->segs;
        j->segs = s;
    }
}

int pk_jbig2(pk_context *c, const uint8_t *in, size_t n, const uint8_t *globals, size_t gn, pk_buf *out) {
    jb j = { .c = c, .a = { c, NULL } };
    if (globals) run(&j, globals, gn);
    run(&j, in, n);
    int ok = j.have_page && !c->err;
    size_t st = ((size_t)j.page.w + 7) / 8;
    uint8_t *line = ok ? pk_malloc(c, st + 1) : NULL;
    for (int y = 0; line && y < j.page.h; y++) {
        memset(line, 0xFF, st);
        for (int x = 0; x < j.page.w; x++) if (j.page.px[(size_t)y * (size_t)j.page.w + (size_t)x]) line[x / 8] &= (uint8_t)~(0x80 >> (x & 7));
        if (pk_buf_add(c, out, line, st) != 0) break;
    }
    pk_free(c, line);
    pk_arena_drop(&j.a);
    return line ? 0 : -1;
}
