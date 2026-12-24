/*
 * A PDF's fonts (ISO 32000-2 §9.5 to §9.8): the file inside it, or a face that stands
 * for one that is not there; which glyph each code is; and how far each moves on.
 */
#include "pk/pdfkit.priv.h"
#include "pk/pdfkit.names.h"

#define SECOND PK_SECOND

static pk_face *open_face(pk_context *c, const uint8_t *d, size_t n) {
    if (n < 5) return NULL;
    if (memcmp(d, "OTTO", 4) == 0) return pk_opentype_cff(c, d, n);
    if (memcmp(d, "\0\1\0\0", 4) == 0 || memcmp(d, "true", 4) == 0 || memcmp(d, "ttcf", 4) == 0) { pk_face *f = pk_truetype_open(c, d, n, 0); return f ? f : pk_opentype_cff(c, d, n); }
    if (d[0] == 0x80 || memcmp(d, "%!", 2) == 0) return pk_type1_open(c, d, n);
    pk_face *f = pk_cff_open(c, d, n);
    return f ? f : pk_type1_open(c, d, n);
}

static pk_face *data_face(pk_context *c, const char *name) {
    size_t n = 0;
    const uint8_t *d = c->data ? c->data(c->data_ctx, name, &n) : NULL;
    return d ? open_face(c, d, n) : NULL;
}

static int has(const char *s, const char *w) {                         /* whatever its case */
    size_t n = strlen(w);
    for (; *s; s++) { size_t i = 0; while (i < n && s[i] && (s[i] | 32) == (w[i] | 32)) i++; if (i == n) return 1; }
    return 0;
}

/* The face that stands for `name`: fixed, with serifs or without, as its name says or
 * else its descriptor's flags. */
static const char *standin(const char *name, int flags, double italic, double weight) {
    static const char *const F[3][4] = {
        { "LiberationSans-Regular", "LiberationSans-Bold", "LiberationSans-Italic", "LiberationSans-BoldItalic" },
        { "LiberationSerif-Regular", "LiberationSerif-Bold", "LiberationSerif-Italic", "LiberationSerif-BoldItalic" },
        { "LiberationMono-Regular", "LiberationMono-Bold", "LiberationMono-Italic", "LiberationMono-BoldItalic" } };
    int k = has(name, "courier") || has(name, "mono") || has(name, "consol") ? 2 : has(name, "helvetica") || has(name, "arial") || has(name, "sans") ? 0 :
            has(name, "times") || has(name, "serif") || has(name, "roman") || has(name, "georgia") || has(name, "garamond") ? 1 : flags & 1 ? 2 : flags & 2 ? 1 : 0;
    int b = has(name, "bold") || has(name, "black") || has(name, "heavy") || (flags & 1 << 18) || weight >= 600, i = has(name, "italic") || has(name, "oblique") || (flags & 1 << 6) || italic != 0;
    return F[k][b + 2 * i];
}

static int named(pk_face *f, const char *n) {
    int g = f->by_name(f, n);
    uint32_t u;
    return g || !(u = pk_name_unicode(n)) ? g : f->by_unicode(f, u);
}
/* What stands for a character of Symbol's that no font at hand has by its own name. The
 * pieces tall brackets are built of have nothing, and are left out. */
static int near(pk_face *f, const char *n) {
    static const struct { const char *name; uint32_t u; } N[] = {
        { "registerserif", 0xAE }, { "registersans", 0xAE }, { "copyrightserif", 0xA9 }, { "copyrightsans", 0xA9 }, { "trademarkserif", 0x2122 }, { "trademarksans", 0x2122 },
        { "asteriskmath", '*' }, { "similar", '~' }, { "radicalex", 0x203E }, { "arrowhorizex", 0x2014 }, { "arrowvertex", '|' }, { "arrowdblup", 0x21E7 }, { "arrowdbldown", 0x21E9 },
        { "a6", 0x2020 }, { "a7", 0x2020 }, { "a8", 0x2719 }, { "a9", 0x271A }, { "a10", 0x2736 },
    };
    for (size_t i = 0; i < sizeof N / sizeof N[0]; i++) if (strcmp(N[i].name, n) == 0) return f->by_unicode(f, N[i].u);
    return 0;
}

/* --- simple fonts --------------------------------------------------------------------------------------- */

