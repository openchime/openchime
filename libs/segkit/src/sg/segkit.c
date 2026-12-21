/*
 * OpenChime — segkit: the model and the network (segkit.h).
 *
 * The network is the published graph's, operator for operator, in its order:
 * a MobileNetV3-like encoder down to 9 x 16 (with squeeze-and-excitation on
 * its later blocks) and a decoder that upsamples by two three times, at each
 * step weighing the encoder's features at that size by an attention gate, then
 * a transposed convolution to 144 x 256 and a sigmoid. The convolutions are
 * segment.bin's 55 layers, taken in turn; everything between them is here.
 */
#include "sg/segkit.h"

#include "nn/nnkit.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the layers the network expects ---------------------------------------------- */

typedef struct { uint8_t kind, k, stride; uint16_t cin, cout; } sg_shape;

#define CV(k, s, i, o) { SG_CONV, k, s, i, o }
#define DW(k, s, c)    { SG_DEPTHWISE, k, s, c, c }
static const sg_shape g_shapes[SG_LAYERS] = {
    /* the encoder: 144 x 256 -> 72 x 128 (A) -> 36 x 64 (B) -> 18 x 32 (C) -> 9 x 16 (D) */
    CV(3, 2, 3, 16),                                                     /*  0 */
    CV(1, 1, 16, 16), DW(3, 2, 16), CV(1, 1, 16, 8), CV(1, 1, 8, 16), CV(1, 1, 16, 16),
    CV(1, 1, 16, 72), DW(3, 2, 72), CV(1, 1, 72, 24),                    /*  6 */
    CV(1, 1, 24, 88), DW(3, 1, 88), CV(1, 1, 88, 24),                    /*  9 */
    CV(1, 1, 24, 96), DW(5, 2, 96), CV(1, 1, 96, 24), CV(1, 1, 24, 96), CV(1, 1, 96, 32),           /* 12 */
    CV(1, 1, 32, 128), DW(5, 1, 128), CV(1, 1, 128, 32), CV(1, 1, 32, 128), CV(1, 1, 128, 32),     /* 17 */
    CV(1, 1, 32, 128), DW(5, 1, 128), CV(1, 1, 128, 32), CV(1, 1, 32, 128), CV(1, 1, 128, 32),     /* 22 */
    CV(1, 1, 32, 96), DW(5, 1, 96), CV(1, 1, 96, 24), CV(1, 1, 24, 96), CV(1, 1, 96, 32),          /* 27 */
    CV(1, 1, 32, 96), DW(5, 1, 96), CV(1, 1, 96, 24), CV(1, 1, 24, 96), CV(1, 1, 96, 32),          /* 32 */
    /* the decoder: 9 x 16 -> 18 x 32 -> 36 x 64 -> 72 x 128 -> 144 x 256 */
    CV(1, 1, 32, 128), CV(1, 1, 32, 128), CV(1, 1, 128, 24),             /* 37 */
    CV(1, 1, 24, 24), CV(1, 1, 24, 24), CV(1, 1, 24, 24), DW(3, 1, 24),  /* 40 */
    CV(1, 1, 24, 16), CV(1, 1, 16, 16), CV(1, 1, 16, 16), CV(1, 1, 16, 16), DW(3, 1, 16),        /* 44 */
    CV(1, 1, 16, 16), CV(1, 1, 16, 16), CV(1, 1, 16, 16), CV(1, 1, 16, 16), DW(3, 1, 16),        /* 49 */
    { SG_TRANSPOSED, 2, 2, 16, 1 },                                      /* 54 */
};

/* ---- the model --------------------------------------------------------------------- */

typedef struct {
    sg_shape s;
    float *w;          /* conv [k][k][cin][round8(cout)]; depthwise [k][k][c];
                          transposed [cin][round8(k * k * cout)] */
    float *b;          /* cout */
} layer;

