/*
 * OpenChime — segkit's blur: an I420 frame's background blurred, its person
 * kept (segkit.h).
 *
 * Every SG_MASK_EVERY-th frame is shrunk to the model's 256 x 144 (bilinear on
 * luma, the nearest sample on chroma, then BT.601 to RGB) and its mask made.
 * Then, per plane: a copy box-blurred twice across and twice down with running
 * sums, the mask resized to the plane with half-pixel centres in fixed point,
 * and each pixel mixed, out = (a * pixel + (256 - a) * blurred) / 256, a from
 * the mask (0..256), so where the mask is wholly person the pixel is kept
 * exactly. Integer arithmetic throughout but the network.
 */
#include "sg/segkit.h"

#include <stdlib.h>
#include <string.h>

struct sg_blur {
    sg_net *net;
    float in[SG_W * SG_H * 3];
    float mask[SG_W * SG_H];
    uint8_t m8[SG_W * SG_H];      /* the mask, 0..255 */
    int have_mask;
    int since;                    /* frames since the mask was made */
    int w, h;                     /* the frame size the buffers are for */
    uint8_t *tmp;                 /* a blurred plane */
    uint8_t *line;                /* a row or column */
    int32_t *tab;                 /* the mask's resize tables, below */
};

sg_blur *sg_blur_new(const sg_model *m) {
    if (!m) return NULL;
    sg_blur *b = calloc(1, sizeof *b);
    if (!b || !(b->net = sg_net_new(m))) {
        free(b);
        return NULL;
    }
    return b;
}

void sg_blur_free(sg_blur *b) {
    if (!b) return;
    sg_net_free(b->net);
    free(b->tmp);
    free(b->line);
    free(b->tab);
    free(b);
}

const float *sg_blur_mask(const sg_blur *b) { return b && b->have_mask ? b->mask : NULL; }

static uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* The frame at the model's size, as its input: luma bilinear with half-pixel
 * centres, chroma the sample nearest, BT.601 studio range to RGB in 0..1. */
static void shrink(sg_blur *b, const uint8_t *y, int ys, const uint8_t *u, int us, const uint8_t *v, int vs, int w,
                   int h) {
    for (int my = 0; my < SG_H; my++) {
        int fy = (int)(((int64_t)(2 * my + 1) * h * 128) / SG_H) - 128;      /* in 1/256 of a row */
        if (fy < 0) fy = 0;
        int y0 = fy >> 8, y1 = y0 + 1 < h ? y0 + 1 : h - 1, dy = fy & 255;
        int cy = ((my * 2 + 1) * h / SG_H) / 4;
        for (int mx = 0; mx < SG_W; mx++) {
            int fx = (int)(((int64_t)(2 * mx + 1) * w * 128) / SG_W) - 128;
            if (fx < 0) fx = 0;
            int x0 = fx >> 8, x1 = x0 + 1 < w ? x0 + 1 : w - 1, dx = fx & 255;
            int top = y[y0 * ys + x0] * (256 - dx) + y[y0 * ys + x1] * dx;
            int bot = y[y1 * ys + x0] * (256 - dx) + y[y1 * ys + x1] * dx;
            int yy = (top * (256 - dy) + bot * dy + 32768) >> 16;
            int cx = ((mx * 2 + 1) * w / SG_W) / 4;
            int cu = u[cy * us + cx] - 128, cv = v[cy * vs + cx] - 128, c = (yy - 16) * 298;
            float *p = b->in + ((size_t)my * SG_W + mx) * 3;
            p[0] = (float)clamp8((c + 409 * cv + 128) >> 8) / 255.0f;
            p[1] = (float)clamp8((c - 100 * cu - 208 * cv + 128) >> 8) / 255.0f;
            p[2] = (float)clamp8((c + 516 * cu + 128) >> 8) / 255.0f;
        }
    }
}

/* One box pass of radius r over n values `step` apart, in place (`line` a
 * copy of them): each the mean of the 2r + 1 around it, the ends repeated. */
static void box(uint8_t *p, int n, int step, int r, uint8_t *line) {
    for (int i = 0; i < n; i++) line[i] = p[(size_t)i * step];
    uint32_t inv = 65536u / (uint32_t)(2 * r + 1);
    uint32_t sum = (uint32_t)(r + 1) * line[0];
    for (int i = 1; i <= r; i++) sum += line[i < n ? i : n - 1];
    for (int i = 0; i < n; i++) {
        p[(size_t)i * step] = (uint8_t)((sum * inv + 32768u) >> 16);
        int add = i + r + 1, sub = i - r;
        sum += line[add < n ? add : n - 1];
        sum -= line[sub > 0 ? sub : 0];
    }
}

