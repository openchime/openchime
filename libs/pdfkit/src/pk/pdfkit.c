/*
 * pdfkit's context: what memory and work a page may take, and the arithmetic that
 * must come out the same everywhere (pdfkit.h).
 */
#include "pk/pdfkit.priv.h"

#include <stdlib.h>

const pk_matrix pk_identity = { 1, 0, 0, 1, 0, 0 };

pk_context *pk_new_context(const pk_limits *l) {
    pk_context *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (l) c->lim = *l;
    if (!c->lim.max_bytes) c->lim.max_bytes = (size_t)256 << 20;
    if (!c->lim.max_depth) c->lim.max_depth = 64;
    if (!c->lim.max_pixels) c->lim.max_pixels = 64u * 1000 * 1000;
    if (!c->lim.max_work) c->lim.max_work = 64u * 1000 * 1000;
    return c;
}
void pk_drop_context(pk_context *c) { free(c); }
uint64_t pk_work_done(const pk_context *c) { return c->work; }
size_t pk_bytes_held(const pk_context *c) { return c->held; }
void pk_set_data(pk_context *c, pk_data find, void *ctx) { c->data = find; c->data_ctx = ctx; }

pk_err pk_fail(pk_context *c, pk_err e) { if (!c->err) c->err = e; return e; }
pk_err pk_take_error(pk_context *c) { pk_err e = c->err; c->err = PK_OK; return e; }

int pk_ok(pk_context *c) {
    if (c->err) return 0;
    if (c->work++ >= c->lim.max_work) { pk_fail(c, PK_E_WORK); return 0; }
    if (c->lim.stop && (c->work & 63) == 1 && c->lim.stop(c->lim.stop_ctx)) { pk_fail(c, PK_E_STOPPED); return 0; }
    return 1;
}

/* As many steps as the work is worth: a row a million wide is not one of nine. */
int pk_spend(pk_context *c, size_t pixels) {
    for (size_t n = pixels / 2048 + 1; n && !c->err; n--) if (!pk_ok(c)) return 0;
    return !c->err;
}

const uint8_t *pk_find(const uint8_t *p, size_t n, const void *what, size_t wn) {
    const uint8_t *e = p + n, first = wn ? *(const uint8_t *)what : 0;
    while (wn && (size_t)(e - p) >= wn && (p = memchr(p, first, (size_t)(e - p) - wn + 1))) { if (memcmp(p, what, wn) == 0) return p; p++; }
    return NULL;
}

/* --- memory ---------------------------------------------------------------------------------- */

/* Each allocation says its size in front of it, so what is held is known. */
typedef union { size_t n; long double align; } head;

void *pk_realloc(pk_context *c, void *p, size_t n) {
    head *h = p ? (head *)p - 1 : NULL;
    size_t was = h ? h->n : 0;
    if (n > c->lim.max_bytes || c->held - was > c->lim.max_bytes - n) { pk_fail(c, PK_E_MEMORY); return NULL; }
    head *g = realloc(h, sizeof *g + n);
    if (!g) { pk_fail(c, PK_E_MEMORY); return NULL; }
    g->n = n;
    c->held = c->held - was + n;
    return g + 1;
}
void *pk_malloc(pk_context *c, size_t n) { return pk_realloc(c, NULL, n ? n : 1); }
void *pk_calloc(pk_context *c, size_t n, size_t size) {
    if (size && n > c->lim.max_bytes / size) { pk_fail(c, PK_E_MEMORY); return NULL; }
    void *p = pk_malloc(c, n * size);
    if (p) memset(p, 0, n * size);
    return p;
}
void pk_free(pk_context *c, void *p) {
    if (!p) return;
    head *h = (head *)p - 1;
    c->held -= h->n;
    free(h);
}

struct pk_block { struct pk_block *next; size_t used, cap; long double d[]; };

void *pk_aalloc(pk_arena *a, size_t n) {
    struct pk_block *b = a->blocks;
    n = (n + sizeof(long double) - 1) / sizeof(long double) * sizeof(long double);
    if (!n) n = sizeof(long double);
    if (!b || b->cap - b->used < n) {
        size_t cap = n > 16384 ? n : 16384;
        if (n > a->ctx->lim.max_bytes || !(b = pk_malloc(a->ctx, sizeof *b + cap))) { pk_fail(a->ctx, PK_E_MEMORY); return NULL; }
        b->used = 0;
        b->cap = cap;
        /* A large one goes behind the block being filled, which still has room. */
        if (n > 4096 && a->blocks) { b->next = a->blocks->next; a->blocks->next = b; }
        else { b->next = a->blocks; a->blocks = b; }
    }
    void *p = (char *)b->d + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}
void pk_arena_drop(pk_arena *a) {
    while (a->blocks) { struct pk_block *b = a->blocks; a->blocks = b->next; pk_free(a->ctx, b); }
}

int pk_buf_add(pk_context *c, pk_buf *b, const void *d, size_t n) {
    if (b->cap - b->n < n) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap - b->n < n) { if (cap > SIZE_MAX / 2) { pk_fail(c, PK_E_MEMORY); return -1; } cap *= 2; }
        /* Near the cap, half of what is left, or what is needed. */
        size_t left = c->held < c->lim.max_bytes ? c->lim.max_bytes - c->held : 0;
        if (cap - b->cap > left) cap = b->cap + left / 2 > b->n + n ? b->cap + left / 2 : b->n + n;
        uint8_t *p = pk_realloc(c, b->p, cap);
        if (!p) return -1;
        b->p = p;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
    return 0;
}
int pk_buf_byte(pk_context *c, pk_buf *b, int v) {
    if (b->n < b->cap) { b->p[b->n++] = (uint8_t)v; return 0; }
    uint8_t x = (uint8_t)v;
    return pk_buf_add(c, b, &x, 1);
}
void pk_buf_drop(pk_context *c, pk_buf *b) { pk_free(c, b->p); memset(b, 0, sizeof *b); }

