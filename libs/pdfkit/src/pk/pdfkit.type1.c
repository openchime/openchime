/*
 * Type 1 fonts (Adobe Type 1 Font Format): the clear part's matrix and encoding, the
 * encrypted part's subroutines and charstrings, and those as outlines, with the tricks
 * OtherSubrs plays for flex.
 */
#include "pk/pdfkit.priv.h"

typedef struct { char *name; const uint8_t *p; int n; } chr;
typedef struct { uint8_t *buf; char *names; chr *ch; int n_ch; struct { const uint8_t *p; int n; } *sub; int n_sub; char *enc[256]; int std_enc; pk_matrix m; } t1;

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static void decrypt(uint8_t *p, size_t n, uint16_t r) { for (size_t i = 0; i < n; i++) { uint8_t c = p[i]; p[i] = (uint8_t)(c ^ r >> 8); r = (uint16_t)((c + r) * 52845u + 22719u); } }
static const uint8_t *find(const uint8_t *p, const uint8_t *e, const char *s) { size_t n = strlen(s); return (size_t)(e - p) >= n ? pk_find(p, (size_t)(e - p), s, n) : NULL; }
static const uint8_t *skip(const uint8_t *p, const uint8_t *e) { while (p < e && pk_is_white(*p)) p++; return p; }
static const uint8_t *token(const uint8_t *p, const uint8_t *e) { if (p < e) p++; while (p < e && !pk_is_white(*p) && !pk_is_delim(*p)) p++; return p; }
static long number(const uint8_t **p, const uint8_t *e) { long v = 0; *p = skip(*p, e); while (*p < e && **p >= '0' && **p <= '9' && v < 100000000) v = v * 10 + (*(*p)++ - '0'); return v; }

/* --- charstrings ------------------------------------------------------------------------------------ */

typedef struct { t1 *f; pk_path *o; pk_matrix m; double st[48], ps[24], x, y, fx[7], fy[7], w, sb; int n, np, flex, nf, open, steps; } vm;

static void at(vm *v, double *a, double *b) { pk_apply(v->m, v->x, v->y, a, b); }
static void mv(vm *v, double dx, double dy) {
    double a, b;
    v->x += dx; v->y += dy;
    if (v->flex) { if (v->nf < 7) { v->fx[v->nf] = v->x; v->fy[v->nf++] = v->y; } return; }
    if (v->open) pk_closepath(v->o);
    v->open = 1;
    at(v, &a, &b);
    pk_moveto(v->o, a, b);
}
static void ln(vm *v, double dx, double dy) { double a, b; v->x += dx; v->y += dy; at(v, &a, &b); pk_lineto(v->o, a, b); }
static void cv(vm *v, double a, double b, double c, double d, double e, double f) {
    double q[6];
    v->x += a; v->y += b; at(v, &q[0], &q[1]);
    v->x += c; v->y += d; at(v, &q[2], &q[3]);
    v->x += e; v->y += f; at(v, &q[4], &q[5]);
    pk_curveto(v->o, q[0], q[1], q[2], q[3], q[4], q[5]);
}
static int glyph(pk_face *face, int g, pk_path *o, double *w, double dx, double dy, int depth);
static int named(t1 *f, const char *n) { for (int i = 0; n && i < f->n_ch; i++) if (strcmp(f->ch[i].name, n) == 0) return i; return -1; }

