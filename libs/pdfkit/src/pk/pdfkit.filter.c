/*
 * A stream's filters undone (ISO 32000-2 §7.4). A stream cut short or broken part way
 * gives what it had: that is what its reader would have shown.
 */
#include "pk/pdfkit.priv.h"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

int pk_flate(pk_context *c, const uint8_t *in, size_t n, size_t want, pk_buf *out) {
    size_t start = out->n;
    for (int raw = 0; raw < 2; raw++) {
        /* A zlib header, or none when it is not one. */
        if (!raw && (n < 2 || (in[0] & 15) != 8 || (in[0] << 8 | in[1]) % 31)) continue;
        tinfl_decompressor *t = pk_malloc(c, sizeof *t);
        uint8_t *win = pk_malloc(c, TINFL_LZ_DICT_SIZE);
        const uint8_t *p = in;
        size_t left = n, at = 0;
        int st = TINFL_STATUS_FAILED;
        if (t && win) {
            tinfl_init(t);
            for (;;) {
                size_t il = left, ol = TINFL_LZ_DICT_SIZE - at;
                st = tinfl_decompress(t, p, &il, win, win + at, &ol, raw ? 0 : TINFL_FLAG_PARSE_ZLIB_HEADER);
                p += il;
                left -= il;
                if (ol && pk_buf_add(c, out, win + at, ol) != 0) break;
                at = (at + ol) & (TINFL_LZ_DICT_SIZE - 1);
                if (st <= TINFL_STATUS_DONE || !pk_ok(c) || (want && out->n - start >= want)) break;
                if (st == TINFL_STATUS_NEEDS_MORE_INPUT && (!left || (!il && !ol))) break;
            }
        }
        pk_free(c, t);
        pk_free(c, win);
        if (out->n > start || st == TINFL_STATUS_DONE) return 0;
        if (raw || c->err) return -1;
    }
    return -1;
}

int pk_lzw(pk_context *c, const uint8_t *in, size_t n, int early, size_t want, pk_buf *out) {
    uint16_t prev[4096];
    uint8_t last[4096], first[4096], stack[4096];
    int next = 258, bits = 9, old = -1;
    uint32_t v = 0;
    int have = 0;
    size_t start = out->n;
    for (int i = 0; i < 256; i++) { last[i] = first[i] = (uint8_t)i; prev[i] = 0xFFFF; }
    for (size_t i = 0; ; ) {
        while (have < bits && i < n) { v = v << 8 | in[i++]; have += 8; }
        if (have < bits) return 0;
        int code = (int)(v >> (have - bits) & ((1u << bits) - 1));
        have -= bits;
        if (code == 256) { next = 258; bits = 9; old = -1; continue; }
        if (code == 257) return 0;
        if (code > next || (old < 0 && code > 255) || (code == next && old < 0)) return out->n > start ? 0 : -1;
        int k = 0, w = code == next ? old : code;
        if (code == next) stack[k++] = first[old];
        for (; w != 0xFFFF && k < 4096; w = prev[w]) stack[k++] = last[w];
        while (k) if (pk_buf_byte(c, out, stack[--k]) != 0) return -1;
        if (old >= 0 && next < 4096) {
            prev[next] = (uint16_t)old;
            first[next] = first[old];
            last[next] = code == next ? first[old] : first[code];
            next++;
        }
        old = code;
        if (next + early >= 2048) bits = 12; else if (next + early >= 1024) bits = 11; else if (next + early >= 512) bits = 10; else bits = 9;
        if ((want && out->n - start >= want) || ((i & 1023) == 0 && !pk_ok(c))) return 0;
    }
}

static int ascii_hex(pk_context *c, const uint8_t *in, size_t n, pk_buf *out) {
    int hi = -1;
    for (size_t i = 0; i < n && in[i] != '>'; i++) {
        int v = hexv(in[i]);
        if (v < 0) continue;
        if (hi < 0) hi = v; else { if (pk_buf_byte(c, out, hi << 4 | v) != 0) return -1; hi = -1; }
    }
    return hi >= 0 ? pk_buf_byte(c, out, hi << 4) : 0;
}

static int ascii_85(pk_context *c, const uint8_t *in, size_t n, pk_buf *out) {
    uint32_t v = 0;
    int k = 0;
    for (size_t i = 0; i < n && in[i] != '~'; i++) {
        int ch = in[i];
        if (ch == 'z' && !k) { if (pk_buf_add(c, out, "\0\0\0\0", 4) != 0) return -1; continue; }
        if (ch < '!' || ch > 'u') continue;
        v = v * 85 + (uint32_t)(ch - '!');
        if (++k == 5) {
            uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
            if (pk_buf_add(c, out, b, 4) != 0) return -1;
            v = 0; k = 0;
        }
    }
    if (k > 1) {
        for (int i = k; i < 5; i++) v = v * 85 + 84;
        for (int i = 0; i < k - 1; i++) if (pk_buf_byte(c, out, (int)(v >> (24 - 8 * i) & 255)) != 0) return -1;
    }
    return 0;
}

