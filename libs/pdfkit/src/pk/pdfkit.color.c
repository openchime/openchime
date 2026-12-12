/*
 * Functions (ISO 32000-2 §7.10) and colour spaces (§8.6), everything turned into sRGB.
 * An ICC profile is read as the device space with as many parts: what it corrects is a
 * shade few would see, and a colour engine is as large as the rest of pdfkit.
 */
#include "pk/pdfkit.priv.h"

#include <stdlib.h>

/* --- functions --------------------------------------------------------------------------------- */

typedef struct { uint8_t op; double v; int to; } psop;
struct pk_func {
    int type, m, n;
    double dom[2 * PK_MAXN], rng[2 * PK_MAXN];
    int has_rng;
    /* 0 sampled */
    int size[PK_MAXN];
    double enc[2 * PK_MAXN], dec[2 * PK_MAXN];
    float *s;
    /* 2 exponential */
    double c0[PK_MAXN], c1[PK_MAXN], e;
    /* 3 stitching, and an array of one-output functions (type 9) */
    pk_func **f; int k; double *bounds;
    /* 4 calculator */
    psop *ps; int n_ps;
};

enum { OP_NUM, OP_IF, OP_IFELSE, OP_JUMP, OP_ABS, OP_ADD, OP_ATAN, OP_CEIL, OP_COS, OP_CVI, OP_CVR, OP_DIV, OP_EXP, OP_FLOOR, OP_IDIV, OP_LN, OP_LOG, OP_MOD, OP_MUL, OP_NEG, OP_ROUND, OP_SIN, OP_SQRT, OP_SUB, OP_TRUNC,
       OP_AND, OP_BITSHIFT, OP_EQ, OP_FALSE, OP_GE, OP_GT, OP_LE, OP_LT, OP_NE, OP_NOT, OP_OR, OP_TRUE, OP_XOR, OP_COPY, OP_DUP, OP_EXCH, OP_INDEX, OP_POP, OP_ROLL };
static const char *const OPS[] = { "", "if", "ifelse", "", "abs", "add", "atan", "ceiling", "cos", "cvi", "cvr", "div", "exp", "floor", "idiv", "ln", "log", "mod", "mul", "neg", "round", "sin", "sqrt", "sub", "truncate",
       "and", "bitshift", "eq", "false", "ge", "gt", "le", "lt", "ne", "not", "or", "true", "xor", "copy", "dup", "exch", "index", "pop", "roll" };

/* A block "{ ... }" into ops: 0, or -1. "{a} if" is a jump over a when it is false. */
static int block(pk_document *d, pk_lex *l, pk_func *f, int cap, int depth) {
    int open1 = -1, end1 = -1;
    if (depth > 16) return -1;
    for (;;) {
        pk_obj *o = pk_parse(l);
        if (!o || f->n_ps >= cap - 3) return -1;
        if (pk_isnum(o)) { f->ps[f->n_ps++] = (psop){ OP_NUM, pk_num(o), 0 }; continue; }
        if (o->type == PK_BOOL) { f->ps[f->n_ps++] = (psop){ OP_NUM, (double)o->u.i, 0 }; continue; }
        if (o->type != PK_KEYWORD) return -1;
        const char *w = o->u.str.s;
        if (strcmp(w, "}") == 0) return 0;
        if (strcmp(w, "{") == 0) {
            int at = f->n_ps++;                              /* filled in when what uses it is seen */
            f->ps[at] = (psop){ OP_IF, 0, 0 };
            if (block(d, l, f, cap, depth + 1) != 0) return -1;
            if (open1 < 0) { open1 = at; end1 = f->n_ps; }
            else {
                /* Two blocks: the second is reached by the first one's false, and passed at its end. */
                pk_obj *u = pk_parse(l);
                if (!u || u->type != PK_KEYWORD || strcmp(u->u.str.s, "ifelse") != 0) return -1;
                /* [IF a..][IF b..] -> the second IF becomes the jump that ends a. */
                f->ps[end1] = (psop){ OP_JUMP, 0, f->n_ps };
                f->ps[open1].to = end1 + 1;
                open1 = -1;
            }
            continue;
        }
        if (strcmp(w, "if") == 0 && open1 >= 0) { f->ps[open1].to = f->n_ps; open1 = -1; continue; }
        if (open1 >= 0) return -1;
        int op = -1;
        for (int i = OP_ABS; i < (int)(sizeof OPS / sizeof OPS[0]); i++) if (strcmp(w, OPS[i]) == 0) op = i;
        if (op < 0) return -1;
        f->ps[f->n_ps++] = (psop){ (uint8_t)op, 0, 0 };
    }
}

