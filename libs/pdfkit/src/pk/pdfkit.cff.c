/*
 * Compact Font Format (Adobe Technical Notes 5176 and 5177): its dictionaries, its
 * charsets and encodings, CID-keyed fonts, and Type 2 charstrings as outlines.
 */
#include "pk/pdfkit.priv.h"

typedef struct { const uint8_t *p; size_t n; } span;
typedef struct { span s; int count, osz; size_t data; } indx;
typedef struct { double defw, nomw; indx subrs; pk_matrix m; int has_m; } priv;
typedef struct {
    span f;
    uint8_t *own;
    indx strings, gsubrs, chars;
    uint16_t *sid;                       /* by glyph: a name's, or a CID */
    uint16_t enc[256];                   /* code to glyph */
    int cid, n_fd, std_enc;
    uint8_t *fd;
    priv *pr;
    pk_matrix m;
} cff;

static int at8(span s, size_t o) { return o < s.n ? s.p[o] : 0; }
static int at16(span s, size_t o) { return at8(s, o) << 8 | at8(s, o + 1); }

static indx idx(span s, size_t *at) {
    indx x = { s, 0, 1, 0 };
    if (*at + 2 > s.n) return x;
    x.count = at16(s, *at);
    if (!x.count) { *at += 2; return x; }
    x.osz = at8(s, *at + 2);
    x.s.p = s.p + *at;
    x.s.n = s.n - *at;
    x.data = 3 + ((size_t)x.count + 1) * (size_t)x.osz - 1;
    if (x.osz < 1 || x.osz > 4 || x.data > x.s.n) { x.count = 0; *at = s.n; return x; }
    size_t end = 0;
    for (int i = 0; i < x.osz; i++) end = end << 8 | (size_t)at8(x.s, 3 + (size_t)x.count * (size_t)x.osz + (size_t)i);
    *at += x.data + end;
    if (*at > s.n) *at = s.n;
    return x;
}
static span item(const indx *x, int i) {
    span none = { NULL, 0 };
    size_t a = 0, b = 0;
    if (i < 0 || i >= x->count) return none;
    for (int k = 0; k < x->osz; k++) { a = a << 8 | (size_t)at8(x->s, 3 + (size_t)i * (size_t)x->osz + (size_t)k); b = b << 8 | (size_t)at8(x->s, 3 + ((size_t)i + 1) * (size_t)x->osz + (size_t)k); }
    a += x->data; b += x->data;
    return a <= b && b <= x->s.n ? (span){ x->s.p + a, b - a } : none;
}

/* The operands before operator `op` (12 << 8 | x for the two-byte ones) in a dictionary. */
static int dict(span d, int op, double *v, int max) {
    double st[48];
    int n = 0;
    for (size_t i = 0; i < d.n; ) {
        int b = d.p[i++];
        if (b <= 21) {
            if (b == 12) b = 12 << 8 | at8(d, i++);
            if (b == op) { int k = n < max ? n : max; for (int j = 0; j < k; j++) v[j] = st[j]; return k ? k : -1; }
            n = 0;
        } else if (b == 30) {
            double r = 0, f = 0.1;
            int neg = 0, dot = 0, ex = 0, es = 1, e = 0;
            for (int done = 0; !done && i < d.n; i++) for (int h = 4; h >= 0 && !done; h -= 4) {
                int c = d.p[i] >> h & 15;
                if (c == 15) done = 1;
                else if (c == 14) neg = 1;
                else if (c == 10) dot = 1;
                else if (c == 11) ex = 1;
                else if (c == 12) { ex = 1; es = -1; }
                else if (c < 10) { if (ex) { if (e < 1000) e = e * 10 + c; } else if (dot) { r += c * f; f *= 0.1; } else r = r * 10 + c; }
            }
            for (; e > 0; e--) r = es > 0 ? r * 10 : r / 10;
            if (n < 48) st[n++] = neg ? -r : r;
        } else {
            int x = 0;
            if (b == 28) { x = (int16_t)at16(d, i); i += 2; }
            else if (b == 29) { x = (int)((uint32_t)at16(d, i) << 16 | (uint32_t)at16(d, i + 2)); i += 4; }
            else if (b >= 32 && b <= 246) x = b - 139;
            else if (b >= 247 && b <= 250) x = (b - 247) * 256 + at8(d, i++) + 108;
            else if (b >= 251 && b <= 254) x = -(b - 251) * 256 - at8(d, i++) - 108;
            if (n < 48) st[n++] = x;
        }
    }
    return 0;
}
static double num(span d, int op, double none) { double v; return dict(d, op, &v, 1) > 0 ? v : none; }
static int matrix(span d, pk_matrix *m) { double v[6]; if (dict(d, 12 << 8 | 7, v, 6) != 6) return 0; *m = (pk_matrix){ v[0], v[1], v[2], v[3], v[4], v[5] }; return 1; }

