/*
 * CMaps (ISO 32000-2 §9.7.5, Adobe Technical Note 5014): what a composite font's bytes
 * mean, read from the file or from Adobe's own, which come packed as one data file.
 */
#include "pk/pdfkit.priv.h"

typedef struct { uint8_t n; uint32_t lo, hi; } space;
typedef struct { uint8_t n; uint32_t lo, hi, cid; } range;
struct pk_cmap { int vertical, identity; space *sp; int n_sp; range *r; int n_r; const pk_cmap *use; };

int pk_cmap_vertical(const pk_cmap *m) { return m->vertical; }

static int in_space(const space *s, uint32_t c, int n) {
    if (s->n != n) return 0;
    for (int k = 0; k < n; k++) { uint32_t b = c >> (8 * k) & 255; if (b < (s->lo >> (8 * k) & 255) || b > (s->hi >> (8 * k) & 255)) return 0; }
    return 1;
}
static int lookup(const pk_cmap *m, uint32_t c, int n, uint32_t *cid) {
    for (int hops = 0; m && hops < 8; m = m->use, hops++) {
        if (m->identity) { *cid = c; return 1; }
        int lo = 0, hi = m->n_r;
        while (lo < hi) { int mid = (lo + hi) / 2; const range *r = &m->r[mid]; if (r->n < n || (r->n == n && r->hi < c)) lo = mid + 1; else hi = mid; }
        if (lo < m->n_r && m->r[lo].n == n && m->r[lo].lo <= c) { *cid = m->r[lo].cid + (c - m->r[lo].lo); return 1; }
    }
    return 0;
}
int pk_cmap_next(const pk_cmap *m, const uint8_t **p, const uint8_t *end, uint32_t *code, int *cid) {
    uint32_t c = 0, v = 0;
    int left = end - *p > 4 ? 4 : (int)(end - *p), least = 0;
    for (int n = 1; n <= left; n++) {
        c = c << 8 | (*p)[n - 1];
        const pk_cmap *q = m;
        for (int hops = 0; q && hops < 8; q = q->use, hops++) {
            if (q->identity) { if (n == 2) { *p += 2; *code = c; *cid = (int)c; return 2; } continue; }
            for (int i = 0; i < q->n_sp; i++) {
                if (!least || q->sp[i].n < least) least = q->sp[i].n;
                if (!in_space(&q->sp[i], c, n)) continue;
                *p += n;
                *code = c;
                *cid = lookup(m, c, n, &v) && v <= 0xFFFF ? (int)v : 0;
                return n;
            }
        }
    }
    /* In no space: as long as the shortest of them, and no glyph. */
    if (!least) least = m->identity || m->use ? 2 : 1;
    if (least > left) least = left;
    *p += least;
    *code = 0;
    *cid = 0;
    return least;
}

/* --- reading one ---------------------------------------------------------------------------------------- */

static uint32_t value(const pk_obj *o, int *n) {
    uint32_t v = 0;
    if (o->type == PK_INT) { *n = 4; return (uint32_t)o->u.i; }
    *n = o->type == PK_STRING ? (int)(o->u.str.n > 4 ? 4 : o->u.str.n) : 0;
    for (int i = 0; i < *n; i++) v = v << 8 | (uint8_t)o->u.str.s[i];
    return v;
}
/* What a destination of a ToUnicode map says: its first character. */
static uint32_t utf16(const pk_obj *o) {
    if (o->type != PK_STRING) return 0;
    const uint8_t *s = (const uint8_t *)o->u.str.s;
    if (o->u.str.n == 1) return s[0];
    if (o->u.str.n < 2) return 0;
    uint32_t a = (uint32_t)s[0] << 8 | s[1];
    if (a >= 0xD800 && a < 0xDC00 && o->u.str.n >= 4) { uint32_t b = (uint32_t)s[2] << 8 | s[3]; return 0x10000 + ((a - 0xD800) << 10) + (b - 0xDC00); }
    return a;
}