static void simple(pk_document *d, pk_obj *o, pk_font *f, const char *base, int flags, int truetype, int embedded) {
    pk_obj *e = pk_get(d, o, "Encoding"), *b = e->type == PK_NAME ? e : pk_get(d, e, "BaseEncoding"), *df = pk_get(d, e, "Differences");
    const char *const *t = pk_name_is(b, "WinAnsiEncoding") ? pk_winansi_names : pk_name_is(b, "MacRomanEncoding") ? pk_macroman_names : pk_name_is(b, "StandardEncoding") ? pk_standard_names : NULL;
    const struct pk_afm *afm = NULL;
    int symbolic = (flags & 4) != 0, said = t != NULL;
    if (!embedded) { if (has(base, "symbol")) afm = pk_afm_symbol; else if (has(base, "dingbat")) afm = pk_afm_dingbat; }
    if (!t && !afm && (!embedded || (truetype && !symbolic))) t = pk_standard_names;
    for (int i = 0; i < 256; i++) f->names[i] = t ? t[i] : NULL;
    for (const struct pk_afm *a = afm; a && a->code != -2; a++) if (a->code >= 0 && a->code < 256) f->names[a->code] = a->name;
    for (int i = 0, code = 0; i < pk_len(df); i++) {
        pk_obj *v = pk_at(d, df, i);
        if (pk_isnum(v)) code = pk_toint(v, 0);
        else if (v->type == PK_NAME) { if (code >= 0 && code < 256) f->names[code] = v->u.str.s; code++; }
    }
    if (afm) { f->symbols = data_face(d->ctx, "NotoSansSymbols2"); f->third = data_face(d->ctx, "NotoSansCJK"); }       /* the third has the mathematics and the numbers in circles */
    for (int i = 0; i < 256 && f->face; i++) {
        const char *n = f->names[i];
        int g = 0;
        if (truetype) {
            /* What the codes mean is the font's when it is of symbols, the encoding's when it is
             * not; and whichever is missing, the other (§9.6.5.4). */
            uint32_t u = n ? pk_name_unicode(n) : 0;
            if ((!symbolic || (said && !f->face->symbolic_cmap)) && u) g = f->face->by_unicode(f->face, u);
            if (!g && (symbolic || !n)) g = f->face->by_code(f->face, i);
            if (!g && n) g = f->face->by_name(f->face, n);
            if (!g && u) g = f->face->by_unicode(f->face, u);
            if (!g) g = f->face->by_code(f->face, i);
        } else {
            if (n) g = named(f->face, n);
            else if (embedded) g = f->face->by_code(f->face, i);
            if (!g && n && embedded && strcmp(n, ".notdef") != 0) g = f->face->by_code(f->face, i);
        }
        if (!g && n && f->symbols) { g = named(f->symbols, n); if (g) g += SECOND; }
        if (!g && n && f->third) { g = named(f->third, n); if (g) g += 2 * SECOND; }
        if (!g && n && afm) g = near(f->face, n);
        if (!g && n && f->symbols && (g = near(f->symbols, n))) g += SECOND;
        f->gid[i] = g;
    }
    /* Widths: the file's; a stand-in's own metrics where it gives none. */
    pk_obj *w = pk_get(d, o, "Widths");
    int first = pk_toint(pk_get(d, o, "FirstChar"), 0);
    double missing = pk_num(pk_get(d, pk_get(d, o, "FontDescriptor"), "MissingWidth")) / 1000;
    for (int i = 0; i < 256; i++) f->width[i] = w->type == PK_ARRAY ? missing : -1;
    for (int i = 0; i < pk_len(w); i++) if (first + i >= 0 && first + i < 256) f->width[first + i] = pk_num(pk_at(d, w, i)) / 1000;
    for (int i = 0; i < 256; i++) if (f->width[i] < 0) {
        for (const struct pk_afm *a = afm; a && a->code != -2; a++) if (f->names[i] && strcmp(a->name, f->names[i]) == 0) f->width[i] = a->width / 1000.0;
        if (f->width[i] < 0 && !f->gid[i] && !f->names[i]) f->width[i] = 0;                      /* a code that means nothing */
        if (f->width[i] < 0) { int g = f->gid[i]; pk_face *fc = pk_face_of(f, &g); double a = fc ? fc->advance(fc, g) : 0; f->width[i] = a > 0 ? a : 0; }
    }
}

/* --- composite fonts ------------------------------------------------------------------------------------------- */