static pk_func *load(pk_document *d, pk_obj *o, int depth) {
    o = pk_resolve(d, o);
    pk_func *f;
    if (depth > 8 || !(f = pk_cache_get(d, o, 'f'))) { if (depth > 8) return NULL; } else return f->type < 0 ? NULL : f;
    if (!(f = pk_aalloc(&d->a, sizeof *f))) return NULL;
    f->type = -1;
    if (o->type == PK_ARRAY) {                               /* one for each output */
        int k = pk_len(o);
        if (k < 1 || k > PK_MAXN || !(f->f = pk_aalloc(&d->a, (size_t)k * sizeof *f->f))) return NULL;
        for (int i = 0; i < k; i++) if (!(f->f[i] = load(d, pk_at(d, o, i), depth + 1))) return NULL;
        f->type = 9; f->k = f->n = k; f->m = f->f[0]->m;
        return f;
    }
    if (!pk_isdict(o)) return NULL;
    pk_cache_put(d, o, 'f', f);
    int type = pk_toint(pk_get(d, o, "FunctionType"), -1);
    f->m = pk_numbers(d, pk_get(d, o, "Domain"), f->dom, 2 * PK_MAXN) / 2;
    f->n = pk_numbers(d, pk_get(d, o, "Range"), f->rng, 2 * PK_MAXN) / 2;
    f->has_rng = f->n > 0;
    if (f->m < 1) return NULL;
    if (type == 2) {
        int a = pk_numbers(d, pk_get(d, o, "C0"), f->c0, PK_MAXN), b = pk_numbers(d, pk_get(d, o, "C1"), f->c1, PK_MAXN);
        if (!a) { f->c0[0] = 0; a = 1; }
        if (!b) { f->c1[0] = 1; b = 1; }
        int n = a < b ? a : b;
        if (!f->n || n < f->n) f->n = n;
        f->e = pk_num(pk_get(d, o, "N"));
    } else if (type == 3) {
        pk_obj *fs = pk_get(d, o, "Functions");
        double b[64], e[128];
        f->k = pk_len(fs);
        if (f->k < 1 || f->k > 64 || pk_numbers(d, pk_get(d, o, "Bounds"), b, 64) < f->k - 1 || pk_numbers(d, pk_get(d, o, "Encode"), e, 128) < 2 * f->k) return NULL;
        if (!(f->f = pk_aalloc(&d->a, (size_t)f->k * sizeof *f->f)) || !(f->bounds = pk_aalloc(&d->a, (size_t)(3 * f->k + 1) * sizeof(double)))) return NULL;
        for (int i = 0; i < f->k; i++) { if (!(f->f[i] = load(d, pk_at(d, fs, i), depth + 1))) return NULL; if (i < f->k - 1) f->bounds[i] = b[i]; f->bounds[f->k + 2 * i] = e[2 * i]; f->bounds[f->k + 2 * i + 1] = e[2 * i + 1]; }
        if (!f->n || f->f[0]->n < f->n) f->n = f->f[0]->n;
    } else if (type == 0) {
        double sz[PK_MAXN];
        int bps = pk_toint(pk_get(d, o, "BitsPerSample"), 0);
        size_t total = (size_t)f->n, len = 0;
        if (!f->n || f->m > 8 || pk_numbers(d, pk_get(d, o, "Size"), sz, f->m) < f->m || !(bps == 1 || bps == 2 || bps == 4 || bps == 8 || bps == 12 || bps == 16 || bps == 24 || bps == 32)) return NULL;
        for (int i = 0; i < f->m; i++) { f->size[i] = pk_int(sz[i]); if (f->size[i] < 1 || total > (1u << 26) / (size_t)f->size[i]) return NULL; total *= (size_t)f->size[i]; }
        if (pk_numbers(d, pk_get(d, o, "Encode"), f->enc, 2 * f->m) < 2 * f->m) for (int i = 0; i < f->m; i++) { f->enc[2 * i] = 0; f->enc[2 * i + 1] = f->size[i] - 1; }
        if (pk_numbers(d, pk_get(d, o, "Decode"), f->dec, 2 * f->n) < 2 * f->n) memcpy(f->dec, f->rng, sizeof f->dec);
        uint8_t *b = pk_load_stream(d, o, total * (size_t)bps / 8 + 1, &len, NULL);
        if (!b || !(f->s = pk_aalloc(&d->a, total * sizeof *f->s))) { pk_free(d->ctx, b); return NULL; }
        double max = bps == 32 ? 4294967295.0 : (double)((1ull << bps) - 1);
        size_t bit = 0;
        for (size_t i = 0; i < total; i++) {
            uint64_t v = 0;
            for (int k = 0; k < bps; ) {                      /* as many as the byte has */
                int take = 8 - (int)(bit & 7);
                if (take > bps - k) take = bps - k;
                v = v << take | (bit / 8 < len ? (b[bit / 8] >> (8 - (bit & 7) - (size_t)take)) & ((1u << take) - 1) : 0);
                bit += (size_t)take;
                k += take;
            }
            f->s[i] = (float)((double)v / max);
        }
        pk_free(d->ctx, b);
    } else if (type == 4) {
        size_t len = 0;
        uint8_t *b = pk_load_stream(d, o, 0, &len, NULL);
        int cap = len > 60000 ? 60000 : (int)len + 8;
        if (!f->n || !b || !(f->ps = pk_aalloc(&d->a, (size_t)cap * sizeof *f->ps))) { pk_free(d->ctx, b); return NULL; }
        pk_lex l = { b, b + len, d, &d->a, 0, 0, 0, 1 };
        pk_obj *w = pk_parse(&l);
        int bad = !w || w->type != PK_KEYWORD || strcmp(w->u.str.s, "{") != 0 || block(d, &l, f, cap, 0) != 0;
        pk_free(d->ctx, b);
        if (bad) return NULL;
    } else return NULL;
    f->type = type;
    return f;
}
pk_func *pk_load_func(pk_document *d, pk_obj *o) { return load(d, o, 0); }
int pk_func_outs(const pk_func *f) { return f->n; }

#define DEG 57.29577951308232