/* The resize tables for a plane of w x h: per column x0, x1 and the weight of
 * x1 (0..256), then the same per row. */
static void tables(int32_t *t, int w, int h) {
    for (int i = 0; i < w + h; i++) {
        int n = i < w ? w : h, o = i < w ? i : i - w, src = i < w ? SG_W : SG_H;
        int f = (int)(((int64_t)(2 * o + 1) * src * 128) / n) - 128;
        if (f < 0) f = 0;
        int i0 = f >> 8;
        t[3 * i] = i0;
        t[3 * i + 1] = i0 + 1 < src ? i0 + 1 : src - 1;
        t[3 * i + 2] = f & 255;
    }
}

/* One plane: blur a copy, then mix it with the plane through the mask. */
static void plane(sg_blur *b, uint8_t *p, int s, int w, int h, int r, const int32_t *t) {
    uint8_t *q = b->tmp;
    for (int y = 0; y < h; y++) memcpy(q + (size_t)y * w, p + (size_t)y * s, (size_t)w);
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < h; y++) box(q + (size_t)y * w, w, 1, r, b->line);
        for (int x = 0; x < w; x++) box(q + x, h, w, r, b->line);
    }
    const int32_t *ty = t + 3 * w;
    for (int y = 0; y < h; y++) {
        const uint8_t *m0 = b->m8 + (size_t)ty[3 * y] * SG_W, *m1 = b->m8 + (size_t)ty[3 * y + 1] * SG_W;
        int dy = ty[3 * y + 2];
        uint8_t *row = p + (size_t)y * s;
        const uint8_t *bl = q + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            int x0 = t[3 * x], x1 = t[3 * x + 1], dx = t[3 * x + 2];
            int top = m0[x0] * (256 - dx) + m0[x1] * dx, bot = m1[x0] * (256 - dx) + m1[x1] * dx;
            int a = (top * (256 - dy) + bot * dy + 32768) >> 16;       /* 0..255 */
            a += a >> 7;                                               /* 0..256 */
            row[x] = (uint8_t)((a * row[x] + (256 - a) * bl[x] + 128) >> 8);
        }
    }
}

int sg_blur_i420(sg_blur *b, uint8_t *y, int ys, uint8_t *u, int us, uint8_t *v, int vs, int w, int h,
                 int strength, sg_counts *c) {
    static const int share[] = { [SG_BLUR_LIGHT] = 80, [SG_BLUR_MEDIUM] = 40, [SG_BLUR_HEAVY] = 20 };
    if (w < 2 || h < 2 || strength < SG_BLUR_LIGHT || strength > SG_BLUR_HEAVY) return -1;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (w != b->w || h != b->h) {
        uint8_t *tmp = malloc((size_t)w * h), *line = malloc((size_t)(w > h ? w : h));
        int32_t *tab = malloc(sizeof *tab * 3 * (size_t)(w + h + cw + ch));
        if (!tmp || !line || !tab) {
            free(tmp);
            free(line);
            free(tab);
            return -1;
        }
        free(b->tmp);
        free(b->line);
        free(b->tab);
        b->tmp = tmp;
        b->line = line;
        b->tab = tab;
        tables(tab, w, h);
        tables(tab + 3 * (w + h), cw, ch);
        b->w = w;
        b->h = h;
        b->have_mask = 0;
    }
    if (!b->have_mask || ++b->since >= SG_MASK_EVERY) {
        shrink(b, y, ys, u, us, v, vs, w, h);
        sg_mask(b->net, b->in, b->mask, c ? &c->macs : NULL);
        for (int i = 0; i < SG_W * SG_H; i++) b->m8[i] = (uint8_t)(b->mask[i] * 255.0f + 0.5f);
        b->have_mask = 1;
        b->since = 0;
        if (c) c->masks++;
    }
    int r = w / share[strength] > 1 ? w / share[strength] : 1, rc = r / 2 > 1 ? r / 2 : 1;
    plane(b, y, ys, w, h, r, b->tab);
    plane(b, u, us, cw, ch, rc, b->tab + 3 * (w + h));
    plane(b, v, vs, cw, ch, rc, b->tab + 3 * (w + h));
    if (c) c->px_ops += (uint64_t)SG_BLUR_OPS_PER_PX * ((uint64_t)w * h + 2 * (uint64_t)cw * ch);
    return 0;
}