static void private_(cff *f, span top, priv *p) {
    double v[2];
    p->has_m = matrix(top, &p->m);
    if (dict(top, 18, v, 2) != 2 || !(v[0] >= 0) || !(v[1] >= 0) || v[1] > (double)f->f.n) return;
    size_t off = (size_t)v[1], len = v[0] < (double)f->f.n ? (size_t)v[0] : f->f.n;
    span d = { f->f.p + off, len > f->f.n - off ? f->f.n - off : len };
    p->defw = num(d, 20, 0);
    p->nomw = num(d, 21, 0);
    double s = num(d, 19, 0);
    if (s > 0 && s < (double)(f->f.n - off)) { size_t at = off + (size_t)s; p->subrs = idx(f->f, &at); }
}

/* --- Type 2 charstrings ----------------------------------------------------------------------------- */

typedef struct { cff *f; const priv *pr; pk_path *o; pk_matrix m; double st[64], x, y, tr[32]; int n, hints, wide, open, steps; double width; } vm;

static void mv(vm *v, double dx, double dy) { double a, b; if (v->open) pk_closepath(v->o); v->open = 1; v->x += dx; v->y += dy; pk_apply(v->m, v->x, v->y, &a, &b); pk_moveto(v->o, a, b); }
static void ln(vm *v, double dx, double dy) { double a, b; v->x += dx; v->y += dy; pk_apply(v->m, v->x, v->y, &a, &b); pk_lineto(v->o, a, b); }
static void cv(vm *v, double a, double b, double c, double d, double e, double f) {
    double q[6];
    v->x += a; v->y += b; pk_apply(v->m, v->x, v->y, &q[0], &q[1]);
    v->x += c; v->y += d; pk_apply(v->m, v->x, v->y, &q[2], &q[3]);
    v->x += e; v->y += f; pk_apply(v->m, v->x, v->y, &q[4], &q[5]);
    pk_curveto(v->o, q[0], q[1], q[2], q[3], q[4], q[5]);
}
static int glyph(pk_face *face, int g, pk_path *o, double *width, double dx, double dy, int depth);
static int std_glyph(cff *f, int code);

/* A width may come before the first operator's own: it has one more, or one odd. */
static void wide(vm *v, int want) { if (v->wide) return; v->wide = 1; if (v->n > want) { v->width = v->pr->nomw + v->st[0]; memmove(v->st, v->st + 1, (size_t)--v->n * sizeof *v->st); } }