static int run_length(pk_context *c, const uint8_t *in, size_t n, pk_buf *out) {
    for (size_t i = 0; i < n && in[i] != 128; ) {
        size_t l = in[i++];
        if (l < 128) { l++; if (l > n - i) l = n - i; if (pk_buf_add(c, out, in + i, l) != 0) return -1; i += l; }
        else if (i < n) { uint8_t run[128]; memset(run, in[i++], sizeof run); if (pk_buf_add(c, out, run, 257 - l) != 0) return -1; }
    }
    return 0;
}

/* --- predictors (§7.4.4.4) ------------------------------------------------------------------------ */

static int predict(pk_document *d, pk_obj *parms, pk_buf *b) {
    pk_context *c = d->ctx;
    int p = pk_toint(pk_get(d, parms, "Predictor"), 1), colors = pk_toint(pk_get(d, parms, "Colors"), 1), bpc = pk_toint(pk_get(d, parms, "BitsPerComponent"), 8),
        cols = pk_toint(pk_get(d, parms, "Columns"), 1);
    if (p < 2) return 0;
    if (colors < 1 || colors > 64 || cols < 1 || cols > 1 << 26 || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16)) return -1;
    size_t row = ((size_t)cols * (size_t)colors * (size_t)bpc + 7) / 8, bpp = (size_t)(colors * bpc + 7) / 8;
    if (p == 2) {
        for (size_t at = 0; at < b->n && pk_ok(c); at += row) {
            uint8_t *r = b->p + at;
            size_t n = b->n - at < row ? b->n - at : row;
            if (bpc == 8) for (size_t i = bpp; i < n; i++) r[i] = (uint8_t)(r[i] + r[i - bpp]);
            else if (bpc == 16) for (size_t i = bpp; i + 1 < n; i += 2) { int v = (r[i] << 8 | r[i + 1]) + (r[i - bpp] << 8 | r[i - bpp + 1]); r[i] = (uint8_t)(v >> 8); r[i + 1] = (uint8_t)v; }
            else {
                int left[64] = { 0 }, mask = (1 << bpc) - 1;
                for (size_t k = 0; k < (size_t)cols * (size_t)colors && k * (size_t)bpc / 8 < n; k++) {
                    size_t bit = k * (size_t)bpc;
                    int sh = 8 - bpc - (int)(bit & 7), v = ((r[bit / 8] >> sh) + left[k % (size_t)colors]) & mask;
                    left[k % (size_t)colors] = v;
                    r[bit / 8] = (uint8_t)((r[bit / 8] & ~(mask << sh)) | v << sh);
                }
            }
        }
        return 0;
    }
    /* PNG's, a row's own said at its front. In place: what is written is behind what is read. */
    uint8_t *up = pk_calloc(c, row + bpp, 1), *cur = pk_calloc(c, row + bpp, 1);
    size_t o = 0;
    if (!up || !cur) { pk_free(c, up); pk_free(c, cur); return -1; }
    for (size_t at = 0; at < b->n && pk_ok(c); at += row + 1) {
        int t = b->p[at];
        size_t n = b->n - at - 1 < row ? b->n - at - 1 : row;
        uint8_t *r = cur + bpp, *u = up + bpp;
        memset(r, 0, row);
        memcpy(r, b->p + at + 1, n);
        for (size_t i = 0; i < n; i++) {
            int a = r[(ptrdiff_t)i - (ptrdiff_t)bpp], bb = u[i], cc = u[(ptrdiff_t)i - (ptrdiff_t)bpp], v = 0;
            if (t == 1) v = a;
            else if (t == 2) v = bb;
            else if (t == 3) v = (a + bb) / 2;
            else if (t == 4) { int q = a + bb - cc, pa = q > a ? q - a : a - q, pb = q > bb ? q - bb : bb - q, pc = q > cc ? q - cc : cc - q; v = pa <= pb && pa <= pc ? a : pb <= pc ? bb : cc; }
            r[i] = (uint8_t)(r[i] + v);
        }
        memcpy(b->p + o, r, n);
        o += n;
        uint8_t *s = up; up = cur; cur = s;
    }
    b->n = o;
    pk_free(c, up);
    pk_free(c, cur);
    return 0;
}

/* --- all of them ------------------------------------------------------------------------------------- */