/* --- arithmetic -------------------------------------------------------------------------------- */

double pk_floor(double x) {
    if (!(x > -9e15 && x < 9e15)) return x;
    double t = (double)(int64_t)x;
    return t > x ? t - 1 : t;
}
int pk_int(double v) { return v != v ? 0 : v >= INT_MAX ? INT_MAX : v <= INT_MIN ? INT_MIN : (int)v; }

#define PI 3.14159265358979323846

double pk_sqrt(double x) { return x > 0 ? __builtin_sqrt(x) : 0; }        /* one rounding, by the standard */

double pk_sin(double x) {
    if (!(x > -1e9 && x < 1e9)) return 0;
    double k = pk_floor(x / PI + 0.5);
    x -= k * PI;
    double s = x * x, r = x * (1 + s * (-1.0 / 6 + s * (1.0 / 120 + s * (-1.0 / 5040 + s * (1.0 / 362880 + s * (-1.0 / 39916800 + s * (1.0 / 6227020800.0 - s / 1307674368000.0)))))));
    return ((int64_t)k & 1) ? -r : r;
}
double pk_cos(double x) { return pk_sin(x + PI / 2); }

static double atan01(double t) {                                             /* 0 <= t <= 1 */
    double base = 0;
    if (t > 0.41421356237309503) { t = (t - 1) / (t + 1); base = PI / 4; }   /* to within tan(pi/8) */
    double s = t * t, r = 0;
    for (int k = 25; k >= 1; k -= 2) r = ((k / 2) & 1 ? -1.0 : 1.0) / k + s * r;
    return base + t * r;
}
double pk_atan2(double y, double x) {
    double ax = x < 0 ? -x : x, ay = y < 0 ? -y : y, r;
    if (ax == 0 && ay == 0) return 0;
    r = ay <= ax ? atan01(ay / ax) : PI / 2 - atan01(ax / ay);
    if (x < 0) r = PI - r;
    return y < 0 ? -r : r;
}

#define LN2 0.69314718055994530942
double pk_exp(double x) {
    if (x != x || x < -700) return 0;
    if (x > 700) x = 700;
    double k = pk_floor(x / LN2 + 0.5), r = x - k * LN2, t = 1, s = 1;
    for (int i = 1; i < 16; i++) { t = t * r / i; s += t; }
    int n = (int)k;
    double two = n < 0 ? 0.5 : 2;
    for (n = n < 0 ? -n : n; n; n >>= 1) { if (n & 1) s *= two; two *= two; }
    return s;
}
double pk_log(double x) {
    if (!(x > 0)) return -700;
    int k = 0;
    while (x > 1.4142135623730951 && k < 2000) { x *= 0.5; k++; }
    while (x < 0.70710678118654752 && k > -2000) { x *= 2; k--; }
    double t = (x - 1) / (x + 1), s = t * t, r = 0;
    for (int i = 21; i >= 1; i -= 2) r = 1.0 / i + s * r;
    return 2 * t * r + k * LN2;
}
double pk_pow(double x, double y) {
    if (y == 0) return 1;
    if (!(x > 0)) {
        if (x == 0 || y != pk_floor(y)) return 0;
        double r = pk_exp(y * pk_log(-x));
        return ((int64_t)y & 1) ? -r : r;
    }
    return y == 1 ? x : pk_exp(y * pk_log(x));
}

/* --- matrices ------------------------------------------------------------------------------------- */

pk_matrix pk_concat(pk_matrix m, pk_matrix n) {
    return (pk_matrix){ m.a * n.a + m.b * n.c, m.a * n.b + m.b * n.d, m.c * n.a + m.d * n.c, m.c * n.b + m.d * n.d, m.e * n.a + m.f * n.c + n.e, m.e * n.b + m.f * n.d + n.f };
}
pk_matrix pk_scale(double sx, double sy) { return (pk_matrix){ sx, 0, 0, sy, 0, 0 }; }
pk_matrix pk_invert(pk_matrix m, int *ok) {
    double det = m.a * m.d - m.b * m.c;
    int good = (det > 1e-30 || det < -1e-30) && det == det && det < 1e30 && det > -1e30;
    if (ok) *ok = good;
    if (!good) return pk_identity;
    double i = 1 / det;
    pk_matrix r = { m.d * i, -m.b * i, -m.c * i, m.a * i, 0, 0 };
    r.e = -(m.e * r.a + m.f * r.c);
    r.f = -(m.e * r.b + m.f * r.d);
    return r;
}
pk_rect pk_rect_by(pk_rect r, pk_matrix m) {
    pk_rect o = { 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        double x, y;
        pk_apply(m, i & 1 ? r.x1 : r.x0, i & 2 ? r.y1 : r.y0, &x, &y);
        if (!i || x < o.x0) o.x0 = x;
        if (!i || x > o.x1) o.x1 = x;
        if (!i || y < o.y0) o.y0 = y;
        if (!i || y > o.y1) o.y1 = y;
    }
    return o;
}
pk_rect pk_intersect(pk_rect a, pk_rect b) {
    if (b.x0 > a.x0) a.x0 = b.x0;
    if (b.y0 > a.y0) a.y0 = b.y0;
    if (b.x1 < a.x1) a.x1 = b.x1;
    if (b.y1 < a.y1) a.y1 = b.y1;
    return a;
}