typedef struct { pk_context *c; range *r; int n, cap; space *s; int ns, caps; } work;
static void add(work *w, int n, uint32_t lo, uint32_t hi, uint32_t cid) {
    if (w->n && w->r[w->n - 1].n == n && w->r[w->n - 1].hi + 1 == lo && w->r[w->n - 1].cid + (lo - w->r[w->n - 1].lo) == cid) { w->r[w->n - 1].hi = hi; return; }
    if (w->n == w->cap) { int cap = w->cap ? w->cap * 2 : 256; range *g = cap > 1 << 22 ? NULL : pk_realloc(w->c, w->r, (size_t)cap * sizeof *g); if (!g) { pk_fail(w->c, PK_E_MEMORY); return; } w->r = g; w->cap = cap; }
    w->r[w->n++] = (range){ (uint8_t)n, lo, hi, cid };
}

static int less(const range *a, const range *b) { return a->n != b->n ? a->n < b->n : a->lo < b->lo; }
/* By code, what came later last among equals; a merge, so it keeps that. */
static void sort(work *w) {
    range *t = pk_malloc(w->c, (size_t)(w->n + 1) * sizeof *t), *a = w->r, *b = t;
    if (!t) return;
    for (int k = 1; k < w->n; k *= 2) {
        for (int i = 0; i < w->n; i += 2 * k) { int x = i, xe = i + k < w->n ? i + k : w->n, y = xe, ye = i + 2 * k < w->n ? i + 2 * k : w->n, o = i; while (x < xe || y < ye) b[o++] = y >= ye || (x < xe && !less(&a[y], &a[x])) ? a[x++] : a[y++]; }
        range *s = a; a = b; b = s;
    }
    if (a != w->r) memcpy(w->r, a, (size_t)w->n * sizeof *t);
    pk_free(w->c, t);
    /* Where two cover a code, the later one's part of the earlier is cut away. */
    int o = 0;
    for (int i = 0; i < w->n; i++) {
        range r = w->r[i];
        while (o && w->r[o - 1].n == r.n && w->r[o - 1].hi >= r.lo) { if (w->r[o - 1].lo >= r.lo) { o--; continue; } w->r[o - 1].hi = r.lo - 1; }
        w->r[o++] = r;
    }
    w->n = o;
}

pk_cmap *pk_read_cmap(pk_context *c, pk_arena *a, pk_document *d, const uint8_t *p, size_t n, const char *use[1]) {
    pk_cmap *m = pk_aalloc(a, sizeof *m);
    work w = { .c = c };
    pk_arena t = { c, NULL };
    pk_lex l = { p, p + n, d, &t, 0, 0, 0, 1 };
    pk_obj *last = NULL, *o;
    if (use) use[0] = NULL;
    if (!m) return NULL;
    #define IS(x, k) ((x) && (x)->type == PK_KEYWORD && strcmp((x)->u.str.s, k) == 0)
    while ((o = pk_parse(&l))) {
        if (o->type == PK_NAME && strcmp(o->u.str.s, "WMode") == 0) { pk_obj *v = pk_parse(&l); if (v && v->type == PK_INT) m->vertical = v->u.i == 1; }
        else if (IS(o, "usecmap") && use && last && last->type == PK_NAME) { char *s = pk_aalloc(a, last->u.str.n + 1); if (s) { memcpy(s, last->u.str.s, last->u.str.n); use[0] = s; } }
        else if (IS(o, "begincodespacerange")) {
            while ((o = pk_parse(&l)) && o->type == PK_STRING) {
                pk_obj *h = pk_parse(&l);
                int k, k2;
                if (!h || h->type != PK_STRING) break;
                uint32_t lo = value(o, &k), hi = value(h, &k2);
                if (w.ns == w.caps) { int cap = w.caps ? w.caps * 2 : 16; space *g = cap > 4096 ? NULL : pk_realloc(c, w.s, (size_t)cap * sizeof *g); if (!g) break; w.s = g; w.caps = cap; }
                w.s[w.ns++] = (space){ (uint8_t)k, lo, hi };
            }
        } else if (IS(o, "begincidrange") || IS(o, "beginbfrange")) {
            int bf = IS(o, "beginbfrange");
            while ((o = pk_parse(&l)) && o->type == PK_STRING) {
                pk_obj *h = pk_parse(&l), *v = h ? pk_parse(&l) : NULL;
                int k, k2;
                if (!v || h->type != PK_STRING) break;
                uint32_t lo = value(o, &k), hi = value(h, &k2);
                if (hi < lo || k != k2) continue;
                if (bf && v->type == PK_ARRAY) for (int i = 0; i < v->u.arr.n && lo + (uint32_t)i <= hi; i++) add(&w, k, lo + (uint32_t)i, lo + (uint32_t)i, utf16(v->u.arr.v[i]));
                else add(&w, k, lo, hi, bf ? utf16(v) : (uint32_t)pk_toint(v, 0));
            }
        } else if (IS(o, "begincidchar") || IS(o, "beginbfchar")) {
            int bf = IS(o, "beginbfchar");
            while ((o = pk_parse(&l)) && o->type == PK_STRING) { pk_obj *v = pk_parse(&l); int k; if (!v) break; uint32_t lo = value(o, &k); add(&w, k, lo, lo, bf ? utf16(v) : (uint32_t)pk_toint(v, 0)); }
        }
        last = o;
        if (!pk_ok(c)) break;
    }
    #undef IS
    sort(&w);
    m->r = pk_aalloc(a, (size_t)w.n * sizeof *m->r);
    m->sp = pk_aalloc(a, (size_t)w.ns * sizeof *m->sp);
    if (m->r && m->sp) { if (w.n) memcpy(m->r, w.r, (size_t)w.n * sizeof *m->r); if (w.ns) memcpy(m->sp, w.s, (size_t)w.ns * sizeof *m->sp); m->n_r = w.n; m->n_sp = w.ns; }
    pk_free(c, w.r);
    pk_free(c, w.s);
    pk_arena_drop(&t);
    return m;
}