static void calc(const pk_func *f, const double *in, double *out) {
    double s[100];
    int n = 0;
    for (int i = 0; i < f->m; i++) s[n++] = in[i];
    for (int i = 0; i < f->n_ps; i++) {
        const psop *p = &f->ps[i];
        double a = n > 0 ? s[n - 1] : 0, b = n > 1 ? s[n - 2] : 0;          /* a the top */
        #define NEED(k) if (n < (k)) return
        #define ONE(v) do { NEED(1); s[n - 1] = (v); } while (0)
        #define TWO(v) do { NEED(2); double v_ = (v); s[--n - 1] = v_; } while (0)
        switch (p->op) {
        case OP_NUM: if (n >= 99) return; s[n++] = p->v; break;
        case OP_IF: NEED(1); n--; if (a == 0) i = p->to - 1; break;
        case OP_JUMP: i = p->to - 1; break;
        case OP_ABS: ONE(a < 0 ? -a : a); break;
        case OP_ADD: TWO(b + a); break;
        case OP_SUB: TWO(b - a); break;
        case OP_MUL: TWO(b * a); break;
        case OP_DIV: TWO(a != 0 ? b / a : 0); break;
        case OP_IDIV: TWO(pk_int(a) ? (double)((int64_t)pk_int(b) / pk_int(a)) : 0); break;
        case OP_MOD: TWO(pk_int(a) ? (double)((int64_t)pk_int(b) % pk_int(a)) : 0); break;
        case OP_NEG: ONE(-a); break;
        case OP_CEIL: ONE(-pk_floor(-a)); break;
        case OP_FLOOR: ONE(pk_floor(a)); break;
        case OP_ROUND: ONE(pk_floor(a + 0.5)); break;
        case OP_TRUNC: case OP_CVI: ONE(a < 0 ? -pk_floor(-a) : pk_floor(a)); break;
        case OP_CVR: break;
        case OP_SQRT: ONE(pk_sqrt(a)); break;
        case OP_SIN: ONE(pk_sin(a / DEG)); break;
        case OP_COS: ONE(pk_cos(a / DEG)); break;
        case OP_ATAN: { double r = pk_atan2(b, a) * DEG; TWO(r < 0 ? r + 360 : r); break; }
        case OP_EXP: TWO(pk_pow(b, a)); break;
        case OP_LN: ONE(pk_log(a)); break;
        case OP_LOG: ONE(pk_log(a) / 2.302585092994046); break;
        case OP_AND: TWO((double)(pk_int(b) & pk_int(a))); break;
        case OP_OR: TWO((double)(pk_int(b) | pk_int(a))); break;
        case OP_XOR: TWO((double)(pk_int(b) ^ pk_int(a))); break;
        case OP_NOT: ONE(a == 0 || a == 1 ? a == 0 : (double)~pk_int(a)); break;
        case OP_BITSHIFT: { int k = pk_int(a); uint32_t v = (uint32_t)pk_int(b); TWO(k >= 32 || k <= -32 ? 0 : (double)(int32_t)(k >= 0 ? v << k : v >> -k)); break; }
        case OP_EQ: TWO(b == a); break;
        case OP_NE: TWO(b != a); break;
        case OP_GT: TWO(b > a); break;
        case OP_GE: TWO(b >= a); break;
        case OP_LT: TWO(b < a); break;
        case OP_LE: TWO(b <= a); break;
        case OP_TRUE: if (n >= 99) return; s[n++] = 1; break;
        case OP_FALSE: if (n >= 99) return; s[n++] = 0; break;
        case OP_POP: NEED(1); n--; break;
        case OP_DUP: NEED(1); if (n >= 99) return; s[n++] = a; break;
        case OP_EXCH: NEED(2); s[n - 1] = b; s[n - 2] = a; break;
        case OP_COPY: { int k = pk_int(a); NEED(1); n--; if (k < 0 || k > n || n + k > 99) return; for (int j = 0; j < k; j++, n++) s[n] = s[n - k]; break; }
        case OP_INDEX: { int k = pk_int(a); NEED(1); if (k < 0 || k > n - 2) return; s[n - 1] = s[n - 2 - k]; break; }
        case OP_ROLL: {
            int j = pk_int(a), k = pk_int(b);
            double t[100];
            NEED(2);
            n -= 2;
            if (k < 0 || k > n) return;
            if (!k) break;
            j %= k;
            if (j < 0) j += k;
            memcpy(t, s + n - k, (size_t)k * sizeof *t);
            for (int q = 0; q < k; q++) s[n - k + (q + j) % k] = t[q];
            break; }
        }
    }
    for (int i = f->n - 1; i >= 0 && n > 0; i--) out[i] = s[--n];
}