struct sg_model {
    layer L[SG_LAYERS];
    float *mem;
};

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static size_t weights_in(const sg_shape *s) {
    return (size_t)s->k * s->k * (s->kind == SG_DEPTHWISE ? 1u : s->cin) * s->cout;
}
static size_t weights_out(const sg_shape *s) {
    switch (s->kind) {
    case SG_CONV:      return (size_t)s->k * s->k * s->cin * NN_ROUND(s->cout, 8);
    case SG_DEPTHWISE: return (size_t)s->k * s->k * s->cout;
    default:           return (size_t)s->cin * NN_ROUND(s->k * s->k * s->cout, 8);
    }
}

sg_model *sg_model_load(const uint8_t *pack, size_t len, char *err, size_t errcap) {
    const size_t head = 16, rec = 8;
    if (len < head || memcmp(pack, SG_MAGIC, 8) != 0) {
        snprintf(err, errcap, "not a segment.bin (no %s)", SG_MAGIC);
        return NULL;
    }
    uint32_t n = rd32(pack + 8), values = rd32(pack + 12);
    if (n != SG_LAYERS) {
        snprintf(err, errcap, "%u layers, not %d", n, SG_LAYERS);
        return NULL;
    }
    size_t need = 0, floats = 0;
    for (int i = 0; i < SG_LAYERS; i++) {
        if (len < head + rec * (size_t)(i + 1)) {
            snprintf(err, errcap, "cut short in the layer records");
            return NULL;
        }
        const uint8_t *r = pack + head + rec * (size_t)i;
        sg_shape s = { r[0], r[1], r[3], rd16(r + 4), rd16(r + 6) };
        const sg_shape *e = &g_shapes[i];
        if (s.kind != e->kind || r[1] != r[2] || s.k != e->k || s.stride != e->stride || s.cin != e->cin ||
            s.cout != e->cout) {
            snprintf(err, errcap, "layer %d is kind %u %ux%u stride %u %u -> %u, not kind %u %ux%u stride %u %u -> %u",
                     i, r[0], r[1], r[2], r[3], s.cin, s.cout, e->kind, e->k, e->k, e->stride, e->cin, e->cout);
            return NULL;
        }
        need += weights_in(e) + e->cout;
        floats += weights_out(e) + e->cout;
    }
    size_t at = head + rec * SG_LAYERS;
    if (values != need || len != at + 2 * need) {
        snprintf(err, errcap, "%zu bytes with %u values, not %zu with %zu", len, values, at + 2 * need, need);
        return NULL;
    }
    sg_model *m = calloc(1, sizeof *m);
    float *mem = m ? calloc(floats, sizeof *mem) : NULL;
    if (!mem) {
        free(m);
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    m->mem = mem;
    const uint8_t *v = pack + at;
    for (int i = 0; i < SG_LAYERS; i++) {
        const sg_shape *s = &g_shapes[i];
        layer *l = &m->L[i];
        l->s = *s;
        l->w = mem;
        mem += weights_out(s);
        l->b = mem;
        mem += s->cout;
        int kk = s->k * s->k, np = NN_ROUND(s->cout, 8), nt = NN_ROUND(kk * s->cout, 8);
        for (int t = 0; t < kk; t++)
            for (int ci = 0; ci < (s->kind == SG_DEPTHWISE ? 1 : s->cin); ci++)
                for (int co = 0; co < s->cout; co++, v += 2) {
                    float f = nn_f16_to_f32(rd16(v));
                    if (s->kind == SG_CONV) l->w[((size_t)t * s->cin + ci) * np + co] = f;
                    else if (s->kind == SG_DEPTHWISE) l->w[(size_t)t * s->cout + co] = f;
                    else l->w[(size_t)ci * nt + t * s->cout + co] = f;
                }
        for (int co = 0; co < s->cout; co++, v += 2) l->b[co] = nn_f16_to_f32(rd16(v));
    }
    return m;
}

void sg_model_free(sg_model *m) {
    if (!m) return;
    free(m->mem);
    free(m);
}

/* Loaded on first use; a thread that loses the race to publish its copy frees it. */
static _Atomic(sg_model *) g_builtin;
static atomic_int g_builtin_failed;
const sg_model *sg_model_builtin(void) {
    sg_model *m = atomic_load(&g_builtin);
    if (m || atomic_load(&g_builtin_failed)) return m;
    char err[160];
    sg_model *mine = sg_model_load(sg_segment_bin, sg_segment_bin_len, err, sizeof err);
    if (!mine) {
        fprintf(stderr, "segkit: the compiled-in segment.bin: %s\n", err);
        atomic_store(&g_builtin_failed, 1);
        return NULL;
    }
    sg_model *none = NULL;
    if (atomic_compare_exchange_strong(&g_builtin, &none, mine)) return mine;
    sg_model_free(mine);
    return none;
}

/* ---- the network --------------------------------------------------------------------- */

#define A_SZ ((size_t)72 * 128 * 16)
#define B_SZ ((size_t)36 * 64 * 16)
#define C_SZ ((size_t)18 * 32 * 24)
#define D_SZ ((size_t)9 * 16 * 32)
#define H_SZ ((size_t)9 * 16 * 128)        /* the decoder's head */
#define T_SZ ((size_t)36 * 64 * 72)        /* the largest activation */
#define IN_SZ ((size_t)SG_W * SG_H * 3)
#define COL_SZ ((size_t)72 * 128 * 27)     /* the first layer's windows */

struct sg_net {
    const sg_model *m;
    int next;                              /* the next layer to run */
    uint64_t *macs;
    float *in;                             /* sg_mask_rgb's picture as floats */
    float *a, *b, *c, *d;                  /* the encoder's outputs at each size */
    float *t[3];                           /* working space */
    float *h1, *h2, *u1, *u2, *u3;         /* the decoder's */
    float *col;
    float v0[128], v1[128];
    float *mem;
};

sg_net *sg_net_new(const sg_model *m) {
    if (!m) return NULL;
    sg_net *n = calloc(1, sizeof *n);
    size_t total = IN_SZ + 2 * (A_SZ + B_SZ + C_SZ) + D_SZ + 2 * H_SZ + 3 * T_SZ + COL_SZ;
    if (!n || !(n->mem = malloc(total * sizeof(float)))) {
        free(n);
        return NULL;
    }
    n->m = m;
    float *p = n->mem;
    n->in = p; p += IN_SZ;
    n->a = p; p += A_SZ;
    n->b = p; p += B_SZ;
    n->c = p; p += C_SZ;
    n->d = p; p += D_SZ;
    for (int i = 0; i < 3; i++) { n->t[i] = p; p += T_SZ; }
    n->h1 = p; p += H_SZ;
    n->h2 = p; p += H_SZ;
    n->u1 = p; p += C_SZ;
    n->u2 = p; p += B_SZ;
    n->u3 = p; p += A_SZ;
    n->col = p;
    return n;
}

void sg_net_free(sg_net *n) {
    if (!n) return;
    free(n->mem);
    free(n);
}

/* The next layer on x (h x w), into y; its output's size into *oh, *ow. SAME
 * padding: half the excess before, the rest after. */
static void run(sg_net *n, const float *x, int h, int w, float *y, int *oh, int *ow) {
    const layer *l = &n->m->L[n->next++];
    const sg_shape *s = &l->s;
    int o_h = (h + s->stride - 1) / s->stride, o_w = (w + s->stride - 1) / s->stride;
    int pt = ((o_h - 1) * s->stride + s->k - h) / 2, pl = ((o_w - 1) * s->stride + s->k - w) / 2;
    if (pt < 0) pt = 0;
    if (pl < 0) pl = 0;
    if (s->kind == SG_CONV)
        nn_conv2d(x, h, w, s->cin, s->k, s->k, s->stride, pt, pl, l->w, l->b, s->cout, y, o_h, o_w, n->col, n->macs);
    else
        nn_dwconv2d(x, h, w, s->cout, s->k, s->stride, pt, pl, l->w, l->b, y, o_h, o_w, n->macs);
    if (oh) *oh = o_h;
    if (ow) *ow = o_w;
}

static void relu(float *x, size_t n) {
    for (size_t i = 0; i < n; i++) x[i] = x[i] < 0.0f ? 0.0f : x[i];
}

static void add(float *y, const float *a, const float *b, size_t n, uint64_t *macs) {
    for (size_t i = 0; i < n; i++) y[i] = a[i] + b[i];
    if (macs) *macs += n;
}

/* y[p][c] = x[p][c] * g[c] over px pixels (y may be x). */
static void scale_ch(float *y, const float *x, const float *g, size_t px, int c, uint64_t *macs) {
    for (size_t p = 0; p < px; p++)
        for (int ch = 0; ch < c; ch++) y[p * (size_t)c + ch] = x[p * (size_t)c + ch] * g[ch];
    if (macs) *macs += px * (size_t)c;
}

/* The gate on x (h x w x c): its mean through the next two layers, 1x1, the
 * first with ReLU, then a sigmoid; into n->v1. */
static void gate(sg_net *n, const float *x, int h, int w, int c) {
    nn_avgpool2d(x, h, w, c, n->v0, n->macs);
    int mid = n->m->L[n->next].s.cout;
    run(n, n->v0, 1, 1, n->v1, NULL, NULL);
    relu(n->v1, (size_t)mid);
    run(n, n->v1, 1, 1, n->v0, NULL, NULL);
    memcpy(n->v1, n->v0, (size_t)c * sizeof(float));
    nn_logistic(n->v1, (size_t)c);
}

/* An inverted residual block of the encoder on x (h x w): a 1x1 expansion, a
 * depthwise layer, with `se` a squeeze-and-excitation gate, a 1x1 projection,
 * into y (not x, n->t[0] or n->t[1]); `residual` adds x. Hard-swish after the
 * first two when `hswish`, else ReLU. The output's size into *oh, *ow. */
static void block(sg_net *n, const float *x, int h, int w, float *y, int *oh, int *ow, int hswish, int se,
                  int residual) {
    int e = n->m->L[n->next].s.cout;
    float *t0 = n->t[0], *t1 = n->t[1];
    run(n, x, h, w, t0, NULL, NULL);
    if (hswish) nn_hard_swish(t0, (size_t)h * w * e, n->macs);
    else relu(t0, (size_t)h * w * e);
    int dh, dw;
    run(n, t0, h, w, t1, &dh, &dw);
    size_t px = (size_t)dh * dw;
    if (hswish) nn_hard_swish(t1, px * e, n->macs);
    else relu(t1, px * e);
    if (se) {
        gate(n, t1, dh, dw, e);
        scale_ch(t1, t1, n->v1, px, e, n->macs);
    }
    int cout = n->m->L[n->next].s.cout;
    run(n, t1, dh, dw, y, NULL, NULL);
    if (residual) add(y, y, x, px * cout, n->macs);
    *oh = dh;
    *ow = dw;
}

/* One step of the decoder: x (h x w x cu) resized to twice its size and
 * projected to the skip's channels (p); the skip weighed by the gate of skip +
 * p, plus p; then a 1x1 layer with ReLU (r) and r plus a depthwise 3x3 of r
 * with ReLU. Into out, 2h x 2w x cs. x, skip and out are none of n->t. */
static void up(sg_net *n, const float *x, int h, int w, int cu, const float *skip, int cs, float *out) {
    int H = 2 * h, W = 2 * w;
    size_t px = (size_t)H * W, sz = px * cs;
    float *r = n->t[0], *p = n->t[1], *q = n->t[2];
    nn_resize_bilinear(x, h, w, cu, r, H, W, n->macs);
    run(n, r, H, W, p, NULL, NULL);
    add(q, skip, p, sz, n->macs);
    gate(n, q, H, W, cs);
    scale_ch(q, skip, n->v1, px, cs, n->macs);
    add(q, q, p, sz, n->macs);
    run(n, q, H, W, r, NULL, NULL);
    relu(r, sz);
    run(n, r, H, W, p, NULL, NULL);
    relu(p, sz);
    add(out, r, p, sz, n->macs);
}

void sg_mask(sg_net *n, const float *in, float *mask, uint64_t *macs) {
    n->next = 0;
    n->macs = macs;
    int h, w;
    float *t2 = n->t[2], *e0 = t2, *e1 = t2 + D_SZ;
    /* the encoder */
    run(n, in, SG_H, SG_W, n->a, &h, &w);                 /* A: 72 x 128 x 16 */
    nn_hard_swish(n->a, A_SZ, macs);
    run(n, n->a, h, w, n->t[0], NULL, NULL);
    relu(n->t[0], A_SZ);
    run(n, n->t[0], h, w, n->t[1], &h, &w);
    relu(n->t[1], B_SZ);
    gate(n, n->t[1], h, w, 16);
    scale_ch(n->t[1], n->t[1], n->v1, (size_t)h * w, 16, macs);
    run(n, n->t[1], h, w, n->b, NULL, NULL);              /* B: 36 x 64 x 16 */
    block(n, n->b, h, w, t2, &h, &w, 0, 0, 0);
    block(n, t2, h, w, n->c, &h, &w, 0, 0, 1);            /* C: 18 x 32 x 24 */
    block(n, n->c, h, w, e0, &h, &w, 1, 1, 0);
    block(n, e0, h, w, e1, &h, &w, 1, 1, 1);
    block(n, e1, h, w, e0, &h, &w, 1, 1, 1);
    block(n, e0, h, w, e1, &h, &w, 1, 1, 1);
    block(n, e1, h, w, n->d, &h, &w, 1, 1, 1);            /* D: 9 x 16 x 32 */
    /* the decoder's head: D through a 1x1 layer and ReLU, weighed by a gate of
     * D's mean through one 1x1 layer */
    size_t px = (size_t)h * w;
    nn_avgpool2d(n->d, h, w, 32, n->v0, macs);
    run(n, n->d, h, w, n->h1, NULL, NULL);
    run(n, n->v0, 1, 1, n->v1, NULL, NULL);
    relu(n->h1, px * 128);
    nn_logistic(n->v1, 128);
    scale_ch(n->h2, n->h1, n->v1, px, 128, macs);
    up(n, n->h2, h, w, 128, n->c, 24, n->u1);
    up(n, n->u1, 2 * h, 2 * w, 24, n->b, 16, n->u2);
    up(n, n->u2, 4 * h, 4 * w, 16, n->a, 16, n->u3);
    h *= 8, w *= 8;                                       /* 72 x 128 */
    /* the transposed convolution, 2 x 2 at stride 2: each pixel's 16 channels
     * times the four taps' weights, to its four outputs */
    const layer *l = &n->m->L[n->next++];
    int nt = l->s.k * l->s.k * l->s.cout;
    nn_matmul_f(n->u3, 16, h * w, 16, l->w, nt, NULL, n->col, (size_t)nt);
    if (macs) *macs += (uint64_t)h * w * 16 * nt;
    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++) {
            const float *cv = n->col + ((size_t)yy * w + xx) * nt;
            for (int i = 0; i < 2; i++)
                for (int j = 0; j < 2; j++) mask[(size_t)(2 * yy + i) * SG_W + 2 * xx + j] = cv[i * 2 + j] + l->b[0];
        }
    nn_logistic(mask, (size_t)SG_W * SG_H);
}

void sg_mask_rgb(sg_net *n, const uint8_t *rgb, float *mask, uint64_t *macs) {
    for (size_t i = 0; i < IN_SZ; i++) n->in[i] = (float)rgb[i] / 255.0f;
    sg_mask(n, n->in, mask, macs);
}
