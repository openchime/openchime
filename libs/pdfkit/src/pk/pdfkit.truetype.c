/*
 * TrueType outlines (ISO/IEC 14496-22), as a PDF embeds them: often with half their
 * tables gone. Unhinted: what a page is drawn at is not what hints were written for.
 */
#include "pk/pdfkit.priv.h"

typedef struct { const uint8_t *p; size_t n; } tab;
typedef struct { const uint8_t *d; size_t n; tab glyf, loca, hmtx, cmap, post; int em, loclong, n_hm; pk_matrix scale; int sub30, sub31, sub10, sub_uni; } tt;

static int u16(const tab *t, size_t o) { return o + 2 <= t->n ? t->p[o] << 8 | t->p[o + 1] : 0; }
static int s16(const tab *t, size_t o) { return (int16_t)u16(t, o); }
static uint32_t u32(const tab *t, size_t o) { return o + 4 <= t->n ? (uint32_t)t->p[o] << 24 | (uint32_t)t->p[o + 1] << 16 | (uint32_t)t->p[o + 2] << 8 | t->p[o + 3] : 0; }

static tab find(const uint8_t *d, size_t n, size_t at, const char *tag) {
    tab all = { d, n }, none = { NULL, 0 };
    int k = u16(&all, at + 4);
    for (int i = 0; i < k; i++) {
        size_t r = at + 12 + 16 * (size_t)i;
        if (r + 16 > n) break;
        if (memcmp(d + r, tag, 4) != 0) continue;
        uint32_t off = u32(&all, r + 8), len = u32(&all, r + 12);
        if (off >= n) return none;
        return (tab){ d + off, len > n - off ? n - off : len };
    }
    return none;
}

static tab glyph(const tt *t, int g) {
    tab none = { NULL, 0 };
    size_t a, b, sz = t->loclong ? 4 : 2;
    if (g < 0 || ((size_t)g + 1) * sz > t->loca.n) return none;
    if (t->loclong) { a = u32(&t->loca, 4 * (size_t)g); b = ((size_t)g + 2) * 4 <= t->loca.n ? u32(&t->loca, 4 * (size_t)g + 4) : t->glyf.n; }
    else { a = 2 * (size_t)u16(&t->loca, 2 * (size_t)g); b = ((size_t)g + 2) * 2 <= t->loca.n ? 2 * (size_t)u16(&t->loca, 2 * (size_t)g + 2) : t->glyf.n; }
    if (b > t->glyf.n) b = t->glyf.n;
    return a < b ? (tab){ t->glyf.p + a, b - a } : none;
}

typedef struct { double x, y; int on; } pt;

static void quadto(pk_path *o, pt c, pt e) {
    double x = o->cx, y = o->cy;
    pk_curveto(o, x + (c.x - x) * 2 / 3, y + (c.y - y) * 2 / 3, e.x + (c.x - e.x) * 2 / 3, e.y + (c.y - e.y) * 2 / 3, e.x, e.y);
}