static int run(pk_face *face, vm *v, const uint8_t *p, int len, int depth) {
    if (depth > 12) return -1;
    for (int i = 0; i < len; ) {
        int b = p[i++];
        double *t = v->st;
        if (++v->steps > 200000) return -1;
        if (b >= 32) {
            double x;
            if (b <= 246) x = b - 139;
            else if (b <= 250) { x = (b - 247) * 256 + (i < len ? p[i] : 0) + 108; i++; }
            else if (b <= 254) { x = -(b - 251) * 256 - (i < len ? p[i] : 0) - 108; i++; }
            else { uint32_t u = 0; for (int k = 0; k < 4; k++, i++) u = u << 8 | (i < len ? p[i] : 0); x = (int32_t)u; }
            if (v->n < 48) v->st[v->n++] = x;
            continue;
        }
        int n = v->n;
        for (int k = n; k < 8; k++) t[k] = 0;                /* what is short reads as nothing */
        switch (b) {
        case 13: v->sb = t[0]; v->w = t[1]; v->x += t[0]; v->n = 0; break;
        case 21: mv(v, t[0], t[1]); v->n = 0; break;
        case 22: mv(v, t[0], 0); v->n = 0; break;
        case 4: mv(v, 0, t[0]); v->n = 0; break;
        case 5: ln(v, t[0], t[1]); v->n = 0; break;
        case 6: ln(v, t[0], 0); v->n = 0; break;
        case 7: ln(v, 0, t[0]); v->n = 0; break;
        case 8: cv(v, t[0], t[1], t[2], t[3], t[4], t[5]); v->n = 0; break;
        case 30: cv(v, 0, t[0], t[1], t[2], t[3], 0); v->n = 0; break;
        case 31: cv(v, t[0], 0, t[1], t[2], 0, t[3]); v->n = 0; break;
        case 9: if (v->open) pk_closepath(v->o); v->open = 0; v->n = 0; break;
        case 10: {
            if (!n) return -1;
            int k = pk_int(t[--v->n]), rc;
            if (k < 0 || k >= v->f->n_sub || !v->f->sub[k].p) return -1;
            if ((rc = run(face, v, v->f->sub[k].p, v->f->sub[k].n, depth + 1)) != 0) return rc;
            break; }
        case 11: return 0;
        case 14: return 1;
        case 12: {
            int e = i < len ? p[i++] : 0;
            if (e == 12) { if (n >= 2) { t[n - 2] = t[n - 1] != 0 ? t[n - 2] / t[n - 1] : 0; v->n--; } }
            else if (e == 7) { v->sb = t[0]; v->w = t[2]; v->x += t[0]; v->y += t[1]; v->n = 0; }
            else if (e == 33) { v->x = t[0]; v->y = t[1]; v->n = 0; }
            else if (e == 17) { if (v->n < 48) v->st[v->n++] = v->np ? v->ps[--v->np] : 0; }
            else if (e == 6) {
                double asb = t[0], adx = t[1], ady = t[2];
                int bg = named(v->f, pk_standard_names[pk_int(t[3]) & 255]), ag = named(v->f, pk_standard_names[pk_int(t[4]) & 255]);
                v->n = 0;
                if (depth < 10) { if (bg >= 0) glyph(face, bg, v->o, NULL, 0, 0, depth + 8); if (ag >= 0) glyph(face, ag, v->o, NULL, v->sb - asb + adx, ady, depth + 8); }
                return 1;
            } else if (e == 16) {
                if (n < 2) { v->n = 0; break; }
                int o = pk_int(t[n - 1]), k = pk_int(t[n - 2]);
                v->n -= 2;
                if (k < 0 || k > v->n || k > 24) { v->n = 0; break; }
                if (o == 1) { v->flex = 1; v->nf = 0; v->n -= k; }
                else if (o == 2) v->n -= k;
                else if (o == 0) {                           /* seven points were gathered: two curves */
                    v->flex = 0;
                    if (v->nf == 7) {
                        double q[14];
                        for (int z = 0; z < 7; z++) pk_apply(v->m, v->fx[z], v->fy[z], &q[2 * z], &q[2 * z + 1]);
                        pk_curveto(v->o, q[2], q[3], q[4], q[5], q[6], q[7]);
                        pk_curveto(v->o, q[8], q[9], q[10], q[11], q[12], q[13]);
                    }
                    v->np = 0;
                    if (k >= 3) { v->ps[v->np++] = t[v->n - 1]; v->ps[v->np++] = t[v->n - 2]; }
                    v->n -= k;
                } else if (o == 3) { v->n -= k; v->np = 0; v->ps[v->np++] = 3; }
                else { v->np = 0; for (int z = 0; z < k; z++) v->ps[v->np++] = t[--v->n]; }
            } else v->n = 0;
            break; }
        default: v->n = 0;
        }
    }
    return 0;
}

