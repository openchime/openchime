/*
 * Filling: the exact area of a shape in each pixel, summed along its edges, so a shape is
 * as smooth as 256 levels allow and an edge two shapes share leaves no seam when they
 * are filled together.
 */
#include "pk/pdfkit.priv.h"

pk_irect pk_iround(pk_rect r) {
    pk_irect i = { pk_int(pk_floor(pk_clamp(r.x0, -1e9, 1e9))), pk_int(pk_floor(pk_clamp(r.y0, -1e9, 1e9))), pk_int(-pk_floor(-pk_clamp(r.x1, -1e9, 1e9))), pk_int(-pk_floor(-pk_clamp(r.y1, -1e9, 1e9))) };
    return i;
}
pk_irect pk_iand(pk_irect a, pk_irect b) {
    if (b.x0 > a.x0) a.x0 = b.x0;
    if (b.y0 > a.y0) a.y0 = b.y0;
    if (b.x1 < a.x1) a.x1 = b.x1;
    if (b.y1 < a.y1) a.y1 = b.y1;
    if (a.x1 < a.x0) a.x1 = a.x0;
    if (a.y1 < a.y0) a.y1 = a.y0;
    return a;
}

/* Nonzero winding needs to know which side each edge turns, pixel by pixel, and the area
 * sum alone only says how much: so each pixel row is cut into 16 lines, and each line's
 * crossings are walked with the winding in hand, their ends to 1/256 of a pixel. */
#define SUB 16

typedef struct { int32_t x; int32_t dir; } cross;
typedef struct { double x0, y0, y1, step; int dir; int next; } edge;                  /* downward; `step` to the right for each down */
/* Letters are most of what is filled, and small: what they need is on the stack. */
#define FEW 96
typedef struct { pk_context *c; edge *e; int n, cap; double top, bottom; edge few[FEW]; } edges;

static void edge_add(edges *s, double x0, double y0, double x1, double y1) {
    int dir = 1;
    if (y0 == y1) return;
    if (y0 > y1) { double t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; dir = -1; }
    if (y1 <= s->top || y0 >= s->bottom) return;
    if (s->n == s->cap) {
        int cap = s->cap * 4;
        edge *g = cap > 1 << 26 ? NULL : pk_realloc(s->c, s->e == s->few ? NULL : s->e, (size_t)cap * sizeof *g);
        if (!g) { pk_fail(s->c, PK_E_MEMORY); return; }
        if (s->e == s->few) memcpy(g, s->few, sizeof s->few);
        s->e = g;
        s->cap = cap;
    }
    s->e[s->n++] = (edge){ x0, y0, y1, (x1 - x0) / (y1 - y0), dir, -1 };
}

static void curve(edges *s, double x0, double y0, const double *q) {
    double ux = 3 * q[0] - 2 * x0 - q[4], uy = 3 * q[1] - 2 * y0 - q[5], vx = 3 * q[2] - 2 * q[4] - x0, vy = 3 * q[3] - 2 * q[5] - y0;
    ux *= ux; uy *= uy; vx *= vx; vy *= vy;
    double e = (ux > vx ? ux : vx) + (uy > vy ? uy : vy), px = x0, py = y0;
    int n = (int)pk_clamp(pk_sqrt(pk_sqrt(e) / 0.25) + 1, 1, 500);       /* within a sixteenth of a pixel */
    for (int i = 1; i <= n; i++) {
        double t = (double)i / n, r = 1 - t, a = r * r * r, b = 3 * r * r * t, c = 3 * r * t * t, d = t * t * t;
        double x = i == n ? q[4] : a * x0 + b * q[0] + c * q[2] + d * q[4], y = i == n ? q[5] : a * y0 + b * q[1] + c * q[3] + d * q[5];
        edge_add(s, px, py, x, y);
        px = x; py = y;
    }
}