static int draw(pk_face *f, int g, pk_matrix m, pk_path *o, int depth, int *budget) {
    tt *t = f->u;
    tab b = glyph(t, g);
    if (depth > 6 || --*budget < 0) return -1;
    if (b.n < 10) return 0;
    int nc = s16(&b, 0);
    size_t at = 10;
    if (nc < 0) {                                             /* made of others */
        for (int fl = 0x20; fl & 0x20; ) {
            if (at + 4 > b.n) return -1;
            fl = u16(&b, at);
            int sub = u16(&b, at + 2);
            double dx = 0, dy = 0;
            at += 4;
            if (fl & 1) { if (fl & 2) { dx = s16(&b, at); dy = s16(&b, at + 2); } at += 4; }
            else { if (fl & 2 && at + 2 <= b.n) { dx = (int8_t)b.p[at]; dy = (int8_t)b.p[at + 1]; } at += 2; }
            pk_matrix n = { 1, 0, 0, 1, dx, dy };
            if (fl & 8) { n.a = n.d = s16(&b, at) / 16384.0; at += 2; }
            else if (fl & 0x40) { n.a = s16(&b, at) / 16384.0; n.d = s16(&b, at + 2) / 16384.0; at += 4; }
            else if (fl & 0x80) { n.a = s16(&b, at) / 16384.0; n.b = s16(&b, at + 2) / 16384.0; n.c = s16(&b, at + 4) / 16384.0; n.d = s16(&b, at + 6) / 16384.0; at += 8; }
            if (draw(f, sub, pk_concat(n, m), o, depth + 1, budget) != 0) return -1;
        }
        return 0;
    }
    if (!nc) return 0;
    int np = u16(&b, at + 2 * (size_t)(nc - 1)) + 1;
    size_t ends = at;
    at += 2 * (size_t)nc;
    at += 2 + (size_t)u16(&b, at);
    if (at >= b.n || np > 20000) return -1;
    pt *v = pk_malloc(f->ctx, (size_t)np * sizeof *v);
    uint8_t *fl = pk_malloc(f->ctx, (size_t)np);
    if (!v || !fl) { pk_free(f->ctx, v); pk_free(f->ctx, fl); return -1; }
    for (int i = 0; i < np; ) {
        int k = at < b.n ? b.p[at++] : 0, r = k & 8 && at < b.n ? b.p[at++] : 0;
        for (; r >= 0 && i < np; r--) fl[i++] = (uint8_t)k;
    }
    for (int axis = 0; axis < 2; axis++) {
        int c = 0, sh = axis ? 4 : 2, same = axis ? 32 : 16;
        for (int i = 0; i < np; i++) {
            if (fl[i] & sh) { int d = at < b.n ? b.p[at++] : 0; c += fl[i] & same ? d : -d; }
            else if (!(fl[i] & same)) { c += s16(&b, at); at += 2; }
            if (axis) v[i].y = c; else v[i].x = c;
        }
    }
    for (int i = 0; i < np; i++) { double x, y; pk_apply(m, v[i].x, v[i].y, &x, &y); v[i] = (pt){ x, y, fl[i] & 1 }; }
    for (int c = 0, s = 0; c < nc; c++) {
        int e = u16(&b, ends + 2 * (size_t)c), n = e - s + 1;
        if (e >= np || n < 1) { if (e < s) continue; break; }
        #define P(i) v[s + (i) % n]
        /* It may begin off the curve: then at the last point, or half way to that. */
        pt st = P(0);
        int i = 1, end = n;
        if (!st.on) { i = 0; if (P(n - 1).on) { st = P(n - 1); end = n - 1; } else st = (pt){ (st.x + P(n - 1).x) / 2, (st.y + P(n - 1).y) / 2, 1 }; }
        pk_moveto(o, st.x, st.y);
        for (; i < end; i++) {
            pt q = P(i), z = i + 1 < end ? P(i + 1) : st;
            if (q.on) pk_lineto(o, q.x, q.y);
            else if (z.on) { quadto(o, q, z); i++; }
            else quadto(o, q, (pt){ (q.x + z.x) / 2, (q.y + z.y) / 2, 1 });
        }
        pk_closepath(o);
        #undef P
        s = e + 1;
    }
    pk_free(f->ctx, v);
    pk_free(f->ctx, fl);
    return 0;
}
static int outline(pk_face *f, int g, pk_path *o) { int budget = 200; return draw(f, g, ((tt *)f->u)->scale, o, 0, &budget); }

static double advance(pk_face *f, int g) {
    tt *t = f->u;
    if (!t->n_hm || g < 0) return -1;
    return (double)u16(&t->hmtx, 4 * (size_t)(g < t->n_hm ? g : t->n_hm - 1)) / t->em;
}

static int lookup(const tt *t, int off, uint32_t c) {
    if (off < 0) return 0;
    tab s = { t->cmap.p + off, t->cmap.n - (size_t)off };
    int fm = u16(&s, 0);
    if (fm == 0) return c < 256 && 6 + c < s.n ? s.p[6 + c] : 0;
    if (fm == 6) { uint32_t a = (uint32_t)u16(&s, 6); return c >= a && c < a + (uint32_t)u16(&s, 8) ? u16(&s, 10 + 2 * (size_t)(c - a)) : 0; }
    if (fm == 4) {
        int n = u16(&s, 6) / 2, lo = 0, hi = n - 1;
        if (c > 0xFFFF) return 0;
        while (lo < hi) { int mid = (lo + hi) / 2; if ((uint32_t)u16(&s, 14 + 2 * (size_t)mid) < c) lo = mid + 1; else hi = mid; }
        if (lo >= n) return 0;
        size_t e = 14 + 2 * (size_t)lo, b = e + 2 * (size_t)n + 2, d = b + 2 * (size_t)n, r = d + 2 * (size_t)n;
        uint32_t st = (uint32_t)u16(&s, b);
        int ro = u16(&s, r), g;
        if (c < st || c > (uint32_t)u16(&s, e)) return 0;
        if (!ro) return (int)((c + (uint32_t)u16(&s, d)) & 0xFFFF);
        g = u16(&s, r + (size_t)ro + 2 * (size_t)(c - st));
        return g ? (g + u16(&s, d)) & 0xFFFF : 0;
    }
    if (fm == 12) {
        uint32_t n = u32(&s, 12), lo = 0, hi = n;
        if (n > s.n / 12) return 0;
        while (lo < hi) { uint32_t mid = (lo + hi) / 2; size_t q = 16 + 12 * (size_t)mid; if (u32(&s, q + 4) < c) lo = mid + 1; else hi = mid; }
        size_t q = 16 + 12 * (size_t)lo;
        return lo < n && c >= u32(&s, q) ? (int)(u32(&s, q + 8) + c - u32(&s, q)) : 0;
    }
    return 0;
}
static int by_unicode(pk_face *f, uint32_t u) {
    tt *t = f->u;
    int g = lookup(t, t->sub_uni, u);
    return g ? g : lookup(t, t->sub31, u);
}
static int by_code(pk_face *f, int c) {
    tt *t = f->u;
    int g = 0;
    if (t->sub30 >= 0) { g = lookup(t, t->sub30, (uint32_t)c); for (int hi = 0xF000; !g && hi <= 0xF200; hi += 0x100) g = lookup(t, t->sub30, (uint32_t)(hi + c)); }
    return g ? g : lookup(t, t->sub10, (uint32_t)c);
}