static int glyph(pk_face *face, int g, pk_path *o, double *w, double dx, double dy, int depth) {
    t1 *f = face->u;
    if (g < 0 || g >= f->n_ch) return -1;
    vm v = { .f = f, .o = o, .m = f->m, .x = dx, .y = dy };
    int rc = run(face, &v, f->ch[g].p, f->ch[g].n, depth);
    if (v.open) pk_closepath(o);
    if (w) *w = v.w * f->m.a;
    return rc < 0 ? -1 : 0;
}
/* Glyph 0 is always ".notdef" to who asks: the rest are the file's, one on. */
static int outline(pk_face *f, int g, pk_path *o) { return g ? glyph(f, g - 1, o, NULL, 0, 0, 0) : 0; }
static double advance(pk_face *f, int g) { pk_path o = { .ctx = f->ctx }; double w = -1; if (!g || glyph(f, g - 1, &o, &w, 0, 0, 0) != 0) w = -1; pk_path_drop(&o); return w; }
static int by_name(pk_face *f, const char *n) { return named(f->u, n) + 1; }
static int by_code(pk_face *face, int c) { t1 *f = face->u; return c < 0 || c > 255 ? 0 : named(f, f->std_enc ? pk_standard_names[c] : f->enc[c]) + 1; }
static int by_uni(pk_face *face, uint32_t u) { t1 *f = face->u; for (int i = 0; i < f->n_ch; i++) if (pk_name_unicode(f->ch[i].name) == u) return i + 1; return 0; }
static int by_cid(pk_face *f, int cid) { (void)f; return cid; }
static void drop(pk_face *face) { t1 *f = face->u; pk_context *c = face->ctx; pk_free(c, f->buf); pk_free(c, f->names); pk_free(c, f->ch); pk_free(c, f->sub); pk_free(c, f); pk_free(c, face); }