static int run(pk_face *face, vm *v, span s, int depth) {
    if (depth > 12) return -1;
    for (size_t i = 0; i < s.n; ) {
        int b = s.p[i++];
        double *t = v->st;
        if (++v->steps > 200000) return -1;
        if (b >= 32 || b == 28) {
            double x;
            if (b == 28) { x = (int16_t)at16(s, i); i += 2; }
            else if (b <= 246) x = b - 139;
            else if (b <= 250) x = (b - 247) * 256 + at8(s, i++) + 108;
            else if (b <= 254) x = -(b - 251) * 256 - at8(s, i++) - 108;
            else { x = (int32_t)((uint32_t)at16(s, i) << 16 | (uint32_t)at16(s, i + 2)) / 65536.0; i += 4; }
            if (v->n < 64) v->st[v->n++] = x;
            continue;
        }
        int n = v->n;
        switch (b) {
        case 1: case 3: case 18: case 23: wide(v, v->n & ~1); v->hints += v->n / 2; v->n = 0; break;
        case 19: case 20: wide(v, v->n & ~1); v->hints += v->n / 2; v->n = 0; i += (size_t)(v->hints + 7) / 8; break;
        case 21: wide(v, 2); if (v->n >= 2) mv(v, t[0], t[1]); v->n = 0; break;
        case 22: wide(v, 1); if (v->n) mv(v, t[0], 0); v->n = 0; break;
        case 4: wide(v, 1); if (v->n) mv(v, 0, t[0]); v->n = 0; break;
        case 5: for (int k = 0; k + 1 < n; k += 2) ln(v, t[k], t[k + 1]); v->n = 0; break;
        case 6: case 7: for (int k = 0, h = b == 6; k < n; k++, h = !h) ln(v, h ? t[k] : 0, h ? 0 : t[k]); v->n = 0; break;
        case 8: for (int k = 0; k + 5 < n; k += 6) cv(v, t[k], t[k + 1], t[k + 2], t[k + 3], t[k + 4], t[k + 5]); v->n = 0; break;
        case 24: { int k = 0; for (; k + 7 < n; k += 6) cv(v, t[k], t[k + 1], t[k + 2], t[k + 3], t[k + 4], t[k + 5]); if (k + 1 < n) ln(v, t[k], t[k + 1]); v->n = 0; break; }
        case 25: { int k = 0; for (; k + 7 < n; k += 2) ln(v, t[k], t[k + 1]); if (k + 5 < n) cv(v, t[k], t[k + 1], t[k + 2], t[k + 3], t[k + 4], t[k + 5]); v->n = 0; break; }
        case 26: { int k = n & 1; double d = k ? t[0] : 0; for (; k + 3 < n; k += 4, d = 0) cv(v, d, t[k], t[k + 1], t[k + 2], 0, t[k + 3]); v->n = 0; break; }
        case 27: { int k = n & 1; double d = k ? t[0] : 0; for (; k + 3 < n; k += 4, d = 0) cv(v, t[k], d, t[k + 1], t[k + 2], t[k + 3], 0); v->n = 0; break; }
        case 30: case 31:
            for (int k = 0, h = b == 31; k + 3 < n; k += 4, h = !h) {
                double last = n - k == 5 ? t[k + 4] : 0;
                if (h) cv(v, t[k], 0, t[k + 1], t[k + 2], last, t[k + 3]); else cv(v, 0, t[k], t[k + 1], t[k + 2], t[k + 3], last);
            }
            v->n = 0;
            break;
        case 10: case 29: {
            const indx *x = b == 29 ? &v->f->gsubrs : &v->pr->subrs;
            int bias = x->count < 1240 ? 107 : x->count < 33900 ? 1131 : 32768, rc;
            if (!n) return -1;
            span q = item(x, pk_int(t[--v->n]) + bias);
            if (!q.p) return -1;
            if ((rc = run(face, v, q, depth + 1)) != 0) return rc;
            break; }
        case 11: return 0;
        case 14:
            wide(v, v->n >= 4 ? 4 : 0);
            if (v->n >= 4) {                                  /* an accent over a letter, by the standard encoding */
                double ax = t[0], ay = t[1];
                int bg = std_glyph(v->f, pk_int(t[2])), ag = std_glyph(v->f, pk_int(t[3]));
                if (v->open) { pk_closepath(v->o); v->open = 0; }
                if (depth < 10) { glyph(face, bg, v->o, NULL, 0, 0, depth + 8); glyph(face, ag, v->o, NULL, ax, ay, depth + 8); }
            }
            return 1;
        case 12: {
            int e = at8(s, i++);
            #define T(k) (v->n > (k) ? v->st[v->n - 1 - (k)] : 0)
            #define SET(pops, val) do { double r_ = (val); v->n = v->n > (pops) ? v->n - (pops) : 0; if (v->n < 64) v->st[v->n++] = r_; } while (0)
            switch (e) {
            case 35: if (n >= 12) { cv(v, t[0], t[1], t[2], t[3], t[4], t[5]); cv(v, t[6], t[7], t[8], t[9], t[10], t[11]); } v->n = 0; break;
            case 34: if (n >= 7) { cv(v, t[0], 0, t[1], t[2], t[3], 0); cv(v, t[4], 0, t[5], -t[2], t[6], 0); } v->n = 0; break;
            case 36: if (n >= 9) { cv(v, t[0], t[1], t[2], t[3], t[4], 0); cv(v, t[5], 0, t[6], t[7], t[8], -(t[1] + t[3] + t[7])); } v->n = 0; break;
            case 37: if (n >= 11) {
                double dx = t[0] + t[2] + t[4] + t[6] + t[8], dy = t[1] + t[3] + t[5] + t[7] + t[9];
                int h = (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy);
                cv(v, t[0], t[1], t[2], t[3], t[4], t[5]);
                cv(v, t[6], t[7], t[8], t[9], h ? t[10] : -dx, h ? -dy : t[10]);
            } v->n = 0; break;
            case 3: SET(2, T(0) != 0 && T(1) != 0); break;
            case 4: SET(2, T(0) != 0 || T(1) != 0); break;
            case 5: SET(1, T(0) == 0); break;
            case 9: SET(1, T(0) < 0 ? -T(0) : T(0)); break;
            case 10: SET(2, T(1) + T(0)); break;
            case 11: SET(2, T(1) - T(0)); break;
            case 12: SET(2, T(0) != 0 ? T(1) / T(0) : 0); break;
            case 14: SET(1, -T(0)); break;
            case 15: SET(2, T(0) == T(1)); break;
            case 18: if (v->n) v->n--; break;
            case 20: { int k = pk_int(T(0)); if (k >= 0 && k < 32) v->tr[k] = T(1); v->n = v->n > 2 ? v->n - 2 : 0; break; }
            case 21: { int k = pk_int(T(0)); SET(1, k >= 0 && k < 32 ? v->tr[k] : 0); break; }
            case 22: SET(4, T(1) <= T(0) ? T(3) : T(2)); break;
            case 23: SET(0, 0.5); break;
            case 24: SET(2, T(1) * T(0)); break;
            case 26: SET(1, pk_sqrt(T(0))); break;
            case 27: SET(0, T(0)); break;
            case 28: if (v->n > 1) { double q = T(0); v->st[v->n - 1] = T(1); v->st[v->n - 2] = q; } break;
            case 29: { int k = pk_int(T(0)); if (k < 0) k = 0; if (k > 47) k = 47; SET(1, T(k + 1)); break; }
            case 30: {
                int j = pk_int(T(0)), k = pk_int(T(1));
                double q[64];
                v->n = v->n > 2 ? v->n - 2 : 0;
                if (k < 1 || k > v->n) break;
                j = (j % k + k) % k;
                memcpy(q, v->st + v->n - k, (size_t)k * sizeof *q);
                for (int z = 0; z < k; z++) v->st[v->n - k + (z + j) % k] = q[z];
                break; }
            default: v->n = 0;
            }
            break; }
        default: v->n = 0;
        }
    }
    return 0;
}