/* `n` crossings by x: near in order already, for a line is like the one above it. */
static void sort(cross *v, int n) {
    if (n > 24) {                                             /* a heap, so no shape makes it slow */
        for (int i = n / 2 - 1; i >= 0; i--) for (int r = i; ; ) { int c = 2 * r + 1; if (c >= n) break; if (c + 1 < n && v[c + 1].x > v[c].x) c++; if (v[r].x >= v[c].x) break; cross t = v[r]; v[r] = v[c]; v[c] = t; r = c; }
        for (int m = n - 1; m > 0; m--) { cross t = v[0]; v[0] = v[m]; v[m] = t; for (int r = 0; ; ) { int c = 2 * r + 1; if (c >= m) break; if (c + 1 < m && v[c + 1].x > v[c].x) c++; if (v[r].x >= v[c].x) break; t = v[r]; v[r] = v[c]; v[c] = t; r = c; } }
        return;
    }
    for (int i = 1; i < n; i++) { cross t = v[i]; int k = i; for (; k > 0 && v[k - 1].x > t.x; k--) v[k] = v[k - 1]; v[k] = t; }
}

static void span(int32_t *acc, int w, int32_t a, int32_t b) {          /* a..b in 1/256 pixels, from the box's left */
    if (a < 0) a = 0;
    if (b > w << 8) b = w << 8;
    if (b <= a) return;
    int p = a >> 8, q = b >> 8;
    if (p == q) { acc[2 * p] += b - a; return; }
    acc[2 * p] += 256 - (a & 255);
    if (q > p + 1) { acc[2 * (p + 1) + 1] += 256; acc[2 * q + 1] -= 256; }       /* the whole ones between, as a running sum */
    if (b & 255) acc[2 * q] += b & 255;
}

static inline int32_t down(double v) { int32_t i = (int32_t)v; return i - (i > v); }      /* pk_floor, for what is known to be small */
static inline cross crossing(const edge *e, double y, int left, int w) { return (cross){ down(pk_clamp(e->x0 + (y - e->y0) * e->step - left, -1, w + 1) * 256 + 0.5), e->dir }; }