static int one(pk_document *d, const char *f, pk_obj *parms, const uint8_t *in, size_t n, size_t want, pk_buf *out, pk_imginfo *info) {
    pk_context *c = d->ctx;
    #define F(a, b) (strcmp(f, a) == 0 || strcmp(f, b) == 0)
    if (F("FlateDecode", "Fl") || F("LZWDecode", "LZW")) {
        int pred = pk_toint(pk_get(d, parms, "Predictor"), 1), early = pk_toint(pk_get(d, parms, "EarlyChange"), 1);
        /* A row's predictor bytes are more than was asked for. */
        size_t w = want && pred >= 2 ? want + want / 2 + 4096 : want;
        int rc = f[0] == 'F' ? pk_flate(c, in, n, w, out) : pk_lzw(c, in, n, early != 0, w, out);
        return rc ? rc : predict(d, parms, out);
    }
    if (F("ASCIIHexDecode", "AHx")) return ascii_hex(c, in, n, out);
    if (F("ASCII85Decode", "A85")) return ascii_85(c, in, n, out);
    if (F("RunLengthDecode", "RL")) return run_length(c, in, n, out);
    if (F("CCITTFaxDecode", "CCF")) {
        pk_obj *b1 = pk_get(d, parms, "BlackIs1"), *al = pk_get(d, parms, "EncodedByteAlign"), *eol = pk_get(d, parms, "EndOfLine");
        pk_ccitt_params p = { pk_toint(pk_get(d, parms, "K"), 0), pk_toint(pk_get(d, parms, "Columns"), 1728), pk_toint(pk_get(d, parms, "Rows"), 0), b1->type == PK_BOOL && b1->u.i,
                              al->type == PK_BOOL && al->u.i, eol->type == PK_BOOL && eol->u.i, NULL };
        if (!p.rows && info && info->h) p.rows = info->h;
        return pk_ccitt(c, in, n, &p, out);
    }
    if (F("JBIG2Decode", "JBIG2Decode")) {
        pk_obj *g = pk_get(d, parms, "JBIG2Globals");
        size_t gn = 0;
        uint8_t *gb = g->type == PK_STREAM ? pk_load_stream(d, g, 0, &gn, NULL) : NULL;
        int rc = pk_jbig2(c, in, n, gb, gn, out);
        pk_free(c, gb);
        return rc;
    }
    if (F("DCTDecode", "DCT")) return pk_dct(c, in, n, pk_toint(pk_get(d, parms, "ColorTransform"), -1), out, info);
    if (F("JPXDecode", "JPXDecode")) return pk_jpx(c, in, n, out, info);
    if (F("Crypt", "Crypt")) return pk_buf_add(c, out, in, n);         /* Identity; its own name was seen to before */
    #undef F
    return -1;
}

uint8_t *pk_run_filters(pk_document *d, pk_obj *dict, const uint8_t *in, size_t n, size_t want, size_t *len, pk_imginfo *info) {
    pk_context *c = d->ctx;
    pk_obj *f = pk_get2(d, dict, "Filter", "F"), *p = pk_get2(d, dict, "DecodeParms", "DP");
    pk_buf b = { 0 };
    int k = f->type == PK_NAME ? 1 : pk_len(f);
    if (k > 16) k = 16;
    if (!k) { if (pk_buf_add(c, &b, in, want && want < n ? want : n) != 0 || (!b.p && !(b.p = pk_malloc(c, 1)))) { pk_buf_drop(c, &b); return NULL; } *len = b.n; return b.p; }
    for (int i = 0; i < k; i++) {
        pk_obj *nm = f->type == PK_NAME ? f : pk_at(d, f, i), *pm = p->type == PK_ARRAY ? pk_at(d, p, i) : p;
        pk_buf o = { 0 };
        int rc = one(d, pk_name(nm), pm, i ? b.p : in, i ? b.n : n, i == k - 1 ? want : 0, &o, info);
        pk_buf_drop(c, &b);
        if (rc != 0 && !o.n) { pk_buf_drop(c, &o); return NULL; }
        b = o;
        if (!b.p && !(b.p = pk_malloc(c, 1))) return NULL;
        if (!pk_ok(c)) break;
    }
    *len = b.n;
    return b.p;
}

uint8_t *pk_load_stream(pk_document *d, pk_obj *s, size_t want, size_t *len, pk_imginfo *info) {
    *len = 0;
    if (s->type != PK_STREAM) return NULL;
    const uint8_t *in = s->u.dict.data;
    size_t n = s->u.dict.len;
    /* Encrypted, unless it is one of the streams that are not (§7.6.2). */
    if (d->crypt && s->u.dict.num > 0 && d->aes_stm >= 0 && !pk_name_is(pk_get(d, s, "Type"), "XRef") && !(d->plain_meta && pk_name_is(pk_get(d, s, "Type"), "Metadata"))) {
        pk_obj *f = pk_get(d, s, "Filter");
        if (!pk_name_is(f, "Crypt") && !pk_name_is(pk_at(d, f, 0), "Crypt")) {
            /* Into an arena of its own: it goes when the filters have read it. */
            pk_arena keep = d->a, own = { d->ctx, NULL };
            uint8_t *plain = NULL;
            d->a = own;
            long k = pk_decrypt(d, s->u.dict.num, s->u.dict.gen, d->aes_stm, in, n, &plain);
            own = d->a;
            d->a = keep;
            uint8_t *r = k >= 0 ? pk_run_filters(d, s, plain, (size_t)k, want, len, info) : NULL;
            pk_arena_drop(&own);
            return r;
        }
    }
    return pk_run_filters(d, s, in, n, want, len, info);
}