static int glyph(pk_face *face, int g, pk_path *o, double *width, double dx, double dy, int depth) {
    cff *f = face->u;
    span s = item(&f->chars, g);
    if (!s.p) return -1;
    int k = f->cid && f->fd ? f->fd[g] : 0;
    const priv *p = &f->pr[k < f->n_fd ? k : 0];
    vm v = { .f = f, .pr = p, .o = o, .m = f->cid && p->has_m ? pk_concat(p->m, f->m) : f->m, .x = dx, .y = dy };
    v.width = p->defw;
    int rc = run(face, &v, s, depth);
    if (v.open) pk_closepath(o);
    if (width) *width = v.width * v.m.a;
    return rc < 0 ? -1 : 0;
}
static int outline(pk_face *f, int g, pk_path *o) { return glyph(f, g, o, NULL, 0, 0, 0); }
static double advance(pk_face *f, int g) {
    pk_path o = { .ctx = f->ctx };
    double w = -1;
    if (glyph(f, g, &o, &w, 0, 0, 0) != 0) w = -1;
    pk_path_drop(&o);
    return w;
}

/* --- names ---------------------------------------------------------------------------------------------- */

static int named(cff *f, int g, const char *n) {
    int sid = f->sid[g];
    if (sid < 391) return strcmp(pk_std_string(sid), n) == 0;
    span s = item(&f->strings, sid - 391);
    return s.p && s.n == strlen(n) && memcmp(s.p, n, s.n) == 0;
}
static int by_name(pk_face *face, const char *n) { cff *f = face->u; if (!f->cid) for (int g = 0; g < face->n_glyphs; g++) if (named(f, g, n)) return g; return 0; }
static int std_glyph(cff *f, int code) { const char *n = code >= 0 && code < 256 ? pk_standard_names[code] : NULL; if (n) for (int g = 0; g < f->chars.count; g++) if (named(f, g, n)) return g; return 0; }
static int by_code(pk_face *face, int c) { cff *f = face->u; return c < 0 || c > 255 ? 0 : f->std_enc ? std_glyph(f, c) : f->enc[c]; }
static int by_uni(pk_face *face, uint32_t u) {
    cff *f = face->u;
    if (f->cid) return 0;
    for (int g = 1; g < face->n_glyphs; g++) {
        char b[64];
        const char *n = f->sid[g] < 391 ? pk_std_string(f->sid[g]) : NULL;
        if (!n) { span s = item(&f->strings, f->sid[g] - 391); if (!s.p || s.n > 63) continue; memcpy(b, s.p, s.n); b[s.n] = '\0'; n = b; }
        if (pk_name_unicode(n) == u) return g;
    }
    return 0;
}
static int by_cid(pk_face *face, int cid) { cff *f = face->u; if (!f->cid) return cid; for (int g = 0; g < face->n_glyphs; g++) if (f->sid[g] == cid) return g; return 0; }
static void drop(pk_face *face) { cff *f = face->u; pk_context *c = face->ctx; pk_free(c, f->sid); pk_free(c, f->fd); pk_free(c, f->pr); pk_free(c, f->own); pk_free(c, f); pk_free(c, face); }