static void eval(const pk_func *f, const double *in, int n_in, double *out, int depth) {
    double x[PK_MAXN];
    for (int i = 0; i < f->n && i < PK_MAXN; i++) out[i] = 0;
    if (depth > 10) return;
    if (f->type == 9) { for (int i = 0; i < f->k; i++) { double t[PK_MAXN]; eval(f->f[i], in, n_in, t, depth + 1); out[i] = t[0]; } return; }
    for (int i = 0; i < f->m && i < PK_MAXN; i++) { double v = i < n_in ? in[i] : 0; x[i] = !(v >= f->dom[2 * i]) ? f->dom[2 * i] : v > f->dom[2 * i + 1] ? f->dom[2 * i + 1] : v; }
    if (f->type == 2) { double t = f->e == 1 ? x[0] : pk_pow(x[0], f->e); for (int i = 0; i < f->n; i++) out[i] = f->c0[i] + t * (f->c1[i] - f->c0[i]); }
    else if (f->type == 3) {
        int i = 0;
        while (i < f->k - 1 && x[0] >= f->bounds[i]) i++;
        double lo = i ? f->bounds[i - 1] : f->dom[0], hi = i < f->k - 1 ? f->bounds[i] : f->dom[1], e0 = f->bounds[f->k + 2 * i], e1 = f->bounds[f->k + 2 * i + 1], t[PK_MAXN];
        double v = hi > lo ? e0 + (x[0] - lo) * (e1 - e0) / (hi - lo) : e0;
        eval(f->f[i], &v, 1, t, depth + 1);
        for (int k = 0; k < f->n; k++) out[k] = t[k];
    } else if (f->type == 0) {
        int lo[8];
        double fr[8];
        for (int i = 0; i < f->m; i++) {
            double w = f->dom[2 * i + 1] - f->dom[2 * i], e = w != 0 ? f->enc[2 * i] + (x[i] - f->dom[2 * i]) * (f->enc[2 * i + 1] - f->enc[2 * i]) / w : f->enc[2 * i];
            e = pk_clamp(e, 0, f->size[i] - 1);
            if (e != e) e = 0;
            lo[i] = (int)e;
            if (lo[i] >= f->size[i] - 1 && lo[i] > 0) lo[i] = f->size[i] - 2;
            fr[i] = e - lo[i];
        }
        for (int k = 0; k < f->n; k++) {
            double v = 0;
            for (int c = 0; c < 1 << f->m; c++) {            /* between the samples around it */
                double w = 1;
                size_t at = 0, st = 1;
                for (int i = 0; i < f->m; i++) { int up = c >> i & 1; w *= up ? fr[i] : 1 - fr[i]; at += st * (size_t)(lo[i] + (up && f->size[i] > 1)); st *= (size_t)f->size[i]; }
                if (w != 0) v += w * (double)f->s[at * (size_t)f->n + (size_t)k];
            }
            out[k] = f->dec[2 * k] + v * (f->dec[2 * k + 1] - f->dec[2 * k]);
        }
    } else if (f->type == 4) calc(f, x, out);
    if (f->has_rng) for (int i = 0; i < f->n; i++) out[i] = !(out[i] >= f->rng[2 * i]) ? f->rng[2 * i] : out[i] > f->rng[2 * i + 1] ? f->rng[2 * i + 1] : out[i];
}
void pk_eval(const pk_func *f, const double *in, int n_in, double *out, int n_out) {
    double t[PK_MAXN] = { 0 };
    eval(f, in, n_in, t, 0);
    for (int i = 0; i < n_out; i++) out[i] = i < f->n ? t[i] : 0;
}

/* --- colour spaces ----------------------------------------------------------------------------------- */

const pk_cs pk_gray = { .kind = PK_CS_GRAY, .n = 1 }, pk_rgb = { .kind = PK_CS_RGB, .n = 3 }, pk_cmyk = { .kind = PK_CS_CMYK, .n = 4 };