static void cid_widths(pk_document *d, pk_obj *df, pk_font *f) {
    pk_obj *w = pk_get(d, df, "W"), *w2 = pk_get(d, df, "W2"), *dw = pk_get(d, df, "DW");
    double v[2];
    int n = pk_len(w);
    f->dw = dw->type == PK_NULL ? 1 : pk_num(dw) / 1000;
    f->dwy = 0.88; f->dw1 = -1;
    if (pk_numbers(d, pk_get(d, df, "DW2"), v, 2) == 2) { f->dwy = v[0] / 1000; f->dw1 = v[1] / 1000; }
    size_t total = 0;
    for (int i = 0; i + 1 < n; ) { pk_obj *a = pk_at(d, w, i + 1); if (a->type == PK_ARRAY) { total += (size_t)pk_len(a); i += 2; } else { total++; i += 3; } }
    if (total && total < 1 << 20 && (f->w = pk_aalloc(&d->a, total * sizeof *f->w))) for (int i = 0; i + 1 < n; ) {
        int c = pk_toint(pk_at(d, w, i), 0);
        pk_obj *a = pk_at(d, w, i + 1);
        if (a->type == PK_ARRAY) { for (int k = 0; k < pk_len(a); k++) { f->w[f->n_w].from = f->w[f->n_w].to = c + k; f->w[f->n_w++].w = pk_num(pk_at(d, a, k)) / 1000; } i += 2; }
        else { f->w[f->n_w].from = c; f->w[f->n_w].to = pk_toint(a, 0); f->w[f->n_w++].w = pk_num(pk_at(d, w, i + 2)) / 1000; i += 3; }
    }
    n = pk_len(w2);
    total = 0;
    for (int i = 0; i + 1 < n; ) { pk_obj *a = pk_at(d, w2, i + 1); if (a->type == PK_ARRAY) { total += (size_t)pk_len(a) / 3; i += 2; } else { total++; i += 5; } }
    if (total && total < 1 << 20 && (f->w2 = pk_aalloc(&d->a, total * sizeof *f->w2))) for (int i = 0; i + 1 < n; ) {
        int c = pk_toint(pk_at(d, w2, i), 0);
        pk_obj *a = pk_at(d, w2, i + 1);
        #define SET(F, T, A, B, C) do { f->w2[f->n_w2].from = F; f->w2[f->n_w2].to = T; f->w2[f->n_w2].w1 = pk_num(A) / 1000; f->w2[f->n_w2].vx = pk_num(B) / 1000; f->w2[f->n_w2++].vy = pk_num(C) / 1000; } while (0)
        if (a->type == PK_ARRAY) { for (int k = 0; 3 * k + 2 < pk_len(a); k++) SET(c + k, c + k, pk_at(d, a, 3 * k), pk_at(d, a, 3 * k + 1), pk_at(d, a, 3 * k + 2)); i += 2; }
        else { SET(c, pk_toint(a, 0), pk_at(d, w2, i + 2), pk_at(d, w2, i + 3), pk_at(d, w2, i + 4)); i += 5; }
        #undef SET
    }
}

static void composite(pk_document *d, pk_obj *o, pk_obj *df, pk_font *f, int embedded) {
    f->cid = 1;
    f->cmap = pk_load_cmap(d, pk_get(d, o, "Encoding"));
    if (!f->cmap) f->cmap = pk_named_cmap(d, "Identity-H");
    f->vertical = f->cmap && pk_cmap_vertical(f->cmap);
    cid_widths(d, df, f);
    pk_obj *m = pk_get(d, df, "CIDToGIDMap");
    if (m->type == PK_STREAM) {
        size_t n = 0;
        uint8_t *b = pk_load_stream(d, m, 131072, &n, NULL);
        if (b && (f->cid2gid = pk_aalloc(&d->a, n + 2))) { f->n_cid2gid = (int)(n / 2); for (int i = 0; i < f->n_cid2gid; i++) f->cid2gid[i] = (uint16_t)(b[2 * i] << 8 | b[2 * i + 1]); }
        pk_free(d->ctx, b);
    }
    if (embedded) return;
    /* A stand-in's glyphs are found by what the text says: its collection's map, or its own. */
    static const char *const U[][2] = { { "GB1", "UniGB-UTF16-H" }, { "CNS1", "UniCNS-UTF16-H" }, { "Japan1", "UniJIS-UTF16-H" }, { "Korea1", "UniKS-UTF16-H" }, { "KR", "UniAKR-UTF16-H" } };
    pk_obj *ord = pk_get(d, pk_get(d, df, "CIDSystemInfo"), "Ordering"), *tu = pk_get(d, o, "ToUnicode");
    const pk_cmap *cm = NULL;
    if (ord->type == PK_STRING) for (size_t i = 0; i < sizeof U / sizeof U[0]; i++) if (strcmp(ord->u.str.s, U[i][0]) == 0) cm = pk_named_cmap(d, U[i][1]);
    if (cm) f->cid2uni = pk_cmap_unicode(d, cm, 0, &f->n_cid2uni);
    else if (tu->type == PK_STREAM && (cm = pk_load_cmap(d, tu))) f->cid2uni = pk_cmap_unicode(d, cm, 1, &f->n_cid2uni);
    f->by_unicode = 1;
}