pk_face *pk_cff_open(pk_context *c, const uint8_t *d, size_t n) {
    cff *f = pk_calloc(c, 1, sizeof *f);
    pk_face *face = pk_calloc(c, 1, sizeof *face);
    if (!f || !face) { pk_free(c, f); pk_free(c, face); return NULL; }
    *face = (pk_face){ c, 0, outline, advance, by_name, by_uni, by_code, by_cid, 0, drop, f };
    /* Some have a byte or two before it. */
    while (n > 4 && !(d[0] == 1 && d[2] >= 4 && d[3] >= 1 && d[3] <= 4)) { d++; n--; }
    f->f = (span){ d, n };
    size_t at = (size_t)at8(f->f, 2);
    idx(f->f, &at);
    indx tops = idx(f->f, &at);
    f->strings = idx(f->f, &at);
    f->gsubrs = idx(f->f, &at);
    span top = item(&tops, 0);
    double v[3], cs = num(top, 17, 0), ch = num(top, 15, 0), en = num(top, 16, 0);
    if (!top.p || cs <= 0 || cs >= (double)n) goto bad;
    at = (size_t)cs;
    f->chars = idx(f->f, &at);
    int g = face->n_glyphs = f->chars.count;
    if (!g || !(f->sid = pk_calloc(c, (size_t)g, sizeof *f->sid))) goto bad;
    f->cid = dict(top, 12 << 8 | 30, v, 3) == 3;
    if (!matrix(top, &f->m)) f->m = pk_scale(0.001, 0.001);
    if (f->cid) {
        double a = num(top, 12 << 8 | 36, 0), b = num(top, 12 << 8 | 37, 0);
        at = (size_t)(a > 0 ? a : 0);
        indx fds = idx(f->f, &at);
        f->n_fd = fds.count;
        if (!f->n_fd || f->n_fd > 256 || !(f->pr = pk_calloc(c, (size_t)f->n_fd, sizeof *f->pr)) || !(f->fd = pk_calloc(c, (size_t)g, 1))) goto bad;
        int any = 0;
        for (int i = 0; i < f->n_fd; i++) { private_(f, item(&fds, i), &f->pr[i]); any |= f->pr[i].has_m; }
        /* Where each part says its own size, the whole says none unless it means it. */
        pk_matrix m;
        if (any && !matrix(top, &m)) f->m = pk_identity;
        size_t s = (size_t)(b > 0 ? b : 0);
        if (at8(f->f, s) == 0) for (int i = 0; i < g; i++) f->fd[i] = (uint8_t)at8(f->f, s + 1 + (size_t)i);
        else if (at8(f->f, s) == 3) {
            int nr = at16(f->f, s + 1);
            for (int r = 0; r < nr; r++) { size_t q = s + 3 + 3 * (size_t)r; for (int i = at16(f->f, q), e = at16(f->f, q + 3); i < e && i < g; i++) f->fd[i] = (uint8_t)at8(f->f, q + 2); }
        }
    } else { f->n_fd = 1; if (!(f->pr = pk_calloc(c, 1, sizeof *f->pr))) goto bad; private_(f, top, f->pr); f->pr->has_m = 0; }
    if (ch > 2 && ch < (double)n) {
        size_t s = (size_t)ch;
        int fm = at8(f->f, s++);
        if (fm == 0) for (int i = 1; i < g; i++, s += 2) f->sid[i] = (uint16_t)at16(f->f, s);
        else for (int i = 1; i < g && s < n; ) {
            int first = at16(f->f, s), left = fm == 1 ? at8(f->f, s + 2) : at16(f->f, s + 2);
            s += fm == 1 ? 3 : 4;
            for (; left >= 0 && i < g; left--) f->sid[i++] = (uint16_t)first++;
        }
    } else for (int i = 0; i < g; i++) f->sid[i] = (uint16_t)i;          /* ISOAdobe's are in order; an expert font names itself */
    if (en > 1 && en < (double)n) {
        size_t s = (size_t)en;
        int fm = at8(f->f, s++), k = at8(f->f, s++), gl = 1;
        if ((fm & 127) == 0) for (int i = 0; i < k; i++, s++, gl++) f->enc[at8(f->f, s)] = (uint16_t)(gl < g ? gl : 0);
        else for (int i = 0; i < k; i++, s += 2) for (int code = at8(f->f, s), left = at8(f->f, s + 1); left >= 0; left--, code++, gl++) if (code < 256) f->enc[code] = (uint16_t)(gl < g ? gl : 0);
        if (fm & 128) { k = at8(f->f, s++); for (int i = 0; i < k; i++, s += 3) { int sid = at16(f->f, s + 1); for (int q = 0; q < g; q++) if (f->sid[q] == sid) f->enc[at8(f->f, s)] = (uint16_t)q; } }
    } else f->std_enc = 1;
    return face;
bad:
    drop(face);
    return NULL;
}
