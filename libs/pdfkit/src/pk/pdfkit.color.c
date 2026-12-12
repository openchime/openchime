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

/* Ink on paper as presses lay it (US Web Coated, fitted), not by plain subtraction. */
static void from_cmyk(const double *in, float rgb[3]) {
    double c = pk_unit(in[0]), m = pk_unit(in[1]), y = pk_unit(in[2]), k = pk_unit(in[3]);
    double r = 255 + c * (-4.387332384609988 * c + 54.48615194189176 * m + 18.82290502165302 * y + 212.25662451639585 * k - 285.2331026137004) +
               m * (1.7149763477362134 * m - 5.6096736904047315 * y - 17.873870861415444 * k - 5.497006427196366) + y * (-2.5217340131683033 * y - 21.248923337353073 * k + 17.5119270841813) + k * (-21.86122147463605 * k - 189.48180835922747);
    double g = 255 + c * (8.841041422036149 * c + 60.118027045597366 * m + 6.871425592049007 * y + 31.159100130055922 * k - 79.2970844816548) +
               m * (-15.310361306967817 * m + 17.575251261109482 * y + 131.35250912493976 * k - 190.9453302588951) + y * (4.444339102852739 * y + 9.8632861493405 * k - 24.86741582555878) + k * (-20.737325471181034 * k - 187.80453709719578);
    double b = 255 + c * (0.8842522430003296 * c + 8.078677503112928 * m + 30.89978309703729 * y - 0.23883238689178934 * k - 14.183576799673286) +
               m * (10.49593273432072 * m + 63.02378494754052 * y + 50.606957656360734 * k - 112.23884253719248) + y * (0.03296041114873217 * y + 115.60384449646641 * k - 193.58209356861505) + k * (-22.33816807309886 * k - 180.12613974708367);
    rgb[0] = (float)pk_unit(r / 255); rgb[1] = (float)pk_unit(g / 255); rgb[2] = (float)pk_unit(b / 255);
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
