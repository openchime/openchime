/*
 * Reading a PDF's objects (ISO 32000-2 §7): the lexer, the cross-reference in both its
 * forms, object streams, files saved over themselves, and the cross-reference made again
 * by looking at the whole file when the one it has is wrong.
 */
#include "pk/pdfkit.priv.h"

#include <stdlib.h>

#define MAX_OBJ 8388607          /* an object's number, at most (Annex C) */

static pk_obj g_nothing = { .type = PK_NULL };

/* --- the lexer ------------------------------------------------------------------------------- */

int pk_is_white(int c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == 0; }
int pk_is_delim(int c) { return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%'; }
static int regular(int c) { return !pk_is_white(c) && !pk_is_delim(c); }
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static void white(pk_lex *l) {
    while (l->p < l->end) {
        if (pk_is_white(*l->p)) l->p++;
        else if (*l->p == '%') while (l->p < l->end && *l->p != '\n' && *l->p != '\r') l->p++;
        else break;
    }
}

static pk_obj *mk(pk_lex *l, pk_type t) { pk_obj *o = pk_aalloc(l->a, sizeof *o); if (o) o->type = (uint8_t)t; return o; }

static pk_obj *text(pk_lex *l, pk_type t, const uint8_t *s, size_t n) {
    pk_obj *o = mk(l, t);
    char *c = o ? pk_aalloc(l->a, n + 1) : NULL;
    if (!c) return NULL;
    if (n) memcpy(c, s, n);
    o->u.str.s = c;
    o->u.str.n = n;
    return o;
}

/* A string's bytes are the object's it is in, and so is their encryption. */
static pk_obj *string(pk_lex *l, pk_buf *b) {
    pk_obj *o;
    uint8_t *out = NULL;
    long n = -1;
    if (l->doc && l->doc->crypt && l->num > 0 && l->doc->aes_str >= 0) n = pk_decrypt(l->doc, l->num, l->gen, l->doc->aes_str, b->p, b->n, &out);
    o = n >= 0 ? text(l, PK_STRING, out, (size_t)n) : text(l, PK_STRING, b->p, b->n);
    pk_buf_drop(l->a->ctx, b);
    return o;
}

static pk_obj *paren(pk_lex *l) {
    pk_buf b = { 0 };
    pk_context *c = l->a->ctx;
    int deep = 1;
    for (l->p++; l->p < l->end && pk_ok(c); ) {
        int ch = *l->p++;
        if (ch == '(') deep++;
        else if (ch == ')' && --deep == 0) break;
        else if (ch == '\r') { if (l->p < l->end && *l->p == '\n') l->p++; ch = '\n'; }
        else if (ch == '\\' && l->p < l->end) {
            ch = *l->p++;
            if (ch >= '0' && ch <= '7') {
                int v = ch - '0';
                for (int i = 0; i < 2 && l->p < l->end && *l->p >= '0' && *l->p <= '7'; i++) v = v * 8 + (*l->p++ - '0');
                ch = v & 255;
            } else if (ch == '\r' || ch == '\n') { if (ch == '\r' && l->p < l->end && *l->p == '\n') l->p++; continue; }
            else ch = ch == 'n' ? '\n' : ch == 'r' ? '\r' : ch == 't' ? '\t' : ch == 'b' ? '\b' : ch == 'f' ? '\f' : ch;
        }
        if (pk_buf_byte(c, &b, ch) != 0) break;
    }
    return string(l, &b);
}

static pk_obj *hexstr(pk_lex *l) {
    pk_buf b = { 0 };
    int hi = -1;
    for (l->p++; l->p < l->end && *l->p != '>'; l->p++) {
        int v = hexv(*l->p);
        if (v < 0) continue;
        if (hi < 0) hi = v; else { if (pk_buf_byte(l->a->ctx, &b, hi << 4 | v) != 0) break; hi = -1; }
    }
    if (l->p < l->end) l->p++;
    if (hi >= 0) pk_buf_byte(l->a->ctx, &b, hi << 4);
    return string(l, &b);
}

static pk_obj *name(pk_lex *l) {
    uint8_t s[256];
    size_t n = 0;
    for (l->p++; l->p < l->end && regular(*l->p); l->p++) {
        int c = *l->p;
        if (c == '#' && l->end - l->p > 2 && hexv(l->p[1]) >= 0 && hexv(l->p[2]) >= 0) { c = hexv(l->p[1]) << 4 | hexv(l->p[2]); l->p += 2; }
        if (n < sizeof s && c) s[n++] = (uint8_t)c;
    }
    return text(l, PK_NAME, s, n);
}

/* A number, as readers read the wrong ones too: "--5", "1.2.3", "5-3". */
static pk_obj *number(pk_lex *l) {
    int neg = 0, dot = 0, digits = 0;
    int64_t i = 0;
    double v = 0, f = 0.1;
    const uint8_t *s = l->p;
    while (l->p < l->end && (*l->p == '+' || *l->p == '-')) { neg |= *l->p == '-'; l->p++; }
    for (; l->p < l->end; l->p++) {
        int c = *l->p;
        if (c == '.') { if (dot) break; dot = 1; }
        else if (c >= '0' && c <= '9') {
            digits++;
            if (dot) { v += (c - '0') * f; f *= 0.1; }
            else { v = v * 10 + (c - '0'); if (i < INT64_MAX / 10 - 1) i = i * 10 + (c - '0'); }
        } else break;
    }
    if (l->p < l->end && (*l->p == '-' || *l->p == '.')) while (l->p < l->end && (*l->p == '-' || *l->p == '.' || (*l->p >= '0' && *l->p <= '9'))) l->p++;
    if (!digits && !dot) { if (l->p == s) l->p++; return text(l, PK_KEYWORD, s, (size_t)(l->p - s)); }
    if (l->p < l->end && regular(*l->p) && !l->content) {                 /* a word that only starts like one */
        while (l->p < l->end && regular(*l->p)) l->p++;
        return text(l, PK_KEYWORD, s, (size_t)(l->p - s));
    }
    pk_obj *o = mk(l, dot || v > 9e18 ? PK_REAL : PK_INT);
    if (!o) return NULL;
    if (o->type == PK_REAL) o->u.r = neg ? -v : v; else o->u.i = neg ? -i : i;
    return o;
}

static int isword(const pk_obj *o, const char *w) { return o && o->type == PK_KEYWORD && strcmp(o->u.str.s, w) == 0; }

/* "12 0 R" is a reference, "12 0" two numbers. */
static pk_obj *reference(pk_lex *l, pk_obj *a) {
    const uint8_t *keep = l->p;
    if (l->content || a->u.i < 0 || a->u.i > MAX_OBJ) return a;
    white(l);
    if (l->p >= l->end || *l->p < '0' || *l->p > '9') { l->p = keep; return a; }
    int64_t g = 0;
    int k = 0;
    for (; l->p < l->end && *l->p >= '0' && *l->p <= '9' && k < 6; l->p++, k++) g = g * 10 + (*l->p - '0');
    if (l->p >= l->end || !pk_is_white(*l->p)) { l->p = keep; return a; }
    white(l);
    if (l->p < l->end && *l->p == 'R' && (l->p + 1 >= l->end || !regular(l->p[1]))) {
        l->p++;
        int num = (int)a->u.i;
        a->type = PK_REF;
        a->u.ref.num = num;
        a->u.ref.gen = (int)g;
        return a;
    }
    l->p = keep;
    return a;
}

static pk_obj *array(pk_lex *l) {
    pk_obj *o = mk(l, PK_ARRAY), **v = NULL;
    pk_context *c = l->a->ctx;
    int n = 0, cap = 0;
    l->p++;
    while (o && pk_ok(c)) {
        white(l);
        if (l->p >= l->end) break;
        if (*l->p == ']') { l->p++; break; }
        const uint8_t *was = l->p;
        pk_obj *e = pk_parse(l);
        if (!e) break;
        if (e->type == PK_KEYWORD) { if (isword(e, "endobj") || isword(e, "endstream")) { l->p = was; break; } continue; }
        if (n == cap) {
            pk_obj **g = pk_realloc(c, v, (size_t)(cap ? cap * 2 : 8) * sizeof *g);
            if (!g) break;
            v = g;
            cap = cap ? cap * 2 : 8;
        }
        v[n++] = e;
    }
    if (o && n && (o->u.arr.v = pk_aalloc(l->a, (size_t)n * sizeof *v))) { memcpy(o->u.arr.v, v, (size_t)n * sizeof *v); o->u.arr.n = n; }
    pk_free(c, v);
    return o;
}

static pk_obj *dict(pk_lex *l) {
    pk_obj *o = mk(l, PK_DICT);
    pk_context *c = l->a->ctx;
    pk_pair *v = NULL;
    int n = 0, cap = 0;
    l->p += 2;
    while (o && pk_ok(c)) {
        white(l);
        if (l->p >= l->end) break;
        if (*l->p == '>') { l->p += l->end - l->p > 1 && l->p[1] == '>' ? 2 : 1; break; }
        const uint8_t *was = l->p;
        pk_obj *k = pk_parse(l);
        if (!k) break;
        if (k->type == PK_KEYWORD && (isword(k, "endobj") || isword(k, "stream"))) { l->p = was; break; }
        if (k->type != PK_NAME) continue;
        white(l);
        if (l->p < l->end && *l->p == '>') continue;
        was = l->p;
        pk_obj *e = pk_parse(l);
        if (!e) break;
        if (e->type == PK_KEYWORD) { if (isword(e, "endobj") || isword(e, "stream")) { l->p = was; break; } continue; }
        if (n == cap) {
            pk_pair *g = pk_realloc(c, v, (size_t)(cap ? cap * 2 : 8) * sizeof *g);
            if (!g) break;
            v = g;
            cap = cap ? cap * 2 : 8;
        }
        v[n++] = (pk_pair){ k->u.str.s, e };
    }
    if (o && n && (o->u.dict.v = pk_aalloc(l->a, (size_t)n * sizeof *v))) { memcpy(o->u.dict.v, v, (size_t)n * sizeof *v); o->u.dict.n = n; }
    pk_free(c, v);
    return o;
}

pk_obj *pk_parse(pk_lex *l) {
    pk_context *c = l->a->ctx;
    pk_obj *o;
    white(l);
    if (l->p >= l->end || !pk_ok(c)) return NULL;
    int ch = *l->p;
    if (ch == '(') return paren(l);
    if (ch == '/') return name(l);
    if (ch == '[' || (ch == '<' && l->end - l->p > 1 && l->p[1] == '<')) {
        if (l->depth >= c->lim.max_depth) { pk_fail(c, PK_E_DEPTH); return NULL; }
        l->depth++;
        o = ch == '[' ? array(l) : dict(l);
        l->depth--;
        return o;
    }
    if (ch == '<') return hexstr(l);
    if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.') { o = number(l); return o && o->type == PK_INT ? reference(l, o) : o; }
    const uint8_t *s = l->p;
    if (pk_is_delim(ch)) l->p++;
    else while (l->p < l->end && regular(*l->p)) l->p++;
    size_t n = (size_t)(l->p - s);
    if (n == 4 && memcmp(s, "true", 4) == 0) { if ((o = mk(l, PK_BOOL))) o->u.i = 1; return o; }
    if (n == 5 && memcmp(s, "false", 5) == 0) return mk(l, PK_BOOL);
    if (n == 4 && memcmp(s, "null", 4) == 0) return mk(l, PK_NULL);
    return text(l, PK_KEYWORD, s, n);
}

/* --- asking an object ---------------------------------------------------------------------------- */

double pk_num(const pk_obj *o) { return o->type == PK_INT ? (double)o->u.i : o->type == PK_REAL ? o->u.r : 0; }
int pk_toint(const pk_obj *o, int none) {
    if (o->type == PK_INT) return o->u.i > INT_MAX ? INT_MAX : o->u.i < INT_MIN ? INT_MIN : (int)o->u.i;
    return o->type == PK_REAL ? pk_int(o->u.r) : none;
}
const char *pk_name(const pk_obj *o) { return o->type == PK_NAME ? o->u.str.s : ""; }
int pk_name_is(const pk_obj *o, const char *s) { return o->type == PK_NAME && strcmp(o->u.str.s, s) == 0; }

static pk_obj *raw_get(pk_obj *d, const char *key) {
    if (pk_isdict(d)) for (int i = d->u.dict.n - 1; i >= 0; i--) if (strcmp(d->u.dict.v[i].key, key) == 0) return d->u.dict.v[i].val;
    return &g_nothing;
}
pk_obj *pk_get(pk_document *d, pk_obj *o, const char *key) { return pk_resolve(d, raw_get(pk_resolve(d, o), key)); }
pk_obj *pk_get2(pk_document *d, pk_obj *o, const char *key, const char *abbr) {
    pk_obj *v = pk_get(d, o, key);
    return v->type == PK_NULL ? pk_get(d, o, abbr) : v;
}
pk_obj *pk_at(pk_document *d, pk_obj *a, int i) { a = pk_resolve(d, a); return i >= 0 && i < pk_len(a) ? pk_resolve(d, a->u.arr.v[i]) : &g_nothing; }
int pk_numbers(pk_document *d, pk_obj *a, double *v, int n) {
    int k = 0;
    a = pk_resolve(d, a);
    for (; k < n && k < pk_len(a); k++) { pk_obj *o = pk_at(d, a, k); if (!pk_isnum(o)) break; v[k] = pk_num(o); }
    return k;
}
int pk_matrix_of(pk_document *d, pk_obj *a, pk_matrix *m) {
    double v[6];
    if (pk_numbers(d, a, v, 6) != 6) return 0;
    *m = (pk_matrix){ v[0], v[1], v[2], v[3], v[4], v[5] };
    return 1;
}
int pk_rect_of(pk_document *d, pk_obj *a, pk_rect *r) {
    double v[4];
    if (pk_numbers(d, a, v, 4) != 4) return 0;
    *r = (pk_rect){ v[0] < v[2] ? v[0] : v[2], v[1] < v[3] ? v[1] : v[3], v[0] < v[2] ? v[2] : v[0], v[1] < v[3] ? v[3] : v[1] };
    return 1;
}

/* --- an indirect object ------------------------------------------------------------------------------ */

static const uint8_t *find(const uint8_t *p, const uint8_t *end, const char *s) {
    size_t n = strlen(s);
    return (size_t)(end - p) >= n ? pk_find(p, (size_t)(end - p), s, n) : NULL;
}

/* The bytes of a stream whose dictionary has just been read, `l` at "stream". */
static void stream(pk_lex *l, pk_obj *o) {
    pk_document *d = l->doc;
    l->p += 6;
    while (l->p < l->end && (*l->p == ' ' || *l->p == '\t')) l->p++;
    if (l->p < l->end && *l->p == '\r') l->p++;
    if (l->p < l->end && *l->p == '\n') l->p++;
    const uint8_t *s = l->p, *e = NULL;
    pk_obj *len = raw_get(o, "Length");
    int64_t n = -1;
    if (len->type == PK_INT) n = len->u.i;
    else if (len->type == PK_REF && len->u.ref.num != l->num) { len = pk_resolve(d, len); if (len->type == PK_INT) n = len->u.i; }
    if (n >= 0 && n <= l->end - s) {                          /* right, when "endstream" is there */
        const uint8_t *q = s + n;
        while (q < l->end && pk_is_white(*q)) q++;
        if (l->end - q >= 9 && memcmp(q, "endstream", 9) == 0) e = s + n;
    }
    if (!e) {
        e = find(s, l->end, "endstream");
        const uint8_t *e2 = find(s, e ? e : l->end, "endobj");
        if (e2) e = e2;
        if (!e) e = l->end;
        if (e > s && e[-1] == '\n') e--;
        if (e > s && e[-1] == '\r') e--;
    }
    o->type = PK_STREAM;
    o->u.dict.data = s;
    o->u.dict.len = (size_t)(e - s);
    o->u.dict.num = l->num;
    o->u.dict.gen = l->gen;
}

/* "num gen obj" at `off`: the object, or NULL. `*num` 0 takes whichever it is, and says. */
static pk_obj *indirect(pk_document *d, int64_t off, int *num, int *gen) {
    if (off < 0 || (uint64_t)off >= d->len) return NULL;
    pk_lex l = { d->data + off, d->data + d->len, d, &d->a, 0, 0, 0, 1 };
    pk_obj *n = pk_parse(&l), *g = n && n->type == PK_INT ? pk_parse(&l) : NULL, *w = g && g->type == PK_INT ? pk_parse(&l) : NULL;
    if (!isword(w, "obj") || n->u.i < 0 || n->u.i > MAX_OBJ) return NULL;
    if (*num && n->u.i != *num) return NULL;
    *num = (int)n->u.i;
    if (gen) *gen = (int)g->u.i;
    l.num = *num;
    l.gen = (int)(g->u.i & 0xFFFF);
    l.content = 0;
    pk_obj *o = pk_parse(&l);
    if (!o) return NULL;
    if (o->type == PK_KEYWORD) return &g_nothing;
    if (o->type == PK_DICT) {
        white(&l);
        if (l.end - l.p > 6 && memcmp(l.p, "stream", 6) == 0) stream(&l, o);
    }
    return o;
}

/* Object `num`, `idx` in the object stream `stm`. */
static pk_obj *in_stream(pk_document *d, int num, int stm) {
    pk_obj ref = { .type = PK_REF, .u.ref = { stm, 0 } }, *s = pk_resolve(d, &ref), *got = NULL;
    if (s->type != PK_STREAM || stm >= d->n_xref || d->xref[stm].kind != 1) return NULL;
    size_t len = 0;
    uint8_t *b = pk_load_stream(d, s, 0, &len, NULL);
    int n = pk_toint(pk_get(d, s, "N"), 0), first = pk_toint(pk_get(d, s, "First"), 0);
    if (!b) return NULL;
    if (first > 0 && (size_t)first <= len) {
        /* Everything in it is read at once: what asks for one asks for its neighbours. */
        uint8_t *keep = pk_aalloc(&d->a, len + 1);
        pk_lex l = { keep, keep + first, d, &d->a, 0, 0, 0, 1 };
        if (keep) memcpy(keep, b, len);
        for (int i = 0; keep && i < n && pk_ok(d->ctx); i++) {
            pk_obj *on = pk_parse(&l), *oo = on ? pk_parse(&l) : NULL;
            if (!oo || on->type != PK_INT || oo->type != PK_INT) break;
            int64_t k = on->u.i, off = oo->u.i;
            if (k <= 0 || k >= d->n_xref || off < 0 || (size_t)off >= len - (size_t)first) continue;
            if (d->xref[k].kind != 2 || d->xref[k].off != stm || d->xref[k].obj) continue;
            pk_lex v = { keep + first + off, keep + len, d, &d->a, 0, 0, 0, 0 };
            pk_obj *o = pk_parse(&v);
            d->xref[k].obj = o && o->type != PK_KEYWORD ? o : &g_nothing;
            if (k == num) got = d->xref[k].obj;
        }
    }
    pk_free(d->ctx, b);
    return got;
}

pk_obj *pk_resolve(pk_document *d, pk_obj *o) {
    for (int hops = 0; o && o->type == PK_REF && hops < 32; hops++) {
        int num = o->u.ref.num;
        if (num <= 0 || num >= d->n_xref || d->xref[num].busy) return &g_nothing;
        pk_xref *x = &d->xref[num];
        if (!x->obj) {
            pk_obj *got = NULL;
            x->busy = 1;
            if (x->kind == 1) {
                int k = num;
                got = indirect(d, x->off, &k, NULL);
                /* Not where it was said to be: the whole file is looked through, once. */
                if (!got && !d->repaired && !d->ctx->err) {
                    d->xref[num].busy = 0;
                    if (pk_repair(d) == 0) { x = &d->xref[num < d->n_xref ? num : 0]; if (num < d->n_xref && x->kind) { x->busy = 1; k = num; got = x->obj ? x->obj : x->kind == 1 ? indirect(d, x->off, &k, NULL) : in_stream(d, num, (int)x->off); } }
                }
            } else if (x->kind == 2 && x->off != num) got = in_stream(d, num, (int)x->off);
            if (num < d->n_xref) { d->xref[num].busy = 0; if (!d->ctx->err || got) d->xref[num].obj = got ? got : &g_nothing; }
            return got ? (got->type == PK_REF ? pk_resolve(d, got) : got) : &g_nothing;
        }
        o = x->obj;
    }
    return o && o->type != PK_REF ? o : &g_nothing;
}

/* --- the cross-reference ------------------------------------------------------------------------------- */

static int room(pk_document *d, int64_t n) {
    if (n <= d->n_xref) return 0;
    if (n > MAX_OBJ + 1) return -1;
    int64_t cap = d->n_xref ? d->n_xref : 64;
    while (cap < n) cap *= 2;
    if (cap > MAX_OBJ + 1) cap = MAX_OBJ + 1;
    pk_xref *x = pk_realloc(d->ctx, d->xref, (size_t)cap * sizeof *x);
    if (!x) return -1;
    memset(x + d->n_xref, 0, (size_t)(cap - d->n_xref) * sizeof *x);
    d->xref = x;
    d->n_xref = (int)cap;
    return 0;
}

/* Entries already there are from a later save, and stand. kind 3 marks "free, and said so". */
static void entry(pk_document *d, int64_t num, int kind, int64_t off, int gen) {
    if (num < 0 || room(d, num + 1) != 0 || d->xref[num].kind) return;
    d->xref[num].kind = (uint8_t)(kind ? kind : 3);
    d->xref[num].off = off;
    d->xref[num].gen = gen;
}

static pk_obj *table(pk_document *d, pk_lex *l) {
    for (;;) {
        pk_obj *a = pk_parse(l);
        if (!a) return NULL;
        if (isword(a, "trailer")) break;
        pk_obj *b = pk_parse(l);
        if (a->type != PK_INT || !b || b->type != PK_INT || a->u.i < 0 || b->u.i < 0) return NULL;
        int64_t start = a->u.i;
        for (int64_t i = 0; i < b->u.i && pk_ok(d->ctx); i++) {
            const uint8_t *was = l->p;
            pk_obj *off = pk_parse(l), *gen = off ? pk_parse(l) : NULL, *k = gen ? pk_parse(l) : NULL;
            if (isword(off, "trailer")) { l->p = was; break; }
            if (!k || off->type != PK_INT || gen->type != PK_INT || k->type != PK_KEYWORD) return NULL;
            /* Some start at 1 what they mean for 0. */
            if (i == 0 && start == 1 && isword(k, "f") && gen->u.i == 65535) start = 0;
            entry(d, start + i, isword(k, "n") ? 1 : 0, off->u.i, (int)(gen->u.i & 0xFFFF));
        }
    }
    l->content = 0;
    pk_obj *t = pk_parse(l);
    return t && t->type == PK_DICT ? t : NULL;
}

static pk_obj *xref_stream(pk_document *d, int64_t off) {
    int num = 0;
    pk_obj *s = indirect(d, off, &num, NULL);
    if (!s || s->type != PK_STREAM || !pk_name_is(raw_get(s, "Type"), "XRef")) return NULL;
    double w[3], ix[2];
    if (pk_numbers(d, raw_get(s, "W"), w, 3) != 3) return NULL;
    int W[3] = { (int)w[0], (int)w[1], (int)w[2] }, size = pk_toint(raw_get(s, "Size"), 0);
    if (W[0] < 0 || W[1] < 0 || W[2] < 0 || W[0] > 8 || W[1] > 8 || W[2] > 8 || W[0] + W[1] + W[2] == 0) return NULL;
    size_t len = 0;
    int crypt = d->crypt;
    d->crypt = 0;                                             /* never encrypted itself */
    uint8_t *b = pk_load_stream(d, s, 0, &len, NULL), *p = b;
    d->crypt = crypt;
    if (!b) return NULL;
    pk_obj *index = raw_get(s, "Index");
    int pairs = index->type == PK_ARRAY ? pk_len(index) / 2 : 1;
    for (int k = 0; k < pairs; k++) {
        if (index->type == PK_ARRAY) { ix[0] = pk_num(pk_at(d, index, 2 * k)); ix[1] = pk_num(pk_at(d, index, 2 * k + 1)); } else { ix[0] = 0; ix[1] = size; }
        for (int64_t i = 0; i < (int64_t)ix[1] && (size_t)(b + len - p) >= (size_t)(W[0] + W[1] + W[2]) && pk_ok(d->ctx); i++) {
            uint64_t v[3] = { 1, 0, 0 };
            for (int f = 0; f < 3; f++) { if (W[f]) v[f] = 0; for (int j = 0; j < W[f]; j++) v[f] = v[f] << 8 | *p++; }
            if (v[0] > 2 || v[1] > INT64_MAX) continue;
            entry(d, (int64_t)ix[0] + i, (int)v[0], (int64_t)v[1], (int)(v[2] & 0xFFFFFF));
        }
    }
    pk_free(d->ctx, b);
    return s;
}

static int read_xref(pk_document *d) {
    const uint8_t *tail = d->data + (d->len > 2048 ? d->len - 2048 : 0), *end = d->data + d->len, *at = NULL;
    for (const uint8_t *p = tail; (p = find(p, end, "startxref")); p += 9) at = p;
    if (!at) return -1;
    pk_lex l = { at + 9, end, d, &d->a, 0, 0, 0, 1 };
    pk_obj *o = pk_parse(&l);
    int64_t off = o && o->type == PK_INT ? o->u.i : -1, seen[256];
    int n = 0;
    while (off >= 0 && (uint64_t)off < d->len && n < 256 && pk_ok(d->ctx)) {
        for (int i = 0; i < n; i++) if (seen[i] == off) off = -1;
        if (off < 0) break;
        seen[n++] = off;
        pk_lex x = { d->data + off, end, d, &d->a, 0, 0, 0, 1 };
        pk_obj *w = pk_parse(&x), *t;
        if (isword(w, "xref")) {
            if (!(t = table(d, &x))) return -1;
            /* A file for old readers and new: the objects only the new can see. */
            pk_obj *xs = raw_get(t, "XRefStm");
            if (xs->type == PK_INT) xref_stream(d, xs->u.i);
        } else if (!(t = xref_stream(d, off))) return -1;
        if (!d->trailer) d->trailer = t;
        pk_obj *prev = raw_get(t, "Prev");
        off = pk_isnum(prev) ? (int64_t)pk_num(prev) : -1;
    }
    return d->trailer ? 0 : -1;
}

/* The file looked through for every "n g obj": the last of each number is the one
 * meant. What they hold in object streams comes after, and the trailer is whichever
 * dictionary says where the pages are. */
int pk_repair(pk_document *d) {
    const uint8_t *p = d->data, *end = d->data + d->len;
    pk_obj *root = NULL, *enc = NULL, *id = NULL;
    if (d->repaired) return -1;
    d->repaired = 1;
    for (int i = 0; i < d->n_xref; i++) { uint8_t busy = d->xref[i].busy; memset(&d->xref[i], 0, sizeof d->xref[i]); d->xref[i].busy = busy; }
    for (const uint8_t *q; (q = find(p, end, "obj")) && pk_ok(d->ctx); p = q + 3) {
        if (q >= d->data + 3 && memcmp(q - 3, "end", 3) == 0) continue;
        const uint8_t *s = q;
        int64_t v[2] = { 0, 0 };
        int good = 1;
        for (int k = 1; k >= 0 && good; k--) {                /* backwards over the generation, then the number */
            while (s > d->data && pk_is_white(s[-1])) s--;
            const uint8_t *e = s;
            while (s > d->data && s[-1] >= '0' && s[-1] <= '9' && e - s < 10) s--;
            good = s < e;
            for (const uint8_t *c = s; c < e; c++) v[k] = v[k] * 10 + (*c - '0');
        }
        if (!good || v[0] <= 0 || v[0] > MAX_OBJ || room(d, v[0] + 1) != 0) continue;
        d->xref[v[0]] = (pk_xref){ 1, (int)(v[1] & 0xFFFF), s - d->data, NULL, d->xref[v[0]].busy };
    }
    for (p = d->data; (p = find(p, end, "trailer")) && pk_ok(d->ctx); p += 7) {
        pk_lex l = { p + 7, end, d, &d->a, 0, 0, 0, 0 };
        pk_obj *t = pk_parse(&l);
        if (!t || t->type != PK_DICT) continue;
        if (raw_get(t, "Root")->type == PK_REF) root = raw_get(t, "Root");
        if (raw_get(t, "Encrypt")->type != PK_NULL) enc = raw_get(t, "Encrypt");
        if (raw_get(t, "ID")->type == PK_ARRAY) id = raw_get(t, "ID");
    }
    /* A cross-reference stream's dictionary is a trailer too. Object streams' contents
     * come under whatever is in the file itself. */
    int n = d->n_xref, crypt = d->crypt;
    pk_obj *catalog = NULL;
    for (int i = 1; i < n && pk_ok(d->ctx); i++) {
        if (d->xref[i].kind != 1) continue;
        int k = i;
        pk_obj *o = indirect(d, d->xref[i].off, &k, NULL);
        if (!o || !pk_isdict(o)) continue;
        pk_obj *t = raw_get(o, "Type");
        if (pk_name_is(t, "XRef")) {
            if (raw_get(o, "Root")->type == PK_REF) root = raw_get(o, "Root");
            if (raw_get(o, "Encrypt")->type != PK_NULL) enc = raw_get(o, "Encrypt");
            if (raw_get(o, "ID")->type == PK_ARRAY) id = raw_get(o, "ID");
        } else if (pk_name_is(t, "Catalog")) {
            pk_obj *r = pk_aalloc(&d->a, sizeof *r);
            if (r) { r->type = PK_REF; r->u.ref.num = i; catalog = r; }
        }
    }
    if (!root) root = catalog;
    pk_obj *t = pk_aalloc(&d->a, sizeof *t);
    if (!t || !(t->u.dict.v = pk_aalloc(&d->a, 3 * sizeof(pk_pair)))) return -1;
    t->type = PK_DICT;
    if (root) t->u.dict.v[t->u.dict.n++] = (pk_pair){ "Root", root };
    if (enc) t->u.dict.v[t->u.dict.n++] = (pk_pair){ "Encrypt", enc };
    if (id) t->u.dict.v[t->u.dict.n++] = (pk_pair){ "ID", id };
    if (!d->trailer || root) d->trailer = t;
    if (enc && !crypt && !d->encrypt) return root ? 0 : -1;   /* what is in object streams is read once the key is known */
    for (int i = 1; i < n && pk_ok(d->ctx); i++) {
        if (d->xref[i].kind != 1) continue;
        int k = i;
        pk_obj *o = indirect(d, d->xref[i].off, &k, NULL);
        if (!o || o->type != PK_STREAM || !pk_name_is(raw_get(o, "Type"), "ObjStm")) continue;
        size_t len = 0;
        uint8_t *b = pk_load_stream(d, o, 0, &len, NULL);
        int count = pk_toint(pk_get(d, o, "N"), 0);
        pk_lex l = { b, b ? b + len : NULL, d, &d->a, 0, 0, 0, 1 };
        for (int j = 0; b && j < count; j++) {
            pk_obj *num = pk_parse(&l), *off = num ? pk_parse(&l) : NULL;
            if (!off || num->type != PK_INT) break;
            if (num->u.i > 0 && num->u.i <= MAX_OBJ && room(d, num->u.i + 1) == 0 && d->xref[num->u.i].kind != 1)
                d->xref[num->u.i] = (pk_xref){ 2, j, i, NULL, d->xref[num->u.i].busy };
        }
        pk_free(d->ctx, b);
    }
    if (!root) {                                              /* a catalog inside one */
        for (int i = 1; i < d->n_xref && !root && pk_ok(d->ctx); i++) if (d->xref[i].kind == 2) {
            pk_obj ref = { .type = PK_REF, .u.ref = { i, 0 } };
            if (pk_name_is(raw_get(pk_resolve(d, &ref), "Type"), "Catalog")) {
                pk_obj *r = pk_aalloc(&d->a, sizeof *r);
                if (!r) break;
                *r = ref;
                root = r;
                t->u.dict.v[t->u.dict.n++] = (pk_pair){ "Root", root };
                d->trailer = t;
            }
        }
    }
    return root ? 0 : -1;
}

/* --- the document ------------------------------------------------------------------------------------------- */

void *pk_cache_get(pk_document *d, const void *key, int kind) {
    for (pk_cached *c = d->cache; c; c = c->next) if (c->key == key && c->kind == kind) return c->val;
    return NULL;
}
void pk_cache_put(pk_document *d, const void *key, int kind, void *val) {
    pk_cached *c = pk_aalloc(&d->a, sizeof *c);
    if (c) { c->next = d->cache; c->key = key; c->kind = kind; c->val = val; d->cache = c; }
}

/* Pages in order, however the tree that holds them is broken. */
static void walk(pk_document *d, pk_obj *node, int depth, int *cap, uint8_t *seen) {
    pk_obj *r = node;
    if (r->type == PK_REF) {
        int n = r->u.ref.num;
        if (n <= 0 || n >= d->n_xref || seen[n / 8] >> (n % 8) & 1) return;
        seen[n / 8] |= (uint8_t)(1 << (n % 8));
    }
    r = pk_resolve(d, node);
    if (!pk_isdict(r) || depth > d->ctx->lim.max_depth || !pk_ok(d->ctx)) return;
    pk_obj *kids = pk_get(d, r, "Kids");
    if (kids->type == PK_ARRAY && !pk_name_is(pk_get(d, r, "Type"), "Page")) { for (int i = 0; i < pk_len(kids); i++) walk(d, kids->u.arr.v[i], depth + 1, cap, seen); return; }
    if (d->n_pages == *cap) {
        int c = *cap ? *cap * 2 : 16;
        pk_obj **g = pk_realloc(d->ctx, d->pages, (size_t)c * sizeof *g);
        if (!g) return;
        d->pages = g;
        *cap = c;
    }
    d->pages[d->n_pages++] = r;
}

static int find_pages(pk_document *d) {
    d->root = pk_get(d, d->trailer, "Root");
    pk_obj *pages = raw_get(d->root, "Pages");
    int cap = 0;
    d->n_pages = 0;
    pk_free(d->ctx, d->pages);
    d->pages = NULL;
    uint8_t *seen = pk_calloc(d->ctx, (size_t)d->n_xref / 8 + 1, 1);
    if (!seen) return -1;
    if (pages->type != PK_NULL) walk(d, pages, 0, &cap, seen);
    pk_free(d->ctx, seen);
    return d->n_pages ? 0 : -1;
}

/* Optional content groups that are off as the file opens (§8.11.4). */
static void layers(pk_document *d) {
    pk_obj *oc = pk_get(d, d->root, "OCProperties"), *cfg = pk_get(d, oc, "D"), *all = pk_get(d, oc, "OCGs");
    if (!pk_isdict(oc) || !(d->oc_off = pk_calloc(d->ctx, (size_t)d->n_xref + 1, 1))) return;
    d->n_oc_off = d->n_xref;
    pk_obj *lists[2] = { pk_get(d, cfg, "OFF"), pk_get(d, cfg, "ON") };
    if (pk_name_is(pk_get(d, cfg, "BaseState"), "OFF")) for (int i = 0; i < pk_len(all); i++) if (all->u.arr.v[i]->type == PK_REF && all->u.arr.v[i]->u.ref.num < d->n_oc_off && all->u.arr.v[i]->u.ref.num > 0) d->oc_off[all->u.arr.v[i]->u.ref.num] = 1;
    for (int k = 0; k < 2; k++) for (int i = 0; i < pk_len(lists[k]); i++) {
        pk_obj *r = lists[k]->u.arr.v[i];
        if (r->type == PK_REF && r->u.ref.num > 0 && r->u.ref.num < d->n_oc_off) d->oc_off[r->u.ref.num] = k == 0;
    }
}

pk_document *pk_open_document(pk_context *c, const uint8_t *data, size_t len, const char *password, pk_err *err) {
    pk_err dummy, e = PK_OK;
    if (!err) err = &dummy;
    pk_document *d = pk_calloc(c, 1, sizeof *d);
    if (!d) { *err = pk_take_error(c); return NULL; }
    d->ctx = c;
    d->a.ctx = c;
    /* Some put a header of their own before the "%PDF-" offsets count from. */
    const uint8_t *h = find(data, data + (len > 1024 ? 1024 : len), "%PDF-");
    d->data = h ? h : data;
    d->len = len - (size_t)(d->data - data);
    if (read_xref(d) != 0 && !c->err && pk_repair(d) != 0 && !c->err) e = PK_E_SYNTAX;
    if (!e && !c->err) e = pk_crypt_open(d, password);
    if (!e && !c->err && find_pages(d) != 0 && !c->err) {
        /* It named a catalog that is not one: look for another, then give up. */
        if (d->repaired) e = PK_E_SYNTAX;
        else if (pk_repair(d) != 0 || (e = d->encrypt ? PK_OK : pk_crypt_open(d, password)) != PK_OK || find_pages(d) != 0) e = e ? e : PK_E_SYNTAX;
    }
    if (!e && !c->err) layers(d);
    if (c->err) e = pk_take_error(c);
    *err = e;
    if (e) { pk_drop_document(d); return NULL; }
    return d;
}

void pk_drop_document(pk_document *d) {
    if (!d) return;
    pk_context *c = d->ctx;
    pk_forget_letters(c);
    for (pk_cached *x = d->cache; x; x = x->next) {
        pk_font *f = x->kind == 'F' ? x->val : NULL;
        if (f && f->face) f->face->drop(f->face);
        if (f && f->symbols) f->symbols->drop(f->symbols);
        if (f && f->third) f->third->drop(f->third);
    }
    pk_free(c, d->xref);
    pk_free(c, d->pages);
    pk_free(c, d->oc_off);
    pk_arena_drop(&d->a);
    pk_free(c, d);
}

int pk_count_pages(pk_document *d) { return d->n_pages; }

/* An entry a page may take from the nodes above it. */
static pk_obj *inherited(pk_document *d, pk_obj *page, const char *key) {
    for (int i = 0; i < 64 && pk_isdict(page); i++, page = pk_get(d, page, "Parent")) { pk_obj *v = pk_get(d, page, key); if (v->type != PK_NULL) return v; }
    return &g_nothing;
}

pk_page *pk_load_page(pk_document *d, int n, pk_err *err) {
    pk_err dummy;
    if (!err) err = &dummy;
    *err = PK_E_RANGE;
    if (n < 0 || n >= d->n_pages) return NULL;
    pk_page *p = pk_calloc(d->ctx, 1, sizeof *p);
    if (!p) { *err = pk_take_error(d->ctx); return NULL; }
    p->doc = d;
    p->obj = d->pages[n];
    pk_rect media, crop;
    if (!pk_rect_of(d, inherited(d, p->obj, "MediaBox"), &media) || pk_rect_empty(media)) media = (pk_rect){ 0, 0, 612, 792 };
    if (!pk_rect_of(d, inherited(d, p->obj, "CropBox"), &crop) || pk_rect_empty(crop = pk_intersect(crop, media))) crop = media;
    p->box = crop;
    int r = pk_toint(inherited(d, p->obj, "Rotate"), 0) % 360;
    p->rotate = (r < 0 ? r + 360 : r) / 90 * 90;
    p->unit = pk_num(pk_get(d, p->obj, "UserUnit"));
    if (!(p->unit > 0.01 && p->unit < 1000)) p->unit = 1;
    if (d->ctx->err) { *err = pk_take_error(d->ctx); pk_free(d->ctx, p); return NULL; }
    *err = PK_OK;
    return p;
}
void pk_drop_page(pk_page *p) { if (p) pk_free(p->doc->ctx, p); }
pk_rect pk_bound_page(const pk_page *p) {
    double w = (p->box.x1 - p->box.x0) * p->unit, h = (p->box.y1 - p->box.y0) * p->unit;
    return p->rotate % 180 ? (pk_rect){ 0, 0, h, w } : (pk_rect){ 0, 0, w, h };
}
unsigned pk_page_skipped(const pk_page *p) { return p->skipped; }

int pk_oc_hidden(pk_document *d, pk_obj *oc, int depth) {
    if (!d->oc_off || depth > 8) return 0;
    if (oc->type == PK_REF && oc->u.ref.num > 0 && oc->u.ref.num < d->n_oc_off && d->oc_off[oc->u.ref.num]) return 1;
    pk_obj *o = pk_resolve(d, oc);
    if (!pk_name_is(pk_get(d, o, "Type"), "OCMD")) return 0;
    pk_obj *g = raw_get(o, "OCGs"), *p = pk_get(d, o, "P");
    if (g->type == PK_REF && pk_resolve(d, g)->type != PK_ARRAY) return pk_oc_hidden(d, g, depth + 1);
    g = pk_resolve(d, g);
    int n = pk_len(g), off = 0;
    if (!n) return 0;
    for (int i = 0; i < n; i++) off += pk_oc_hidden(d, g->u.arr.v[i], depth + 1);
    if (pk_name_is(p, "AllOn")) return off > 0;
    if (pk_name_is(p, "AnyOff")) return off == 0;
    if (pk_name_is(p, "AllOff")) return off < n;
    return off == n;                                          /* AnyOn */
}