/* Apple's own 258 names, which a font's own come after: only their order matters here. */
static const char MAC[] =
    ".notdef .null nonmarkingreturn space exclam quotedbl numbersign dollar percent ampersand quotesingle parenleft parenright asterisk plus comma hyphen period slash zero one two three four five six seven eight nine colon semicolon less equal greater question at "
    "A B C D E F G H I J K L M N O P Q R S T U V W X Y Z bracketleft backslash bracketright asciicircum underscore grave a b c d e f g h i j k l m n o p q r s t u v w x y z braceleft bar braceright asciitilde "
    "Adieresis Aring Ccedilla Eacute Ntilde Odieresis Udieresis aacute agrave acircumflex adieresis atilde aring ccedilla eacute egrave ecircumflex edieresis iacute igrave icircumflex idieresis ntilde oacute ograve ocircumflex odieresis otilde uacute ugrave ucircumflex udieresis "
    "dagger degree cent sterling section bullet paragraph germandbls registered copyright trademark acute dieresis notequal AE Oslash infinity plusminus lessequal greaterequal yen mu partialdiff summation product pi integral ordfeminine ordmasculine Omega ae oslash "
    "questiondown exclamdown logicalnot radical florin approxequal Delta guillemotleft guillemotright ellipsis nonbreakingspace Agrave Atilde Otilde OE oe endash emdash quotedblleft quotedblright quoteleft quoteright divide lozenge ydieresis Ydieresis fraction currency "
    "guilsinglleft guilsinglright fi fl daggerdbl periodcentered quotesinglbase quotedblbase perthousand Acircumflex Ecircumflex Aacute Edieresis Egrave Iacute Icircumflex Idieresis Igrave Oacute Ocircumflex apple Ograve Uacute Ucircumflex Ugrave dotlessi circumflex tilde macron breve "
    "dotaccent ring cedilla hungarumlaut ogonek caron Lslash lslash Scaron scaron Zcaron zcaron brokenbar Eth eth Yacute yacute Thorn thorn minus multiply onesuperior twosuperior threesuperior onehalf onequarter threequarters franc Gbreve gbreve Idotaccent Scedilla scedilla Cacute cacute Ccaron ccaron dcroat ";
static int mac_name(const char *n) {
    size_t l = strlen(n);
    int i = 0;
    for (const char *p = MAC; *p; i++) { size_t k = strcspn(p, " "); if (k == l && memcmp(p, n, l) == 0) return i; p += k + 1; }
    return -1;
}
static int by_name(pk_face *f, const char *name) {
    tt *t = f->u;
    uint32_t v = u32(&t->post, 0);
    int mac = mac_name(name);
    if (v == 0x10000) return mac > 0 ? mac : 0;
    if (v != 0x20000) return 0;
    int n = u16(&t->post, 32);
    size_t l = strlen(name), at = 34 + 2 * (size_t)n;
    int own = -1;
    for (int i = 0; at < t->post.n; i++) { size_t k = t->post.p[at]; if (k == l && at + 1 + k <= t->post.n && memcmp(t->post.p + at + 1, name, l) == 0) { own = 258 + i; break; } at += 1 + k; }
    for (int g = 0; g < n; g++) { int x = u16(&t->post, 34 + 2 * (size_t)g); if ((own >= 0 && x == own) || (mac >= 0 && x == mac)) return g; }
    return 0;
}
static int same_cid(pk_face *f, int cid) { (void)f; return cid; }
static void drop(pk_face *f) { pk_context *c = f->ctx; pk_free(c, f->u); pk_free(c, f); }