int pk_fill_mask(pk_context *c, const pk_path *p, pk_matrix m, int evenodd, pk_irect clip, pk_mask *out) {
    memset(out, 0, sizeof *out);
    pk_irect box = pk_iand(pk_iround(pk_bound_path(p, m)), clip);
    out->box = box;
    int w = box.x1 - box.x0, h = box.y1 - box.y0;
    if (!p->n_cmd || w <= 0 || h <= 0) return 0;
    edges s;
    s.c = c; s.e = s.few; s.n = 0; s.cap = FEW; s.top = box.y0; s.bottom = box.y1;
    double x = 0, y = 0, sx = 0, sy = 0;
    int k = 0;
    for (int i = 0; i < p->n_cmd; i++) {
        double q[6];
        int n = p->cmd[i] == PK_CURVE ? 3 : p->cmd[i] == PK_CLOSE ? 0 : 1;
        for (int z = 0; z < n; z++, k += 2) pk_apply(m, p->xy[k], p->xy[k + 1], &q[2 * z], &q[2 * z + 1]);
        for (int z = 0; z < 2 * n; z++) q[z] = q[z] != q[z] ? 0 : pk_clamp(q[z], -1e8, 1e8);
        if (p->cmd[i] == PK_MOVE || p->cmd[i] == PK_CLOSE) { edge_add(&s, x, y, sx, sy); if (n) { sx = q[0]; sy = q[1]; } x = sx; y = sy; }
        else if (p->cmd[i] == PK_LINE) { edge_add(&s, x, y, q[0], q[1]); x = q[0]; y = q[1]; }
        else { curve(&s, x, y, q); x = q[4]; y = q[5]; }
        if ((i & 255) == 255 && !pk_ok(c)) break;
    }
    edge_add(&s, x, y, sx, sy);
    /* The edges by the row they begin in; those a row crosses, in a list that lives on. */
    const size_t n_acc = (size_t)(w + 2) * 2, 
        /* A line's crossings each have room of their own, unless the shape is vast: then a line at a time. */
        lanes = s.n <= 4096 ? SUB : 1, need = n_acc * sizeof(int32_t) + (size_t)(s.n + 1) * (lanes * sizeof(cross) + sizeof(int)) + (size_t)h * sizeof(int);
    int32_t few[8192], *mem = need <= sizeof few ? few : pk_malloc(c, need);
    int n_live = 0, rc = -1;
    uint8_t *v = (size_t)w > c->lim.max_pixels / (size_t)h ? (pk_fail(c, PK_E_MEMORY), NULL) : pk_calloc(c, (size_t)w * (size_t)h, 1);
    if (!mem || !v || c->err) goto done;
    int32_t *acc = mem;
    cross *cr = (cross *)(acc + n_acc);
    int *live = (int *)(cr + lanes * (size_t)(s.n + 1)), *rows = live + s.n + 1;
    memset(acc, 0, n_acc * sizeof *acc);
    for (int i = 0; i < h; i++) rows[i] = -1;
    for (int i = s.n - 1; i >= 0; i--) { int r = s.e[i].y0 <= box.y0 ? 0 : (int)pk_floor(s.e[i].y0) - box.y0; if (r >= h) continue; s.e[i].next = rows[r]; rows[r] = i; }
    for (int r = 0; r < h; r++) {
        if (!pk_ok(c)) goto done;
        for (int i = rows[r]; i >= 0; i = s.e[i].next) live[n_live++] = i;
        if (!n_live) continue;
        int had[SUB] = { 0 };
        const double top = box.y0 + r;
        if (lanes > 1) for (int i = 0; i < n_live; i++) {
            /* Only the lines an edge crosses: from the first at or below its top to the last above its foot. */
            const edge *e = &s.e[live[i]];
            int l = e->y0 <= top ? 0 : (int)((e->y0 - top) * SUB);
            for (; l < SUB && top + (l + 0.5) / SUB < e->y0; l++) { }
            for (double yy; l < SUB && (yy = top + (l + 0.5) / SUB) < e->y1; l++) cr[(size_t)l * (size_t)(s.n + 1) + (size_t)had[l]++] = crossing(e, yy, box.x0, w);
        }
        for (int l = 0; l < SUB; l++) {
            cross *line = lanes > 1 ? cr + (size_t)l * (size_t)(s.n + 1) : cr;
            int n = had[l];
            if (lanes == 1) { double yy = top + (l + 0.5) / SUB; for (int i = 0; i < n_live; i++) { const edge *e = &s.e[live[i]]; if (yy >= e->y0 && yy < e->y1) line[n++] = crossing(e, yy, box.x0, w); } }
            sort(line, n);
            int wind = 0;
            for (int i = 0; i + 1 < n; i++) { wind += evenodd ? 1 : line[i].dir; if (evenodd ? wind & 1 : wind != 0) span(acc, w, line[i].x, line[i + 1].x); }
        }
        uint8_t *o = v + (size_t)r * (size_t)w;
        int32_t run = 0;
        for (int i = 0; i < w; i++) {
            run += acc[2 * i + 1];
            int32_t t = run + acc[2 * i];
            o[i] = (uint8_t)(t >= 256 * SUB ? 255 : (t * 255 + 128 * SUB) / (256 * SUB));
        }
        memset(acc, 0, (size_t)(w + 2) * 2 * sizeof *acc);
        int keep = 0;
        for (int i = 0; i < n_live; i++) if (s.e[live[i]].y1 > box.y0 + r + 1) live[keep++] = live[i];
        n_live = keep;
    }
    rc = 0;
    out->v = v;
    v = NULL;
done:
    if (s.e != s.few) pk_free(c, s.e);
    if (mem != few) pk_free(c, mem);
    pk_free(c, v);
    return rc;
}