pk_face *pk_type1_open(pk_context *c, const uint8_t *d, size_t n) {
    t1 *f = pk_calloc(c, 1, sizeof *f);
    pk_face *face = pk_calloc(c, 1, sizeof *face);
    if (!f || !face) { pk_free(c, f); pk_free(c, face); return NULL; }
    *face = (pk_face){ c, 0, outline, advance, by_name, by_uni, by_code, by_cid, 0, drop, f };
    f->m = pk_scale(0.001, 0.001);
    /* A copy: what is decrypted is decrypted in place. The segments of a .pfb put together. */
    pk_buf b = { 0 };
    if (n > 6 && d[0] == 0x80) {
        for (size_t i = 0; i + 6 <= n && d[i] == 0x80 && d[i + 1] != 3; ) { size_t l = d[i + 2] | (size_t)d[i + 3] << 8 | (size_t)d[i + 4] << 16 | (size_t)d[i + 5] << 24; i += 6; if (l > n - i) l = n - i; if (pk_buf_add(c, &b, d + i, l) != 0) break; i += l; }
    } else pk_buf_add(c, &b, d, n);
    if (c->err || !b.n) { pk_buf_drop(c, &b); drop(face); return NULL; }
    f->buf = b.p;
    const uint8_t *p = b.p, *end = b.p + b.n, *ee = find(p, end, "eexec"), *q;
    const uint8_t *clear = ee ? ee : end;
    if ((q = find(p, clear, "/FontMatrix")) && (q = memchr(q, '[', (size_t)(clear - q)))) {
        pk_arena a = { c, NULL };
        pk_lex l = { q, clear, NULL, &a, 0, 0, 0, 1 };
        pk_obj *o = pk_parse(&l);
        if (o && o->type == PK_ARRAY && o->u.arr.n == 6) { double v[6]; for (int i = 0; i < 6; i++) v[i] = pk_num(o->u.arr.v[i]); if (v[0] != 0) f->m = (pk_matrix){ v[0], v[1], v[2], v[3], v[4], v[5] }; }
        pk_arena_drop(&a);
    }
    size_t names = 0, cap = b.n / 2 + 1024;
    if (!(f->names = pk_malloc(c, cap))) { drop(face); return NULL; }
    f->std_enc = 1;
    if ((q = find(p, clear, "/Encoding"))) {
        const uint8_t *std = find(q, q + 60 < clear ? q + 60 : clear, "StandardEncoding"), *def = find(q, clear, "readonly");
        const uint8_t *d2 = find(q, clear, " def");
        if (!def || (d2 && d2 > def)) def = d2 ? d2 : clear;
        if (!std) {
            f->std_enc = 0;
            for (q = find(q, clear, "dup"); q; q = find(q, clear, "dup")) {
                q += 3;
                long code = number(&q, clear);
                q = skip(q, clear);
                if (q >= clear || *q != '/') { if (q < clear && code == 0) continue; break; }
                const uint8_t *s = q + 1;
                q = token(q, clear);
                size_t l = (size_t)(q - s);
                if (code < 0 || code > 255 || names + l + 1 > cap) continue;
                f->enc[code] = f->names + names;
                memcpy(f->names + names, s, l);
                f->names[names + l] = '\0';
                names += l + 1;
            }
        }
    }
    if (!ee) { drop(face); return NULL; }
    uint8_t *e = b.p + (ee - b.p) + 5;
    while (e < end && pk_is_white(*e)) e++;
    size_t en = (size_t)(end - e);
    if (en >= 4 && hexv(e[0]) >= 0 && hexv(e[1]) >= 0 && hexv(e[2]) >= 0 && hexv(e[3]) >= 0) {      /* in hex */
        size_t o = 0;
        int hi = -1;
        for (size_t i = 0; i < en; i++) { int v = hexv(e[i]); if (v < 0) continue; if (hi < 0) hi = v; else { e[o++] = (uint8_t)(hi << 4 | v); hi = -1; } }
        en = o;
    }
    decrypt(e, en, 55665);
    const uint8_t *s = e, *se = e + en;
    long iv = 4;
    if ((q = find(s, se, "/lenIV"))) { q += 6; q = skip(q, se); iv = q < se && *q == '-' ? -1 : number(&q, se); if (iv > 16) iv = 4; }
    /* "dup 5 23 RD ......" each, and "/A 23 RD ......": RD by whatever name, then a space. */
    if ((q = find(s, se, "/Subrs"))) {
        q += 6;
        long k = number(&q, se);
        if (k > 0 && k <= 65536 && (f->sub = pk_calloc(c, (size_t)k, sizeof *f->sub))) {
            f->n_sub = (int)k;
            const uint8_t *stop = find(q, se, "/CharStrings");
            if (!stop) stop = se;
            while ((q = find(q, stop, "dup"))) {
                q += 3;
                long i = number(&q, se), l = number(&q, se);
                q = token(skip(q, se), se);
                if (q < se) q++;
                if (i >= k || l < 0 || l > se - q) break;
                decrypt((uint8_t *)q, (size_t)(iv >= 0 ? l : 0), 4330);
                long off = iv > 0 ? iv : 0;
                if (l >= off) { f->sub[i].p = q + off; f->sub[i].n = (int)(l - off); }
                q += l;
            }
        }
    }
    if ((q = find(s, se, "/CharStrings"))) {
        q += 12;
        long k = number(&q, se);
        if (k < 1 || k > 65535) k = 65535;
        int room = 0;
        while (f->n_ch < k) {
            while (q < se && *q != '/') { if (se - q > 3 && memcmp(q, "end", 3) == 0 && f->n_ch) { q = se; break; } q++; }
            if (q >= se) break;
            const uint8_t *nm = q + 1;
            q = token(q, se);
            size_t l = (size_t)(q - nm);
            long len = number(&q, se);
            q = token(skip(q, se), se);
            if (q < se) q++;
            if (len < 0 || len > se - q || names + l + 1 > cap) break;
            if (f->n_ch == room) { room = room ? room * 2 : 256; chr *g = pk_realloc(c, f->ch, (size_t)room * sizeof *g); if (!g) break; f->ch = g; }
            decrypt((uint8_t *)q, (size_t)(iv >= 0 ? len : 0), 4330);
            long off = iv > 0 ? iv : 0;
            memcpy(f->names + names, nm, l);
            f->names[names + l] = '\0';
            f->ch[f->n_ch++] = (chr){ f->names + names, q + (len >= off ? off : 0), (int)(len >= off ? len - off : 0) };
            names += l + 1;
            q += len;
        }
    }
    face->n_glyphs = f->n_ch + 1;
    if (!f->n_ch || c->err) { drop(face); return NULL; }
    return face;
}