/* The tables about codes and widths, which a font of CFF outlines has as well. */
static int common(tt *t, const uint8_t *d, size_t n, size_t at) {
    tab head = find(d, n, at, "head"), hhea = find(d, n, at, "hhea");
    t->d = d; t->n = n;
    t->em = head.n >= 54 ? u16(&head, 18) : 1000;
    if (t->em < 16 || t->em > 16384) t->em = 1000;
    t->loclong = u16(&head, 50);
    t->n_hm = u16(&hhea, 34);
    t->hmtx = find(d, n, at, "hmtx");
    if ((size_t)t->n_hm * 4 > t->hmtx.n) t->n_hm = (int)(t->hmtx.n / 4);
    t->cmap = find(d, n, at, "cmap");
    t->post = find(d, n, at, "post");
    t->sub30 = t->sub31 = t->sub10 = t->sub_uni = -1;
    for (int i = 0; i < u16(&t->cmap, 2) && i < 64; i++) {
        size_t r = 4 + 8 * (size_t)i;
        int p = u16(&t->cmap, r), e = u16(&t->cmap, r + 2);
        uint32_t off = u32(&t->cmap, r + 4);
        if (off >= t->cmap.n || off > INT_MAX) continue;
        if (p == 3 && e == 0) t->sub30 = (int)off;
        else if (p == 3 && e == 1) t->sub31 = (int)off;
        else if (p == 3 && e == 10) t->sub_uni = (int)off;
        else if (p == 1 && e == 0) t->sub10 = (int)off;
        else if (p == 0 && e != 5 && t->sub_uni < 0) t->sub_uni = (int)off;
    }
    t->scale = pk_scale(1.0 / t->em, 1.0 / t->em);
    return 0;
}
static size_t member(const uint8_t *d, size_t n, int index) {
    tab all = { d, n };
    if (n > 16 && memcmp(d, "ttcf", 4) == 0) { uint32_t k = u32(&all, 8), off = u32(&all, 12 + 4 * ((uint32_t)index < k ? (size_t)index : 0)); return off < n ? off : 0; }
    return 0;
}

pk_face *pk_truetype_open(pk_context *c, const uint8_t *d, size_t n, int index) {
    if (n < 12) return NULL;
    size_t at = member(d, n, index);
    tt *t = pk_calloc(c, 1, sizeof *t);
    pk_face *f = pk_calloc(c, 1, sizeof *f);
    if (!t || !f) { pk_free(c, t); pk_free(c, f); return NULL; }
    common(t, d, n, at);
    t->glyf = find(d, n, at, "glyf");
    t->loca = find(d, n, at, "loca");
    tab maxp = find(d, n, at, "maxp");
    *f = (pk_face){ c, 0, outline, advance, by_name, by_unicode, by_code, same_cid, t->sub30 >= 0, drop, t };
    f->n_glyphs = u16(&maxp, 4);
    if (!t->glyf.n || !t->loca.n) { drop(f); return NULL; }
    if (!f->n_glyphs || (size_t)f->n_glyphs * (t->loclong ? 4 : 2) > t->loca.n) f->n_glyphs = (int)(t->loca.n / (t->loclong ? 4 : 2));
    return f;
}

/* An OpenType font whose outlines are CFF's: this file's codes and widths, its glyphs. */
typedef struct { tt t; pk_face *cff; } otto;
static int o_outline(pk_face *f, int g, pk_path *o) { pk_face *c = ((otto *)f->u)->cff; return c->outline(c, g, o); }
static int o_name(pk_face *f, const char *n) { pk_face *c = ((otto *)f->u)->cff; return c->by_name(c, n); }
static int o_cid(pk_face *f, int cid) { pk_face *c = ((otto *)f->u)->cff; return c->by_cid(c, cid); }
static int o_code(pk_face *f, int code) { pk_face *c = ((otto *)f->u)->cff; int g = by_code(f, code); return g ? g : c->by_code(c, code); }
static void o_drop(pk_face *f) { pk_face *c = ((otto *)f->u)->cff; c->drop(c); drop(f); }
pk_face *pk_opentype_cff(pk_context *c, const uint8_t *d, size_t n) {
    if (n < 12) return NULL;
    size_t at = member(d, n, 0);
    tab cff = find(d, n, at, "CFF ");
    pk_face *in = cff.n ? pk_cff_open(c, cff.p, cff.n) : NULL;
    if (!in) return NULL;
    otto *o = pk_calloc(c, 1, sizeof *o);
    pk_face *f = pk_calloc(c, 1, sizeof *f);
    if (!o || !f) { pk_free(c, o); pk_free(c, f); in->drop(in); return NULL; }
    common(&o->t, d, n, at);
    o->cff = in;
    *f = (pk_face){ c, in->n_glyphs, o_outline, advance, o_name, by_unicode, o_code, o_cid, o->t.sub30 >= 0, o_drop, o };
    return f;
}
