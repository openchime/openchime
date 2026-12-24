/*
 * OpenChime — segkit's converter: segment.bin from the published
 * selfie_segmenter_landscape.tflite (segkit.h has both formats' notes).
 *
 * A .tflite file is a FlatBuffer of TensorFlow Lite's schema: a Model with
 * operator codes, one subgraph of tensors and operators, and buffers holding
 * the constants. This model keeps its weights in float16, each turned into
 * float by a DEQUANTIZE operator in front of the layer that reads it; the
 * converter follows those back to the float16 bytes and writes them unchanged.
 */
#include "sg/segkit.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void seterr(char *err, size_t cap, const char *fmt, ...) {
    if (!err || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

/* ---- FlatBuffers ------------------------------------------------------------------- */

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

typedef struct {
    const uint8_t *b;
    size_t n;
    size_t pos;          /* the table */
    size_t vt;           /* its vtable */
    uint16_t vlen, tlen; /* the vtable's and the table's sizes */
} ftab;

/* The table at `pos`: 0, or -1 when its vtable or extent is outside the buffer. */
static int fb_table(const uint8_t *b, size_t n, size_t pos, ftab *t) {
    if (n < 4 || pos > n - 4) return -1;
    int64_t vt = (int64_t)pos - (int64_t)(int32_t)le32(b + pos);
    if (vt < 0 || (uint64_t)vt > n - 4) return -1;
    uint16_t vlen = le16(b + vt), tlen = le16(b + vt + 2);
    if (vlen < 4 || vlen % 2 || (uint64_t)vt + vlen > n || tlen < 4 || pos + tlen > n) return -1;
    t->b = b;
    t->n = n;
    t->pos = pos;
    t->vt = (size_t)vt;
    t->vlen = vlen;
    t->tlen = tlen;
    return 0;
}

/* Where field `i` is, `size` bytes of it: 0 absent, -1 not inside the table. */
static int64_t fb_field(const ftab *t, int i, size_t size) {
    size_t o = 4 + 2 * (size_t)i;
    if (o + 2 > t->vlen) return 0;
    uint16_t off = le16(t->b + t->vt + o);
    if (!off) return 0;
    if ((size_t)off + size > t->tlen) return -1;
    return (int64_t)(t->pos + off);
}

/* A little-endian scalar field, `dflt` when absent; sets *bad when damaged. */
static int64_t fb_int(const ftab *t, int i, size_t size, int64_t dflt, int *bad) {
    int64_t at = fb_field(t, i, size);
    if (at < 0) { *bad = 1; return dflt; }
    if (!at) return dflt;
    const uint8_t *p = t->b + at;
    return size == 1 ? (int8_t)p[0] : size == 2 ? (int16_t)le16(p) : (int32_t)le32(p);
}

/* The position an offset field points at: 0 absent, -1 damaged. */
static int64_t fb_ref(const ftab *t, int i) {
    int64_t at = fb_field(t, i, 4);
    if (at <= 0) return at;
    uint64_t target = (uint64_t)at + le32(t->b + at);
    if (target > t->n - 4) return -1;
    return (int64_t)target;
}

/* A vector field: `count` elements of `esize` bytes from *data; absent is
 * empty. -1 damaged. */
static int fb_vector(const ftab *t, int i, size_t esize, uint32_t *count, size_t *data) {
    int64_t at = fb_ref(t, i);
    *count = 0;
    *data = 0;
    if (at < 0) return -1;
    if (!at) return 0;
    uint32_t c = le32(t->b + at);
    if ((uint64_t)c * esize > t->n - (size_t)at - 4) return -1;
    *count = c;
    *data = (size_t)at + 4;
    return 0;
}

/* Table k of a vector of tables. -1 damaged. */
static int fb_elem(const ftab *t, size_t data, uint32_t k, ftab *out) {
    size_t p = data + 4 * (size_t)k;
    uint64_t target = (uint64_t)p + le32(t->b + p);
    if (target > t->n - 4) return -1;
    return fb_table(t->b, t->n, (size_t)target, out);
}

/* ---- the model --------------------------------------------------------------------- */

/* TensorFlow Lite's builtin operators this model uses, and its one custom one. */
enum {
    OP_ADD = 0, OP_CONV = 3, OP_DEPTHWISE = 4, OP_DEQUANTIZE = 6, OP_LOGISTIC = 14, OP_MUL = 18,
    OP_RELU = 19, OP_RESIZE_BILINEAR = 23, OP_MEAN = 40, OP_HARD_SWISH = 117,
    OP_TRANSPOSED = -1,     /* the custom Convolution2DTransposeBias */
};
#define CUSTOM_TRANSPOSED "Convolution2DTransposeBias"
enum { T_FLOAT32 = 0, T_FLOAT16 = 1 };

/* The graph's operators but its DEQUANTIZEs, in order: what segkit.c runs. */
static const int16_t g_ops[] = {
    3, 117, 3, 19, 4, 19, 40, 3, 19, 3, 14, 18, 3,
    3, 19, 4, 19, 3, 3, 19, 4, 19, 3, 0,
    3, 117, 4, 117, 40, 3, 19, 3, 14, 18, 3,
    3, 117, 4, 117, 40, 3, 19, 3, 14, 18, 3, 0,
    3, 117, 4, 117, 40, 3, 19, 3, 14, 18, 3, 0,
    3, 117, 4, 117, 40, 3, 19, 3, 14, 18, 3, 0,
    3, 117, 4, 117, 40, 3, 19, 3, 14, 18, 3, 0,
    40, 3, 3, 19, 14, 18, 23, 3, 0, 40, 3, 19, 3, 14, 18, 0, 3, 19, 4, 19, 0,
    23, 3, 0, 40, 3, 19, 3, 14, 18, 0, 3, 19, 4, 19, 0,
    23, 3, 0, 40, 3, 19, 3, 14, 18, 0, 3, 19, 4, 19, 0,
    -1, 14,
};
#define N_OPS ((int)(sizeof g_ops / sizeof g_ops[0]))

typedef struct {
    const uint8_t *b;
    size_t n;
    ftab tensors_t;               /* the subgraph, for its tensor vector */
    uint32_t ntensors, nbuffers;
    size_t tensors, buffers;
    ftab model;
    int *deq;                     /* tensor -> the float16 tensor a DEQUANTIZE made it from, or -1 */
    char *err;
    size_t errcap;
} tfl;

typedef struct {
    int type;
    int dims[4], ndim;
    const uint8_t *data;
    size_t len;
} tensor;

static int get_tensor(tfl *f, int idx, tensor *out) {
    ftab t, buf;
    int bad = 0;
    if (idx < 0 || (uint32_t)idx >= f->ntensors || fb_elem(&f->tensors_t, f->tensors, (uint32_t)idx, &t) < 0) {
        seterr(f->err, f->errcap, "tensor %d is missing or damaged", idx);
        return -1;
    }
    uint32_t nd;
    size_t sd;
    if (fb_vector(&t, 0, 4, &nd, &sd) < 0 || nd > 4) {
        seterr(f->err, f->errcap, "tensor %d's shape is damaged or has %u dimensions", idx, nd);
        return -1;
    }
    out->ndim = (int)nd;
    for (uint32_t i = 0; i < nd; i++) out->dims[i] = (int)(int32_t)le32(f->b + sd + 4 * i);
    out->type = (int)fb_int(&t, 1, 1, 0, &bad);
    int64_t bi = fb_int(&t, 2, 4, 0, &bad);
    out->data = NULL;
    out->len = 0;
    if (bad || bi < 0 || (uint32_t)bi >= f->nbuffers || fb_elem(&f->model, f->buffers, (uint32_t)bi, &buf) < 0) {
        seterr(f->err, f->errcap, "tensor %d's buffer is damaged", idx);
        return -1;
    }
    uint32_t bl;
    size_t bd;
    if (fb_vector(&buf, 0, 1, &bl, &bd) < 0) {
        seterr(f->err, f->errcap, "tensor %d's data is damaged", idx);
        return -1;
    }
    out->data = f->b + bd;
    out->len = bl;
    return 0;
}

/* A layer's weights or bias: input `idx` must come from a DEQUANTIZE of a
 * float16 constant of the shape given (ndim values), whose bytes are returned. */
static int f16_const(tfl *f, int idx, int ndim, const int *dims, const uint8_t **data, int layer) {
    if (idx < 0 || (uint32_t)idx >= f->ntensors || f->deq[idx] < 0) {
        seterr(f->err, f->errcap, "layer %d: a weight that is not a float16 constant", layer);
        return -1;
    }
    tensor t;
    if (get_tensor(f, f->deq[idx], &t) < 0) return -1;
    size_t count = 1;
    int same = t.ndim == ndim;
    for (int i = 0; i < ndim && same; i++) {
        same = t.dims[i] == dims[i];
        count *= (size_t)dims[i];
    }
    if (t.type != T_FLOAT16 || !same || t.len != 2 * count) {
        seterr(f->err, f->errcap, "layer %d: a weight of type %d, %d dimensions, %zu bytes, not float16 as the network has it",
               layer, t.type, t.ndim, t.len);
        return -1;
    }
    *data = t.data;
    return 0;
}

typedef struct { uint8_t *p; size_t len, cap; } outbuf;

static int put(outbuf *o, const void *d, size_t n) {
    if (o->len + n > o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 4096;
        while (cap < o->len + n) cap *= 2;
        uint8_t *p = realloc(o->p, cap);
        if (!p) return -1;
        o->p = p;
        o->cap = cap;
    }
    memcpy(o->p + o->len, d, n);
    o->len += n;
    return 0;
}

int sg_pack_tflite(const uint8_t *b, size_t n, uint8_t **out, size_t *outlen, char *err, size_t errcap) {
    *out = NULL;
    *outlen = 0;
    tfl f = { .b = b, .n = n, .err = err, .errcap = errcap };
    ftab sub, opc;
    int rc = -1, bad = 0;
    outbuf rec = { 0 }, val = { 0 };
    int *codes = NULL;
    if (n < 8 || memcmp(b + 4, "TFL3", 4) != 0 || fb_table(b, n, le32(b), &f.model) < 0) {
        seterr(err, errcap, "not a TensorFlow Lite model");
        return -1;
    }
    uint32_t ncodes, nsub, nops;
    size_t codes_at, sub_at, ops_at;
    if (fb_vector(&f.model, 1, 4, &ncodes, &codes_at) < 0 || fb_vector(&f.model, 2, 4, &nsub, &sub_at) < 0 ||
        fb_vector(&f.model, 4, 4, &f.nbuffers, &f.buffers) < 0 || nsub != 1 || fb_elem(&f.model, sub_at, 0, &sub) < 0 ||
        fb_vector(&sub, 0, 4, &f.ntensors, &f.tensors) < 0 || fb_vector(&sub, 3, 4, &nops, &ops_at) < 0) {
        seterr(err, errcap, "the model's tables are damaged, or it has other than one subgraph");
        return -1;
    }
    f.tensors_t = sub;
    codes = malloc((ncodes + 1) * sizeof *codes);
    f.deq = malloc((f.ntensors + 1) * sizeof *f.deq);
    if (!codes || !f.deq) {
        seterr(err, errcap, "out of memory");
        goto done;
    }
    for (uint32_t i = 0; i < ncodes; i++) {
        if (fb_elem(&f.model, codes_at, i, &opc) < 0) {
            seterr(err, errcap, "operator code %u is damaged", i);
            goto done;
        }
        int dep = (int)fb_int(&opc, 0, 1, 0, &bad), full = (int)fb_int(&opc, 3, 4, 0, &bad);
        codes[i] = dep > full ? dep : full;
        int64_t cs = fb_ref(&opc, 1);
        if (cs < 0) bad = 1;
        else if (cs > 0) {
            uint32_t sl = le32(b + cs);
            int is_t = sl == strlen(CUSTOM_TRANSPOSED) && sl <= n - (size_t)cs - 4 &&
                       memcmp(b + cs + 4, CUSTOM_TRANSPOSED, sl) == 0;
            codes[i] = is_t ? OP_TRANSPOSED : -2;
        }
    }
    for (uint32_t i = 0; i < f.ntensors; i++) f.deq[i] = -1;
    /* the DEQUANTIZEs: which float16 constant each float weight is */
    for (uint32_t i = 0; i < nops; i++) {
        ftab op;
        uint32_t ni, no;
        size_t ia, oa;
        if (fb_elem(&sub, ops_at, i, &op) < 0 || fb_vector(&op, 1, 4, &ni, &ia) < 0 || fb_vector(&op, 2, 4, &no, &oa) < 0) {
            seterr(err, errcap, "operator %u is damaged", i);
            goto done;
        }
        int64_t ci = fb_int(&op, 0, 4, 0, &bad);
        if (ci < 0 || (uint32_t)ci >= ncodes) {
            seterr(err, errcap, "operator %u names no operator code", i);
            goto done;
        }
        if (codes[ci] == OP_DEQUANTIZE && ni == 1 && no == 1) {
            int32_t src = (int32_t)le32(b + ia), dst = (int32_t)le32(b + oa);
            if (src >= 0 && dst >= 0 && (uint32_t)src < f.ntensors && (uint32_t)dst < f.ntensors) f.deq[dst] = src;
        }
    }
    /* the rest, in order, against the network */
    uint32_t header_n = SG_LAYERS, values = 0;
    int k = 0, layer = 0;
    for (uint32_t i = 0; i < nops; i++) {
        ftab op, opt;
        fb_elem(&sub, ops_at, i, &op);
        int code = codes[fb_int(&op, 0, 4, 0, &bad)];
        if (code == OP_DEQUANTIZE) continue;
        if (k >= N_OPS || code != g_ops[k]) {
            seterr(err, errcap, "operator %u is code %d where the network has %d", i, code, k < N_OPS ? g_ops[k] : -3);
            goto done;
        }
        k++;
        uint32_t ni;
        size_t ia;
        fb_vector(&op, 1, 4, &ni, &ia);
        int64_t oref = fb_ref(&op, 4);
        int have_opt = oref > 0 && fb_table(b, n, (size_t)oref, &opt) == 0;
        if (code == OP_ADD || code == OP_MUL) {
            if (have_opt && fb_int(&opt, 0, 1, 0, &bad) != 0) {
                seterr(err, errcap, "operator %u fuses an activation the network does not have", i);
                goto done;
            }
            continue;
        }
        if (code == OP_RESIZE_BILINEAR) {
            if (!have_opt || fb_int(&opt, 2, 1, 0, &bad) != 0 || fb_int(&opt, 3, 1, 0, &bad) != 1) {
                seterr(err, errcap, "operator %u resizes other than with half-pixel centres", i);
                goto done;
            }
            continue;
        }
        if (code == OP_MEAN) {
            if (!have_opt || fb_int(&opt, 0, 1, 0, &bad) != 1) {
                seterr(err, errcap, "operator %u is a mean that does not keep its dimensions", i);
                goto done;
            }
            continue;
        }
        if (code != OP_CONV && code != OP_DEPTHWISE && code != OP_TRANSPOSED) continue;
        /* a layer: its weights' shape, its settings */
        if (ni != 3 || layer >= SG_LAYERS) {
            seterr(err, errcap, "operator %u: a layer without its weights and bias, or one too many", i);
            goto done;
        }
        int wi = (int32_t)le32(b + ia + 4), bi = (int32_t)le32(b + ia + 8);
        if (wi < 0 || (uint32_t)wi >= f.ntensors || f.deq[wi] < 0) {
            seterr(err, errcap, "layer %d: weights that are not a float16 constant", layer);
            goto done;
        }
        tensor wt;
        if (get_tensor(&f, f.deq[wi], &wt) < 0) goto done;
        if (wt.ndim != 4 || wt.dims[1] != wt.dims[2] || wt.dims[1] < 1 || wt.dims[1] > 7) {
            seterr(err, errcap, "layer %d: weights of other than a square window", layer);
            goto done;
        }
        int kind = code == OP_CONV ? SG_CONV : code == OP_DEPTHWISE ? SG_DEPTHWISE : SG_TRANSPOSED;
        int kk = wt.dims[1], cout, cin, stride;
        if (kind == SG_DEPTHWISE) { cout = cin = wt.dims[3]; if (wt.dims[0] != 1) goto shape; }
        else { cout = wt.dims[0]; cin = wt.dims[3]; }
        if (kind == SG_TRANSPOSED) {
            int64_t co = fb_ref(&op, 5);    /* custom_options: TfLiteTransposeConvParams */
            uint32_t cl = co > 0 ? le32(b + co) : 0;
            if (co <= 0 || cl != 12 || cl > n - (size_t)co - 4 || le32(b + co + 4) != 1 || le32(b + co + 8) != 2 ||
                le32(b + co + 12) != 2) {
                seterr(err, errcap, "layer %d: a transposed convolution other than SAME at stride 2", layer);
                goto done;
            }
            stride = 2;
        } else {
            if (!have_opt) goto shape;
            int same = fb_int(&opt, 0, 1, 0, &bad) == 0;
            int sw = (int)fb_int(&opt, 1, 4, 0, &bad), sh = (int)fb_int(&opt, 2, 4, 0, &bad);
            int act = (int)fb_int(&opt, kind == SG_CONV ? 3 : 4, 1, 0, &bad);
            int dmul = kind == SG_DEPTHWISE ? (int)fb_int(&opt, 3, 4, 0, &bad) : 1;
            int dil = kind == SG_CONV ? 4 : 5;
            int dw = (int)fb_int(&opt, dil, 4, 1, &bad), dh = (int)fb_int(&opt, dil + 1, 4, 1, &bad);
            stride = sw;
            /* a 1x1 layer at stride 1 pads nothing either way */
            if (sw != sh || act != 0 || dmul != 1 || dw != 1 || dh != 1 || (!same && !(kk == 1 && sw == 1))) {
                seterr(err, errcap, "layer %d: settings other than the network's (SAME, no activation, no dilation)", layer);
                goto done;
            }
        }
        const uint8_t *wdata, *bdata;
        int bdims[1] = { cout };
        if (f16_const(&f, wi, 4, wt.dims, &wdata, layer) < 0 || f16_const(&f, bi, 1, bdims, &bdata, layer) < 0)
            goto done;
        uint8_t r[8] = { (uint8_t)kind, (uint8_t)kk, (uint8_t)kk, (uint8_t)stride,
                         (uint8_t)cin, (uint8_t)(cin >> 8), (uint8_t)cout, (uint8_t)(cout >> 8) };
        if (put(&rec, r, sizeof r) < 0) goto oom;
        /* the weights, [cout][kh][kw][cin] to [kh][kw][cin][cout]; depthwise as it is */
        if (kind == SG_DEPTHWISE) {
            if (put(&val, wdata, (size_t)kk * kk * cout * 2) < 0) goto oom;
            values += (uint32_t)(kk * kk * cout);
        } else {
            for (int t = 0; t < kk * kk; t++)
                for (int ci = 0; ci < cin; ci++)
                    for (int co = 0; co < cout; co++)
                        if (put(&val, wdata + 2 * (((size_t)co * kk * kk + t) * cin + ci), 2) < 0) goto oom;
            values += (uint32_t)(kk * kk * cin * cout);
        }
        if (put(&val, bdata, (size_t)cout * 2) < 0) goto oom;
        values += (uint32_t)cout;
        layer++;
        continue;
    shape:
        seterr(err, errcap, "layer %d: weights or settings of another shape", layer);
        goto done;
    }
    if (bad || k != N_OPS || layer != SG_LAYERS) {
        seterr(err, errcap, bad ? "a table is damaged" : "the graph ends after %d of %d operators, %d of %d layers", k,
               N_OPS, layer, SG_LAYERS);
        goto done;
    }
    {
        outbuf o = { 0 };
        uint8_t h[16];
        memcpy(h, SG_MAGIC, 8);
        for (int i = 0; i < 4; i++) {
            h[8 + i] = (uint8_t)(header_n >> (8 * i));
            h[12 + i] = (uint8_t)(values >> (8 * i));
        }
        if (put(&o, h, 16) < 0 || put(&o, rec.p, rec.len) < 0 || put(&o, val.p, val.len) < 0) {
            free(o.p);
            goto oom;
        }
        /* what the network takes, or not at all */
        sg_model *m = sg_model_load(o.p, o.len, err, errcap);
        if (!m) {
            free(o.p);
            goto done;
        }
        sg_model_free(m);
        *out = o.p;
        *outlen = o.len;
        rc = 0;
    }
    goto done;
oom:
    seterr(err, errcap, "out of memory");
done:
    free(rec.p);
    free(val.p);
    free(codes);
    free(f.deq);
    return rc;
}