/* --- the packed ones ----------------------------------------------------------------------------------------- */

/* "PKCM1", how many; then for each its name in 32 bytes and where its deflated bytes are;
 * in those, the mode, the name of the one it builds on, its spaces, and its ranges, each
 * said by how it differs from the one before. */
static void varint(pk_context *c, pk_buf *o, uint32_t v) { while (v > 127) { pk_buf_byte(c, o, (int)(v & 127) | 128); v >>= 7; } pk_buf_byte(c, o, (int)v); }
static uint32_t unvar(const uint8_t **p, const uint8_t *e) { uint32_t v = 0; for (int s = 0; *p < e && s < 35; s += 7) { uint8_t b = *(*p)++; v |= (uint32_t)(b & 127) << s; if (!(b & 128)) break; } return v; }

size_t pk_pack_cmap(pk_context *c, const pk_cmap *m, const char *use, pk_buf *o) {
    char nm[32] = "";
    size_t was = o->n;
    if (use) strncpy(nm, use, 31);
    pk_buf_byte(c, o, m->vertical);
    pk_buf_add(c, o, nm, 32);
    varint(c, o, (uint32_t)m->n_sp);
    for (int i = 0; i < m->n_sp; i++) { pk_buf_byte(c, o, m->sp[i].n); varint(c, o, m->sp[i].lo); varint(c, o, m->sp[i].hi); }
    varint(c, o, (uint32_t)m->n_r);
    uint32_t at = 0, cid = 0;
    int n = 0;
    for (int i = 0; i < m->n_r; i++) {
        const range *r = &m->r[i];
        if (r->n != n) at = 0;
        uint32_t d = r->cid - cid;
        varint(c, o, (r->hi - r->lo) << 1 | (r->n != n));
        if (r->n != n) pk_buf_byte(c, o, n = r->n);
        varint(c, o, r->lo - at);
        varint(c, o, d << 1 ^ (uint32_t)-(int32_t)(d >> 31));
        at = r->hi + 1;
        cid = r->cid + (r->hi - r->lo) + 1;
    }
    return o->n - was;
}