/* --- either ---------------------------------------------------------------------------------------------------------- */

pk_font *pk_load_font(pk_document *d, pk_obj *o) {
    o = pk_resolve(d, o);
    if (!pk_isdict(o)) return NULL;
    pk_font *f = pk_cache_get(d, o, 'F');
    if (f) return f;
    if (!(f = pk_aalloc(&d->a, sizeof *f))) return NULL;
    pk_cache_put(d, o, 'F', f);
    pk_obj *sub = pk_get(d, o, "Subtype");
    const char *base = pk_name(pk_get(d, o, "BaseFont"));
    if (pk_name_is(sub, "Type3")) {
        f->type3 = 1;
        f->procs = pk_get(d, o, "CharProcs");
        f->t3res = pk_get(d, o, "Resources");
        if (!pk_matrix_of(d, pk_get(d, o, "FontMatrix"), &f->t3m)) f->t3m = pk_scale(0.001, 0.001);
        simple(d, o, f, "", 4, 0, 1);
        for (int i = 0; i < 256; i++) f->width[i] = f->width[i] < 0 ? 0 : f->width[i] * 1000;       /* in its own space */
        return f;
    }
    pk_obj *df = pk_name_is(sub, "Type0") ? pk_at(d, pk_get(d, o, "DescendantFonts"), 0) : o, *desc = pk_get(d, df, "FontDescriptor");
    int flags = pk_toint(pk_get(d, desc, "Flags"), 0), tt = pk_name_is(pk_get(d, df, "Subtype"), "TrueType");
    static const char *const FF[3] = { "FontFile", "FontFile2", "FontFile3" };
    for (int i = 0; i < 3 && !f->face; i++) {
        pk_obj *s = pk_get(d, desc, FF[i]);
        size_t n = 0;
        uint8_t *b = s->type == PK_STREAM ? pk_load_stream(d, s, 0, &n, NULL) : NULL, *keep;
        if (b && (keep = pk_aalloc(&d->a, n + 4))) { memcpy(keep, b, n); f->face = open_face(d->ctx, keep, n); if (f->face && i == 1 && !pk_name_is(sub, "Type0")) tt = 1; }
        pk_free(d->ctx, b);
    }
    int embedded = f->face != NULL;
    if (has(base, "+") && strchr(base, '+') == base + 6) base += 7;                                     /* "ABCDEF+Name" */
    if (df != o) {
        if (!embedded) {
            pk_obj *ord = pk_get(d, pk_get(d, df, "CIDSystemInfo"), "Ordering");
            int cjk = ord->type == PK_STRING && strcmp(ord->u.str.s, "Identity") != 0 && strcmp(ord->u.str.s, "UCS") != 0;
            f->face = data_face(d->ctx, cjk ? "NotoSansCJK" : standin(base, flags, pk_num(pk_get(d, desc, "ItalicAngle")), pk_num(pk_get(d, desc, "FontWeight"))));
            f->substitute = !cjk;
        }
        composite(d, o, df, f, embedded);
        return f;
    }
    if (!embedded) {
        f->face = data_face(d->ctx, standin(has(base, "symbol") || has(base, "dingbat") ? "Times" : base, flags, pk_num(pk_get(d, desc, "ItalicAngle")), pk_num(pk_get(d, desc, "FontWeight"))));
        f->substitute = 1;
        tt = 0;
    }
    simple(d, o, f, base, flags, tt && embedded, embedded);
    return f;
}
