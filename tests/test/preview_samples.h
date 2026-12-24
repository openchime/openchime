/* Images made in memory for the image-preview tests (tests/test/preview.c),
 * encoded with the same libraries the daemon decodes with: no image file is
 * checked in. Each returns a heap buffer the caller frees, or NULL. */
#ifndef OC_TEST_PREVIEW_SAMPLES_H
#define OC_TEST_PREVIEW_SAMPLES_H

#include <stddef.h>
#include <stdint.h>

/* A w x h JPEG of a smooth gradient. */
static inline uint8_t *sample_jpeg(uint32_t w, uint32_t h, size_t *len);
/* The same, progressive: in the ten scans an encoder writes, or with `each` a scan for
 * each of a block's coefficients, 190. */
static inline uint8_t *sample_jpeg_scans(uint32_t w, uint32_t h, int each, size_t *len);
/* A w x h PNG, RGBA with a transparent half when `alpha`, else RGB. */
static inline uint8_t *sample_png(uint32_t w, uint32_t h, int alpha, size_t *len);
/* A w x h WebP, lossless or lossy. */
static inline uint8_t *sample_webp(uint32_t w, uint32_t h, int lossless, size_t *len);
/* A PDF of `n` pages, each 200 by 300 points: "Page k", and a square that is red on the
 * first, green on the second, blue on the third and so on round. */
static inline uint8_t *sample_pdf(int n, size_t *len);


/* ---- the implementation, inlined: a test folder holds no helper .c ---- */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <spng.h>
#include <webp/encode.h>
/* Images made in memory for the image-preview tests; see preview_samples.h. */




/* Every pixel a function of its place, so a resize that misplaces rows shows. */
static inline uint8_t *pixels(uint32_t w, uint32_t h, int ch) {
    uint8_t *px = malloc((size_t)w * h * ch);
    if (!px) return NULL;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = px + ((size_t)y * w + x) * ch;
            p[0] = (uint8_t)(x * 255 / (w > 1 ? w - 1 : 1));
            p[1] = (uint8_t)(y * 255 / (h > 1 ? h - 1 : 1));
            p[2] = (uint8_t)((x + y) & 0xFF);
            if (ch == 4) p[3] = x < w / 2 ? 0 : 255;
        }
    return px;
}

typedef struct { struct jpeg_error_mgr pub; jmp_buf jmp; } jerr;
static inline void jfail(j_common_ptr c) { longjmp(((jerr *)c->err)->jmp, 1); }

static inline uint8_t *sample_jpeg_as(uint32_t w, uint32_t h, int scans, size_t *len) {
    uint8_t *volatile px = pixels(w, h, 3);   /* volatile: read after a longjmp */
    if (!px) return NULL;
    struct jpeg_compress_struct c;
    jerr e;
    c.err = jpeg_std_error(&e.pub);
    e.pub.error_exit = jfail;
    unsigned char *mem = NULL;
    unsigned long n = 0;
    if (setjmp(e.jmp)) { jpeg_destroy_compress(&c); free(mem); free(px); return NULL; }
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &mem, &n);
    c.image_width = w;
    c.image_height = h;
    c.input_components = 3;
    c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 90, TRUE);
    static jpeg_scan_info each[1 + 63 * 3];
    if (scans == 1) jpeg_simple_progression(&c);
    if (scans == 2) {
        each[0] = (jpeg_scan_info){ 3, { 0, 1, 2 }, 0, 0, 0, 0 };
        for (int i = 0; i < 63 * 3; i++) each[1 + i] = (jpeg_scan_info){ 1, { i % 3 }, 1 + i / 3, 1 + i / 3, 0, 0 };
        c.scan_info = each;
        c.num_scans = 1 + 63 * 3;
    }
    jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < h) {
        JSAMPROW row = px + (size_t)c.next_scanline * w * 3;
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    free(px);
    *len = n;
    return mem;
}
static inline uint8_t *sample_jpeg(uint32_t w, uint32_t h, size_t *len) { return sample_jpeg_as(w, h, 0, len); }
static inline uint8_t *sample_jpeg_scans(uint32_t w, uint32_t h, int each, size_t *len) { return sample_jpeg_as(w, h, each ? 2 : 1, len); }

static inline uint8_t *sample_png(uint32_t w, uint32_t h, int alpha, size_t *len) {
    int ch = alpha ? 4 : 3;
    uint8_t *px = pixels(w, h, ch);
    if (!px) return NULL;
    spng_ctx *ctx = spng_ctx_new(SPNG_CTX_ENCODER);
    struct spng_ihdr ihdr = { 0 };
    ihdr.width = w;
    ihdr.height = h;
    ihdr.bit_depth = 8;
    ihdr.color_type = alpha ? SPNG_COLOR_TYPE_TRUECOLOR_ALPHA : SPNG_COLOR_TYPE_TRUECOLOR;
    uint8_t *out = NULL;
    int err = 0;
    if (ctx && spng_set_option(ctx, SPNG_ENCODE_TO_BUFFER, 1) == 0 && spng_set_ihdr(ctx, &ihdr) == 0 &&
        spng_encode_image(ctx, px, (size_t)w * h * ch, SPNG_FMT_PNG, SPNG_ENCODE_FINALIZE) == 0)
        out = spng_get_png_buffer(ctx, len, &err);
    spng_ctx_free(ctx);
    free(px);
    if (err) { free(out); return NULL; }
    return out;
}

static inline uint8_t *sample_webp(uint32_t w, uint32_t h, int lossless, size_t *len) {
    uint8_t *px = pixels(w, h, 3);
    if (!px) return NULL;
    uint8_t *enc = NULL;
    size_t n = lossless ? WebPEncodeLosslessRGB(px, (int)w, (int)h, (int)w * 3, &enc)
                        : WebPEncodeRGB(px, (int)w, (int)h, (int)w * 3, 85.0f, &enc);
    free(px);
    if (!n) return NULL;
    uint8_t *out = malloc(n);
    if (out) memcpy(out, enc, n);
    WebPFree(enc);
    *len = n;
    return out;
}

static inline uint8_t *sample_pdf(int n, size_t *len) {
    size_t cap = 600 + (size_t)n * 400, at = 0;
    char *b = malloc(cap);
    if (!b) return NULL;
    at += (size_t)snprintf(b + at, cap - at, "%%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n2 0 obj<</Type/Pages/Count %d/Kids[", n);
    for (int i = 0; i < n; i++) at += (size_t)snprintf(b + at, cap - at, "%d 0 R ", 10 + 2 * i);
    at += (size_t)snprintf(b + at, cap - at, "]>>endobj\n3 0 obj<</Type/Font/Subtype/Type1/BaseFont/Helvetica-Bold>>endobj\n");
    for (int i = 0; i < n; i++) {
        char c[160];
        int l = snprintf(c, sizeof c, "%s rg 50 60 100 100 re f 0 g BT /F 28 Tf 40 230 Td (Page %d) Tj ET", i % 3 == 0 ? "1 0 0" : i % 3 == 1 ? "0 1 0" : "0 0 1", i + 1);
        at += (size_t)snprintf(b + at, cap - at, "%d 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 300]/Resources<</Font<</F 3 0 R>>>>/Contents %d 0 R>>endobj\n"
                                                 "%d 0 obj<</Length %d>>stream\n%s\nendstream endobj\n", 10 + 2 * i, 11 + 2 * i, 11 + 2 * i, l, c);
    }
    at += (size_t)snprintf(b + at, cap - at, "trailer<</Root 1 0 R/Size %d>>\n", 10 + 2 * n);
    *len = at;
    return (uint8_t *)b;
}

#endif