static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
pk_cmap *pk_named_cmap(pk_document *d, const char *name) {
    pk_context *c = d->ctx;
    int v = strcmp(name, "Identity-V") == 0;
    if (v || strcmp(name, "Identity-H") == 0) { pk_cmap *m = pk_aalloc(&d->a, sizeof *m); if (m) { m->identity = 1; m->vertical = v; } return m; }
    size_t n = 0;
    const uint8_t *b = c->data ? c->data(c->data_ctx, "cmaps", &n) : NULL;
    if (!b || n < 9 || memcmp(b, "PKCM1", 5) != 0) return NULL;
    uint32_t k = le32(b + 5);
    for (uint32_t i = 0; i < k && 9 + ((size_t)i + 1) * 40 <= n; i++) {
        const uint8_t *e = b + 9 + (size_t)i * 40;
        if (strncmp((const char *)e, name, 32) != 0) continue;
        void *had = pk_cache_get(d, e, 'm');
        if (had) return had;
        uint32_t off = le32(e + 32), len = le32(e + 36);
        pk_buf o = { 0 };
        pk_cmap *m = NULL;
        if (off <= n && len <= n - off && pk_flate(c, b + off, len, 0, &o) == 0 && o.n > 34 && (m = pk_aalloc(&d->a, sizeof *m))) {
            const uint8_t *p = o.p, *end = o.p + o.n;
            char use[33] = "";
            m->vertical = *p++;
            memcpy(use, p, 32);
            p += 32;
            pk_cache_put(d, e, 'm', m);
            uint32_t ns = unvar(&p, end);
            if (ns < 4096 && (m->sp = pk_aalloc(&d->a, ns * sizeof *m->sp))) for (; (uint32_t)m->n_sp < ns && p < end; m->n_sp++) { space *s = &m->sp[m->n_sp]; s->n = *p++; s->lo = unvar(&p, end); s->hi = unvar(&p, end); }
            uint32_t nr = unvar(&p, end), at = 0, cid = 0;
            uint8_t bytes = 0;
            if (nr < 1 << 20 && (m->r = pk_aalloc(&d->a, nr * sizeof *m->r))) for (; (uint32_t)m->n_r < nr && p < end; m->n_r++) {
                range *r = &m->r[m->n_r];
                uint32_t w = unvar(&p, end), z;
                if (w & 1) { bytes = p < end ? *p++ : 0; at = 0; }
                r->n = bytes;
                r->lo = at + unvar(&p, end);
                r->hi = r->lo + (w >> 1);
                z = unvar(&p, end);
                r->cid = cid + (z >> 1 ^ (uint32_t)-(int32_t)(z & 1));
                at = r->hi + 1;
                cid = r->cid + (r->hi - r->lo) + 1;
            }
            if (use[0] && strcmp(use, name) != 0) m->use = pk_named_cmap(d, use);
        }
        pk_buf_drop(c, &o);
        return m;
    }
    return NULL;
}

pk_cmap *pk_load_cmap(pk_document *d, pk_obj *o) {
    o = pk_resolve(d, o);
    if (o->type == PK_NAME) return pk_named_cmap(d, o->u.str.s);
    if (o->type != PK_STREAM) return NULL;
    pk_cmap *m = pk_cache_get(d, o, 'M');
    if (m) return m;
    size_t n = 0;
    uint8_t *b = pk_load_stream(d, o, 0, &n, NULL);
    const char *use[1] = { NULL };
    if (!b) return NULL;
    m = pk_read_cmap(d->ctx, &d->a, NULL, b, n, use);
    pk_free(d->ctx, b);
    if (!m) return NULL;
    pk_cache_put(d, o, 'M', m);
    pk_obj *u = pk_get(d, o, "UseCMap"), *w = pk_get(d, o, "WMode");
    if (w->type == PK_INT) m->vertical = w->u.i == 1;
    if (u->type != PK_NULL && u != o) m->use = pk_load_cmap(d, u);
    else if (use[0]) m->use = pk_named_cmap(d, use[0]);
    return m;
}

/* `from_codes`: a ToUnicode map, by code. Else one of the "Uni...-UTF16" maps turned
 * round: by CID, the first character that comes to it. */
uint32_t *pk_cmap_unicode(pk_document *d, const pk_cmap *m, int from_codes, int *n) {
    uint32_t *t = pk_aalloc(&d->a, 65536 * sizeof *t);
    *n = t ? 65536 : 0;
    for (; t && m; m = m->use) for (int i = 0; i < m->n_r; i++) {
        const range *r = &m->r[i];
        for (uint32_t k = 0; k <= r->hi - r->lo && k < 65536; k++) {
            uint32_t code = r->lo + k, u = code, at = r->cid + k;
            if (from_codes) { u = r->cid + k; at = code; }
            else if (r->n == 4) u = 0x10000 + (((code >> 16) - 0xD800) << 10) + ((code & 0xFFFF) - 0xDC00);
            if (at < 65536 && !t[at]) t[at] = u;
        }
    }
    return t;
}