static const pk_cs *cs_load(pk_document *d, pk_obj *o, pk_obj *res, int depth) {
    if (depth > 8) return NULL;
    o = pk_resolve(d, o);
    if (o->type == PK_NAME) {
        const char *n = o->u.str.s;
        if (strcmp(n, "DeviceGray") == 0 || strcmp(n, "G") == 0 || strcmp(n, "CalGray") == 0) return &pk_gray;
        if (strcmp(n, "DeviceRGB") == 0 || strcmp(n, "RGB") == 0 || strcmp(n, "CalRGB") == 0) return &pk_rgb;
        if (strcmp(n, "DeviceCMYK") == 0 || strcmp(n, "CMYK") == 0) return &pk_cmyk;
        if (strcmp(n, "Pattern") == 0) { static const pk_cs p = { .kind = PK_CS_PATTERN }; return &p; }
        pk_obj *v = res ? pk_get(d, pk_get(d, res, "ColorSpace"), n) : o;
        return v->type != PK_NULL && !(v->type == PK_NAME && strcmp(v->u.str.s, n) == 0) ? cs_load(d, v, res, depth + 1) : NULL;
    }
    if (o->type != PK_ARRAY || !pk_len(o)) return NULL;
    pk_cs *c = pk_cache_get(d, o, 'c');
    if (c) return c->n || c->kind == PK_CS_PATTERN ? c : NULL;
    const char *k = pk_name(pk_at(d, o, 0));
    if (pk_len(o) == 1) return cs_load(d, pk_at(d, o, 0), res, depth + 1);
    if (!(c = pk_aalloc(&d->a, sizeof *c))) return NULL;
    pk_cache_put(d, o, 'c', c);
    pk_obj *p = pk_at(d, o, 1);
    c->white[0] = 0.9505; c->white[1] = 1; c->white[2] = 1.089;
    if (strcmp(k, "CalGray") == 0) { c->kind = PK_CS_CALGRAY; pk_numbers(d, pk_get(d, p, "WhitePoint"), c->white, 3); c->gamma[0] = pk_num(pk_get(d, p, "Gamma")); if (!(c->gamma[0] > 0)) c->gamma[0] = 1; c->n = 1; return c; }
    if (strcmp(k, "CalRGB") == 0) {
        c->kind = PK_CS_CALRGB;
        pk_numbers(d, pk_get(d, p, "WhitePoint"), c->white, 3);
        if (pk_numbers(d, pk_get(d, p, "Gamma"), c->gamma, 3) < 3) c->gamma[0] = c->gamma[1] = c->gamma[2] = 1;
        if (pk_numbers(d, pk_get(d, p, "Matrix"), c->mat, 9) < 9) { memset(c->mat, 0, sizeof c->mat); c->mat[0] = c->mat[4] = c->mat[8] = 1; }
        c->n = 3;
        return c;
    }
    if (strcmp(k, "Lab") == 0) {
        c->kind = PK_CS_LAB;
        pk_numbers(d, pk_get(d, p, "WhitePoint"), c->white, 3);
        if (pk_numbers(d, pk_get(d, p, "Range"), c->range, 4) < 4) { c->range[0] = c->range[2] = -100; c->range[1] = c->range[3] = 100; }
        c->n = 3;
        return c;
    }
    if (strcmp(k, "ICCBased") == 0) {
        int n = pk_toint(pk_get(d, p, "N"), 0);
        const pk_cs *alt = cs_load(d, pk_get(d, p, "Alternate"), res, depth + 1);
        if (alt && alt->kind == PK_CS_LAB && alt->n == n) { *c = *alt; return c; }
        const pk_cs *b = n == 1 ? &pk_gray : n == 3 ? &pk_rgb : n == 4 ? &pk_cmyk : alt;
        if (!b) return NULL;
        *c = *b;
        return c;
    }
    if (strcmp(k, "Indexed") == 0 || strcmp(k, "I") == 0) {
        const pk_cs *b = cs_load(d, p, res, depth + 1);
        pk_obj *t = pk_at(d, o, 3);
        size_t len = 0;
        int hi = pk_toint(pk_at(d, o, 2), 0);
        if (!b || !b->n || b->kind == PK_CS_INDEXED || b->kind == PK_CS_PATTERN || hi < 0) return NULL;
        if (hi > 255) hi = 255;
        size_t want = (size_t)(hi + 1) * (size_t)b->n;
        if (!(c->table = pk_aalloc(&d->a, want))) return NULL;
        if (t->type == PK_STRING) memcpy(c->table, t->u.str.s, t->u.str.n < want ? t->u.str.n : want);
        else { uint8_t *s = pk_load_stream(d, t, want, &len, NULL); if (s) memcpy(c->table, s, len < want ? len : want); pk_free(d->ctx, s); }
        c->kind = PK_CS_INDEXED; c->base = (pk_cs *)b; c->hival = hi; c->n = 1;
        return c;
    }
    if (strcmp(k, "Separation") == 0 || strcmp(k, "DeviceN") == 0) {
        const pk_cs *b = cs_load(d, pk_at(d, o, 2), res, depth + 1);
        int n = p->type == PK_ARRAY ? pk_len(p) : 1;
        if (!b || !b->n || b->kind == PK_CS_PATTERN || n < 1 || n > PK_MAXN) return NULL;
        c->tint = pk_load_func(d, pk_at(d, o, 3));
        if (p->type == PK_NAME) { c->none = strcmp(p->u.str.s, "None") == 0; c->all = strcmp(p->u.str.s, "All") == 0; }
        else { c->none = 1; for (int i = 0; i < n; i++) if (!pk_name_is(pk_at(d, p, i), "None")) c->none = 0; }
        if (!c->tint && !c->all) return NULL;
        c->kind = PK_CS_SEP; c->base = (pk_cs *)b; c->n = n;
        return c;
    }
    if (strcmp(k, "Pattern") == 0) { c->kind = PK_CS_PATTERN; c->base = (pk_cs *)cs_load(d, p, res, depth + 1); return c; }
    return cs_load(d, pk_at(d, o, 0), res, depth + 1);
}
const pk_cs *pk_load_cs(pk_document *d, pk_obj *o, pk_obj *res) { return cs_load(d, o, res, 0); }

void pk_cs_initial(const pk_cs *cs, double *c) {
    for (int i = 0; i < PK_MAXN; i++) c[i] = cs->kind == PK_CS_SEP ? 1 : 0;
    if (cs->kind == PK_CS_CMYK) c[3] = 1;
    if (cs->kind == PK_CS_LAB) { c[1] = pk_clamp(0, cs->range[0], cs->range[1]); c[2] = pk_clamp(0, cs->range[2], cs->range[3]); }
}

void pk_cs_decode(const pk_cs *cs, int bpc, double *dec) {
    for (int i = 0; i < cs->n; i++) { dec[2 * i] = 0; dec[2 * i + 1] = 1; }
    if (cs->kind == PK_CS_INDEXED) dec[1] = (1 << bpc) - 1;
    if (cs->kind == PK_CS_LAB) { dec[1] = 100; for (int i = 0; i < 4; i++) dec[2 + i] = cs->range[i]; }
}

static double srgb(double v) { return !(v > 0) ? 0 : v >= 1 ? 1 : v <= 0.0031308 ? 12.92 * v : 1.055 * pk_pow(v, 1 / 2.4) - 0.055; }
static void from_xyz(const pk_cs *cs, double x, double y, double z, float rgb[3]) {
    /* From its own white to D65's, each part by itself. */
    if (cs->white[0] > 0) x *= 0.9505 / cs->white[0];
    if (cs->white[2] > 0) z *= 1.089 / cs->white[2];
    rgb[0] = (float)srgb(3.2406 * x - 1.5372 * y - 0.4986 * z);
    rgb[1] = (float)srgb(-0.9689 * x + 1.8758 * y + 0.0415 * z);
    rgb[2] = (float)srgb(0.0557 * x - 0.2040 * y + 1.0570 * z);
}

/* Ink on paper as presses lay it (US Web Coated), not by plain subtraction: the colour of
 * every mix of cyan, magenta, yellow and black in quarters, black quickest, as measured
 * from what MuPDF and PDFium draw, which are all but the same; and between them in a
 * straight line each way. */
static const uint8_t INK[625][3] = {
    {255,255,255}, {198,200,202}, {147,149,152}, {98,99,102}, {34,31,32},
    {255,250,204}, {201,198,162}, {150,147,122}, {99,98,80}, {32,29,17},
    {255,247,154}, {203,194,122}, {150,144,90}, {100,96,57}, {30,27,0},
    {255,244,96}, {203,192,78}, {150,142,56}, {100,94,30}, {28,26,0},
    {255,241,0}, {204,190,0}, {150,141,0}, {99,93,0}, {26,26,0},
    {249,204,223}, {195,160,178}, {146,119,134}, {98,78,88}, {35,12,21},
    {252,200,180}, {196,158,144}, {146,117,107}, {98,76,69}, {33,12,4},
    {252,198,137}, {198,156,110}, {146,116,80}, {97,75,48}, {31,11,0},
    {254,196,89}, {198,154,70}, {146,114,48}, {97,74,22}, {29,10,0},
    {254,194,14}, {198,152,9}, {146,113,0}, {98,73,0}, {28,10,0},
    {244,153,194}, {192,120,154}, {143,88,115}, {97,54,75}, {35,0,8},
    {246,152,156}, {192,120,126}, {143,88,92}, {96,54,58}, {34,0,0},
    {246,150,122}, {194,118,96}, {144,86,69}, {96,53,39}, {32,0,0},
    {247,148,81}, {193,117,62}, {143,86,42}, {96,52,14}, {30,0,0},
    {247,147,29}, {194,116,20}, {144,85,0}, {96,52,0}, {30,0,0},
    {240,102,166}, {188,79,132}, {141,54,98}, {96,26,63}, {33,0,0},
    {240,102,135}, {190,79,108}, {141,55,78}, {96,28,46}, {32,0,0},
    {241,102,106}, {189,78,82}, {141,55,58}, {94,28,30}, {31,0,0},
    {242,102,72}, {190,79,56}, {141,55,34}, {94,28,6}, {30,0,0},
    {242,100,33}, {190,78,22}, {140,55,1}, {94,29,0}, {30,0,0},
    {236,1,140}, {186,0,111}, {140,0,82}, {95,0,50}, {28,0,0},
    {236,6,114}, {186,0,90}, {139,0,64}, {94,0,36}, {28,0,0},
    {238,18,90}, {186,6,69}, {139,0,47}, {94,0,20}, {28,0,0},
    {237,26,64}, {186,13,48}, {138,0,28}, {93,0,0}, {28,0,0},
    {238,28,36}, {186,18,24}, {139,2,2}, {93,0,0}, {28,0,0},
    {184,229,250}, {146,182,199}, {108,136,149}, {70,90,100}, {11,26,34},
    {192,226,202}, {150,179,162}, {110,133,121}, {71,88,80}, {8,24,20},
    {196,222,155}, {154,176,124}, {112,131,92}, {72,87,58}, {5,24,1},
    {199,220,104}, {155,174,84}, {113,129,60}, {72,86,34}, {2,24,0},
    {202,219,42}, {157,172,32}, {114,128,16}, {72,85,0}, {2,23,0},
    {187,183,218}, {148,146,176}, {110,109,132}, {72,70,88}, {16,5,23},
    {192,182,178}, {152,145,144}, {112,108,106}, {73,70,69}, {14,6,7},
    {195,180,139}, {153,143,110}, {113,106,81}, {73,68,50}, {11,6,0},
    {196,178,96}, {154,141,75}, {113,104,53}, {73,68,27}, {7,7,0},
    {199,177,46}, {156,140,32}, {114,104,16}, {73,67,0}, {6,8,0},
    {188,140,190}, {150,112,154}, {112,82,114}, {74,49,75}, {16,0,12},
    {192,139,156}, {152,111,125}, {113,81,92}, {74,48,58}, {14,0,0},
    {194,138,122}, {152,110,97}, {113,80,70}, {74,48,40}, {12,0,0},
    {195,138,87}, {153,108,67}, {112,79,46}, {74,48,19}, {10,0,0},
    {196,136,47}, {154,108,32}, {113,78,14}, {73,48,0}, {9,0,0},
    {188,96,166}, {150,74,132}, {112,51,98}, {74,22,63}, {12,0,1},
    {192,96,136}, {152,74,108}, {112,52,79}, {74,24,48}, {10,0,0},
    {192,96,107}, {152,75,84}, {112,52,60}, {74,25,32}, {10,0,0},
    {193,96,78}, {152,75,59}, {112,52,39}, {74,26,12}, {10,0,0},
    {194,96,46}, {153,74,31}, {112,52,12}, {73,26,0}, {10,0,0},
    {188,26,141}, {150,4,112}, {113,0,82}, {75,0,51}, {12,0,0},
    {191,30,116}, {151,13,92}, {112,0,66}, {75,0,38}, {11,0,0},
    {191,35,93}, {151,20,72}, {112,0,50}, {74,0,24}, {10,0,0},
    {192,38,69}, {151,24,51}, {112,4,32}, {74,0,3}, {10,0,0},
    {192,38,45}, {152,26,30}, {112,8,9}, {73,0,0}, {10,0,0},
    {108,207,246}, {86,165,196}, {60,123,147}, {32,82,100}, {0,21,34},
    {122,204,200}, {96,163,160}, {68,122,120}, {37,81,80}, {0,21,21},
    {128,202,156}, {102,160,124}, {71,120,92}, {40,79,59}, {0,21,4},
    {134,200,111}, {104,158,88}, {74,118,64}, {42,78,37}, {0,20,0},
    {140,198,62}, {108,158,48}, {75,117,32}, {42,78,7}, {0,20,0},
    {124,167,216}, {100,134,174}, {72,100,130}, {44,64,88}, {0,0,25},
    {132,166,177}, {106,133,142}, {76,98,106}, {45,63,69}, {0,2,10},
    {138,164,140}, {108,131,111}, {78,98,82}, {46,62,50}, {0,2,0},
    {141,162,101}, {110,130,79}, {79,96,56}, {47,62,30}, {0,2,0},
    {144,162,60}, {112,128,46}, {80,95,28}, {48,61,2}, {0,2,0},
    {135,129,189}, {108,103,152}, {79,74,114}, {49,44,75}, {0,0,14},
    {140,129,156}, {111,102,125}, {81,74,92}, {50,44,59}, {0,0,0},
    {142,128,124}, {112,102,98}, {82,74,72}, {50,44,42}, {0,0,0},
    {144,127,91}, {114,101,71}, {82,73,48}, {50,44,23}, {0,0,0},
    {147,126,58}, {115,100,42}, {83,73,24}, {50,44,0}, {0,0,0},
    {141,91,166}, {112,70,132}, {82,48,99}, {53,18,64}, {2,0,3},
    {144,91,136}, {114,71,109}, {84,48,80}, {53,20,50}, {0,0,0},
    {146,92,110}, {114,71,86}, {84,49,62}, {53,22,34}, {0,0,0},
    {147,92,82}, {116,71,62}, {84,49,42}, {52,24,16}, {0,0,0},
    {148,91,54}, {117,71,38}, {84,50,20}, {52,24,0}, {0,0,0},
    {144,38,143}, {116,18,114}, {86,0,84}, {54,0,53}, {3,0,0},
    {147,40,118}, {117,24,94}, {86,0,68}, {54,0,40}, {2,0,0},
    {148,43,96}, {117,28,75}, {86,6,52}, {54,0,26}, {1,0,0},
    {148,45,74}, {117,30,55}, {86,11,34}, {54,0,8}, {0,0,0},
    {150,46,51}, {118,32,35}, {86,14,15}, {53,0,0}, {0,0,0},
    {0,188,242}, {0,150,194}, {0,113,146}, {0,74,99}, {0,16,34},
    {2,186,198}, {0,149,158}, {0,111,119}, {0,74,80}, {0,16,22},
    {4,184,156}, {2,146,125}, {0,110,92}, {0,73,60}, {0,16,6},
    {42,181,114}, {30,145,91}, {0,109,67}, {0,72,40}, {0,15,0},
    {57,180,74}, {38,144,58}, {10,108,40}, {0,72,16}, {0,15,0},
    {28,153,214}, {24,123,171}, {2,91,130}, {0,58,87}, {0,0,26},
    {55,152,176}, {42,122,142}, {22,90,106}, {0,58,70}, {0,0,11},
    {67,151,140}, {50,120,112}, {29,90,82}, {0,57,52}, {0,0,0},
    {75,150,104}, {56,120,82}, {34,89,59}, {2,57,32}, {0,2,0},
    {81,148,69}, {60,118,53}, {36,88,35}, {5,56,10}, {0,2,0},
    {73,120,188}, {57,96,151}, {38,69,114}, {14,39,75}, {0,0,16},
    {82,120,156}, {64,95,124}, {42,69,93}, {18,40,59}, {0,0,1},
    {86,119,125}, {66,94,99}, {45,69,72}, {19,40,44}, {0,0,0},
    {90,118,94}, {70,94,73}, {46,68,51}, {20,40,26}, {0,0,0},
    {93,118,64}, {72,93,48}, {48,68,30}, {20,40,2}, {0,0,0},
    {90,87,165}, {72,67,132}, {50,44,99}, {26,16,64}, {0,0,4},
    {95,87,138}, {75,68,110}, {52,46,81}, {27,18,50}, {0,0,0},
    {97,88,112}, {76,68,88}, {53,46,63}, {27,20,36}, {0,0,0},
    {100,87,85}, {77,68,65}, {54,46,44}, {28,22,20}, {0,0,0},
    {101,87,60}, {79,68,44}, {54,47,25}, {27,22,0}, {0,0,0},
    {101,44,144}, {80,26,116}, {58,0,86}, {32,0,55}, {0,0,0},
    {104,46,120}, {82,30,96}, {58,7,70}, {32,0,42}, {0,0,0},
    {104,48,99}, {82,32,77}, {58,12,54}, {32,0,28}, {0,0,0},
    {105,50,76}, {83,34,57}, {58,16,38}, {32,0,12}, {0,0,0},
    {106,51,54}, {83,35,38}, {58,17,20}, {31,0,0}, {0,0,0},
    {0,174,239}, {0,139,192}, {0,104,144}, {0,68,98}, {0,9,36},
    {0,171,196}, {0,138,158}, {0,103,118}, {0,68,79}, {0,10,22},
    {0,169,156}, {0,136,126}, {0,102,94}, {0,68,60}, {0,10,6},
    {0,166,118}, {0,134,94}, {0,101,69}, {0,67,42}, {0,10,0},
    {0,165,80}, {0,133,64}, {0,101,46}, {0,68,22}, {0,11,0},
    {0,143,212}, {0,114,170}, {0,84,128}, {0,52,86}, {0,0,26},
    {0,141,176}, {0,114,140}, {0,84,105}, {0,53,69}, {0,0,12},
    {0,140,140}, {0,112,112}, {0,83,83}, {0,52,52}, {0,0,0},
    {0,138,106}, {0,111,84}, {0,82,62}, {0,52,35}, {0,0,0},
    {0,138,76}, {0,110,58}, {0,82,40}, {0,52,15}, {0,0,0},
    {0,114,188}, {0,89,150}, {0,64,113}, {0,34,75}, {0,0,16},
    {0,112,156}, {0,89,124}, {0,64,92}, {0,36,60}, {0,0,2},
    {0,112,126}, {0,88,100}, {0,64,73}, {0,36,44}, {0,0,0},
    {0,111,96}, {0,88,76}, {0,64,53}, {0,36,28}, {0,0,0},
    {0,111,69}, {0,88,52}, {0,63,34}, {0,36,8}, {0,0,0},
    {0,84,166}, {0,64,134}, {0,42,100}, {0,12,64}, {0,0,6},
    {2,84,138}, {1,64,110}, {0,43,81}, {0,16,51}, {0,0,0},
    {18,84,113}, {8,65,89}, {0,44,64}, {0,18,36}, {0,0,0},
    {27,84,87}, {17,65,67}, {0,44,46}, {0,20,21}, {0,0,0},
    {32,84,63}, {22,65,46}, {1,44,28}, {0,19,1}, {0,0,0},
    {46,48,146}, {36,32,118}, {18,7,88}, {0,0,56}, {0,0,1},
    {49,50,122}, {38,34,97}, {21,12,71}, {0,0,42}, {0,0,0},
    {52,52,100}, {38,35,78}, {20,16,56}, {0,0,29}, {0,0,0},
    {52,53,78}, {40,36,60}, {22,18,39}, {0,0,13}, {0,0,0},
    {54,54,57}, {41,37,41}, {22,19,23}, {0,0,0}, {0,0,0},
};
static void from_cmyk(const double *in, float rgb[3]) {
    static const int STEP[4] = { 125, 25, 5, 1 };
    int at = 0;
    double f[4], o[3] = { 0, 0, 0 };
    for (int i = 0; i < 4; i++) { double v = pk_unit(in[i]) * 4; int k = v >= 3 ? 3 : (int)v; f[i] = v - k; at += k * STEP[i]; }
    for (int c = 0; c < 16; c++) {
        double w = 1;
        int i = at;
        for (int k = 0; k < 4; k++) { if (c >> k & 1) { w *= f[k]; i += STEP[k]; } else w *= 1 - f[k]; }
        if (w > 0) for (int k = 0; k < 3; k++) o[k] += w * INK[i][k];
    }
    for (int k = 0; k < 3; k++) rgb[k] = (float)pk_unit(o[k] / 255);
}

void pk_to_rgb(const pk_cs *cs, const double *c, float rgb[3]) {
    switch (cs->kind) {
    case PK_CS_GRAY: rgb[0] = rgb[1] = rgb[2] = (float)pk_unit(c[0]); return;
    case PK_CS_RGB: for (int i = 0; i < 3; i++) rgb[i] = (float)pk_unit(c[i]); return;
    case PK_CS_CMYK: from_cmyk(c, rgb); return;
    case PK_CS_CALGRAY: { double y = pk_pow(pk_unit(c[0]), cs->gamma[0]); rgb[0] = rgb[1] = rgb[2] = (float)srgb(y); return; }
    case PK_CS_CALRGB: {
        double a = pk_pow(pk_unit(c[0]), cs->gamma[0]), b = pk_pow(pk_unit(c[1]), cs->gamma[1]), d = pk_pow(pk_unit(c[2]), cs->gamma[2]);
        const double *m = cs->mat;
        from_xyz(cs, m[0] * a + m[3] * b + m[6] * d, m[1] * a + m[4] * b + m[7] * d, m[2] * a + m[5] * b + m[8] * d, rgb);
        return; }
    case PK_CS_LAB: {
        double l = (pk_clamp(c[0], 0, 100) + 16) / 116, v[3] = { l + pk_clamp(c[1], cs->range[0], cs->range[1]) / 500, l, l - pk_clamp(c[2], cs->range[2], cs->range[3]) / 200 };
        for (int i = 0; i < 3; i++) v[i] = cs->white[i] * (v[i] >= 6.0 / 29 ? v[i] * v[i] * v[i] : 108.0 / 841 * (v[i] - 4.0 / 29));
        from_xyz(cs, v[0], v[1], v[2], rgb);
        return; }
    case PK_CS_INDEXED: {
        int i = pk_int(c[0] + 0.5);
        double v[PK_MAXN], dec[2 * PK_MAXN];
        i = i < 0 ? 0 : i > cs->hival ? cs->hival : i;
        pk_cs_decode(cs->base, 8, dec);
        for (int k = 0; k < cs->base->n; k++) v[k] = dec[2 * k] + cs->table[i * cs->base->n + k] / 255.0 * (dec[2 * k + 1] - dec[2 * k]);
        pk_to_rgb(cs->base, v, rgb);
        return; }
    case PK_CS_SEP: {
        double v[PK_MAXN];
        if (cs->all && !cs->tint) { rgb[0] = rgb[1] = rgb[2] = (float)(1 - pk_unit(c[0])); return; }
        pk_eval(cs->tint, c, cs->n, v, cs->base->n);
        pk_to_rgb(cs->base, v, rgb);
        return; }
    case PK_CS_PATTERN: break;
    }
    rgb[0] = rgb[1] = rgb[2] = 0;
}
