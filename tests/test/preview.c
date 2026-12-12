/* Image previews (ARCH-137, libs/openchimed/src/ocd/preview.c).
 *
 * What is proved here, on images made in memory (tests/test/preview_samples.h):
 *   - a JPEG, PNG or WebP larger than the inline box gets both rungs, in its
 *     own format, each fitted to its box with the aspect kept;
 *   - a small image gets none;
 *   - GIF, HEIC and an animated PNG pass through;
 *   - each bound refuses a crafted input: the byte cap, the pixel cap read
 *     from a header that claims a huge image (allocating nothing for it), and
 *     the time limit on an injected clock that moves;
 *   - a PDF gets both rungs of its first page, any one of its pages is drawn, under
 *     the same bounds, and one that is damaged, locked or short of pages is refused;
 *   - damaged input is refused, never crashed on;
 *   - the transfer worker's job reads an original from the store, makes and
 *     stores both rungs, and stores nothing for an image that gets none;
 *   - the rows: written only while the attachment stands, served behind the
 *     download's gate, kept from the orphan sweep, reclaimed under pressure
 *     before any attachment and with no tombstone, and gone with their
 *     attachment. */

#include "ocd/preview.h"
#include "preview_samples.h"
#include "check.h"
#include "testenv.h"
#include "ocd/dbwriter.h"
#include "ocd/xferpool.h"
#include "ocd/blobstore.h"
#include "ocw/protocol.h"

#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* The default limits with boxes a tenth of the size, so an image a few hundred
 * pixels across gets both rungs: what is made does not depend on the scale. */
static ocd_preview_limits small_boxes(void) {
    ocd_preview_limits lim;
    ocd_preview_limits_default(&lim);
    lim.inline_px = 48;
    lim.expanded_px = 160;
    return lim;
}

/* Both rungs made, in `mime`, each one decoding to the size it claims. */
static void check_made(const uint8_t *img, size_t len, uint32_t w, uint32_t h, const char *mime) {
    ocd_preview_limits lim = small_boxes();
    ocd_preview_set s;
    CHECK(ocd_preview_make(img, len, &lim, &s) == OCD_PREVIEW_MADE);
    CHECK(s.width == w && s.height == h);
    uint32_t want_w[2], want_h[2];
    ocd_preview_fit(w, h, lim.inline_px, &want_w[0], &want_h[0]);
    ocd_preview_fit(w, h, lim.expanded_px, &want_w[1], &want_h[1]);
    for (int i = 0; i < OCD_PREVIEW_RUNGS; i++) {
        CHECK(s.rung[i].data && s.rung[i].len > 0);
        CHECK(s.rung[i].mime && strcmp(s.rung[i].mime, mime) == 0);
        CHECK(s.rung[i].width == want_w[i] && s.rung[i].height == want_h[i]);
        uint32_t dw = 0, dh = 0;
        CHECK(ocd_preview_probe(s.rung[i].data, s.rung[i].len, &dw, &dh) == 0);
        CHECK(dw == want_w[i] && dh == want_h[i]);
        ocd_preview_set again;     /* a rung decodes: previewing it is no error */
        ocd_preview_status st = ocd_preview_make(s.rung[i].data, s.rung[i].len, &lim, &again);
        CHECK(st == OCD_PREVIEW_MADE || st == OCD_PREVIEW_SMALL);
        ocd_preview_set_free(&again);
    }
    CHECK(s.rung[0].len < len);   /* the point of it */
    ocd_preview_set_free(&s);
}

static void test_fit(void) {
    uint32_t w, h;
    ocd_preview_fit(4000, 3000, 480, &w, &h);  CHECK(w == 480 && h == 360);
    ocd_preview_fit(3000, 4000, 480, &w, &h);  CHECK(w == 360 && h == 480);
    ocd_preview_fit(300, 200, 480, &w, &h);    CHECK(w == 300 && h == 200);   /* never up */
    ocd_preview_fit(10000, 1, 480, &w, &h);    CHECK(w == 480 && h == 1);     /* never below 1 */
}

static void test_sniff(void) {
    size_t n;
    uint8_t *j = sample_jpeg(64, 64, &n);
    CHECK(j && ocd_preview_sniff(j, n) == OCD_IMG_JPEG);
    free(j);
    uint8_t *p = sample_png(64, 64, 0, &n);
    CHECK(p && ocd_preview_sniff(p, n) == OCD_IMG_PNG);
    free(p);
    uint8_t *w = sample_webp(64, 64, 0, &n);
    CHECK(w && ocd_preview_sniff(w, n) == OCD_IMG_WEBP);
    free(w);
    CHECK(ocd_preview_sniff((const uint8_t *)"GIF89a\x01\x00", 8) == OCD_IMG_GIF);
    CHECK(ocd_preview_sniff((const uint8_t *)"\0\0\0\x18" "ftypheic\0\0\0\0", 16) == OCD_IMG_HEIC);
    CHECK(ocd_preview_sniff((const uint8_t *)"hello", 5) == OCD_IMG_UNKNOWN);
    CHECK(ocd_preview_sniff((const uint8_t *)"%PDF-1.7\n", 9) == OCD_IMG_PDF);
    CHECK(ocd_preview_sniff((const uint8_t *)"From: x\r\n\r\n%PDF-1.7", 19) == OCD_IMG_PDF);
}

static void test_made_per_format(void) {
    ocd_preview_limits lim = small_boxes();
    size_t n;
    uint8_t *img = sample_jpeg(200, 150, &n);
    CHECK(img != NULL);
    if (img) check_made(img, n, 200, 150, "image/jpeg");
    free(img);

    img = sample_png(180, 90, 1, &n);
    CHECK(img != NULL);
    if (img) {
        check_made(img, n, 180, 90, "image/png");
        /* The alpha stays: the rung is colour type 6, RGBA. */
        ocd_preview_set s;
        CHECK(ocd_preview_make(img, n, &lim, &s) == OCD_PREVIEW_MADE);
        CHECK(s.rung[0].len > 25 && s.rung[0].data[25] == 6);
        ocd_preview_set_free(&s);
    }
    free(img);

    img = sample_png(100, 70, 0, &n);
    CHECK(img != NULL);
    if (img) {
        ocd_preview_set s;
        CHECK(ocd_preview_make(img, n, &lim, &s) == OCD_PREVIEW_MADE);
        CHECK(s.rung[0].len > 25 && s.rung[0].data[25] == 2);   /* RGB stays RGB */
        ocd_preview_set_free(&s);
    }
    free(img);

    img = sample_webp(240, 180, 0, &n);
    CHECK(img != NULL);
    if (img) check_made(img, n, 240, 180, "image/webp");
    free(img);

    img = sample_webp(240, 180, 1, &n);
    CHECK(img != NULL);
    if (img) {
        ocd_preview_set s;
        CHECK(ocd_preview_make(img, n, &lim, &s) == OCD_PREVIEW_MADE);
        /* Lossless in, lossless out: the VP8L chunk. */
        CHECK(s.rung[0].len > 16 && memcmp(s.rung[0].data + 12, "VP8L", 4) == 0);
        ocd_preview_set_free(&s);
    }
    free(img);
}

static void test_small_gets_none(void) {
    size_t n;
    uint8_t *img = sample_png(200, 120, 0, &n);
    ocd_preview_set s;
    CHECK(img && ocd_preview_make(img, n, NULL, &s) == OCD_PREVIEW_SMALL);
    CHECK(s.rung[0].data == NULL && s.rung[1].data == NULL);
    CHECK(s.width == 200 && s.height == 120);
    free(img);
    img = sample_jpeg(480, 480, &n);
    CHECK(img && ocd_preview_make(img, n, NULL, &s) == OCD_PREVIEW_SMALL);
    free(img);
}

static void test_passthrough(void) {
    ocd_preview_set s;
    static const uint8_t gif[] = "GIF89a\x10\x00\x10\x00\x80\x00\x00\xff\xff\xff\x00\x00\x00,"
                                 "\x00\x00\x00\x00\x10\x00\x10\x00\x00\x02\x02\x44\x01\x00;";
    CHECK(ocd_preview_make(gif, sizeof gif - 1, NULL, &s) == OCD_PREVIEW_PASSTHROUGH);
    CHECK(s.format == OCD_IMG_GIF && !s.rung[0].data);
    static const uint8_t heic[] = "\0\0\0\x18" "ftypheic\0\0\0\0mif1heic";
    CHECK(ocd_preview_make(heic, sizeof heic - 1, NULL, &s) == OCD_PREVIEW_PASSTHROUGH);
    CHECK(s.format == OCD_IMG_HEIC);
    CHECK(ocd_preview_make((const uint8_t *)"PK\x03\x04 a zip", 10, NULL, &s) == OCD_PREVIEW_PASSTHROUGH);

    /* An animated PNG: an acTL chunk put in after the IHDR. */
    size_t n;
    uint8_t *png = sample_png(1200, 800, 0, &n);
    CHECK(png != NULL);
    if (png) {
        static const uint8_t actl[20] = { 0, 0, 0, 8, 'a', 'c', 'T', 'L', 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0 };
        uint8_t *apng = malloc(n + sizeof actl);
        memcpy(apng, png, 33);                      /* signature + IHDR */
        memcpy(apng + 33, actl, sizeof actl);
        memcpy(apng + 33 + sizeof actl, png + 33, n - 33);
        CHECK(ocd_preview_make(apng, n + sizeof actl, NULL, &s) == OCD_PREVIEW_PASSTHROUGH);
        free(apng);
    }
    free(png);
}

static void test_byte_cap(void) {
    size_t n;
    uint8_t *img = sample_jpeg(1600, 1200, &n);
    ocd_preview_limits lim;
    ocd_preview_limits_default(&lim);
    lim.max_bytes = n - 1;
    ocd_preview_set s;
    CHECK(img && ocd_preview_make(img, n, &lim, &s) == OCD_PREVIEW_TOO_BIG);
    CHECK(!s.rung[0].data && !s.rung[1].data);
    lim.max_bytes = n;
    CHECK(img && ocd_preview_make(img, n, &lim, &s) == OCD_PREVIEW_MADE);
    ocd_preview_set_free(&s);
    free(img);
}

/* Decompression bombs: a header that claims more pixels than the cap, on a
 * file of a few hundred bytes. Refused from the header; nothing the size of
 * the claim is allocated (a 60000 x 60000 RGBA buffer is 14 GB, so a decode
 * that tried would fail here as out of memory, not as over the cap). */
static void test_pixel_cap(void) {
    ocd_preview_set s;
    size_t n;
    uint8_t *png = sample_png(600, 600, 0, &n);
    CHECK(png != NULL);
    if (png) {
        png[16] = 0; png[17] = 0; png[18] = 0xEA; png[19] = 0x60;   /* 60000 wide */
        png[20] = 0; png[21] = 0; png[22] = 0xEA; png[23] = 0x60;   /* 60000 high */
        CHECK(be32(png + 16) == 60000);
        CHECK(ocd_preview_make(png, n, NULL, &s) == OCD_PREVIEW_TOO_MANY_PX);
        CHECK(s.width == 60000 && s.height == 60000);
    }
    free(png);

    uint8_t *jpg = sample_jpeg(600, 600, &n);
    CHECK(jpg != NULL);
    if (jpg) {
        /* The SOF0 marker's height and width, both 65000. */
        for (size_t i = 0; i + 9 < n; i++)
            if (jpg[i] == 0xFF && jpg[i + 1] == 0xC0) {
                jpg[i + 5] = 0xFD; jpg[i + 6] = 0xE8;
                jpg[i + 7] = 0xFD; jpg[i + 8] = 0xE8;
                break;
            }
        CHECK(ocd_preview_make(jpg, n, NULL, &s) == OCD_PREVIEW_TOO_MANY_PX);
        CHECK(s.width == 65000 && s.height == 65000);
    }
    free(jpg);

    /* At the cap exactly it is made; one pixel over, refused. */
    ocd_preview_limits lim;
    ocd_preview_limits_default(&lim);
    uint8_t *img = sample_png(1000, 500, 0, &n);
    lim.max_pixels = 1000 * 500;
    CHECK(img && ocd_preview_make(img, n, &lim, &s) == OCD_PREVIEW_MADE);
    ocd_preview_set_free(&s);
    lim.max_pixels = 1000 * 500 - 1;
    CHECK(img && ocd_preview_make(img, n, &lim, &s) == OCD_PREVIEW_TOO_MANY_PX);
    free(img);
}

/* A clock that moves a second every time it is read. */
static uint64_t racing(void *ctx) {
    uint64_t *t = ctx;
    return *t += 1000;
}

static void test_time_limit(void) {
    size_t n;
    uint8_t *imgs[3];
    size_t lens[3];
    imgs[0] = sample_jpeg(160, 120, &n); lens[0] = n;
    imgs[1] = sample_png(160, 120, 0, &n); lens[1] = n;
    imgs[2] = sample_webp(160, 120, 0, &n); lens[2] = n;
    for (int i = 0; i < 3; i++) {
        CHECK(imgs[i] != NULL);
        if (!imgs[i]) continue;
        uint64_t t = 0;
        ocd_preview_limits lim = small_boxes();
        lim.timeout_ms = 5000;
        lim.clock_ms = racing;
        lim.clock_ctx = &t;
        ocd_preview_set s;
        CHECK(ocd_preview_make(imgs[i], lens[i], &lim, &s) == OCD_PREVIEW_TIMED_OUT);
        CHECK(!s.rung[0].data && !s.rung[1].data);
        CHECK(t <= 1000u * 20);     /* given up within a few looks past the limit */
        free(imgs[i]);
    }
}

static void test_damaged(void) {
    size_t n;
    ocd_preview_set s;
    uint8_t *j = sample_jpeg(1200, 900, &n);
    CHECK(j && ocd_preview_make(j, n / 3, NULL, &s) == OCD_PREVIEW_MALFORMED);   /* truncated */
    free(j);
    uint8_t *p = sample_png(1200, 900, 0, &n);
    if (p) {
        for (size_t i = 60; i < n && i < 400; i++) p[i] ^= 0x5A;              /* bad IDAT */
        CHECK(ocd_preview_make(p, n, NULL, &s) == OCD_PREVIEW_MALFORMED);
    }
    free(p);
    uint8_t *w = sample_webp(1200, 900, 0, &n);
    CHECK(w && ocd_preview_make(w, n / 2, NULL, &s) == OCD_PREVIEW_MALFORMED);
    free(w);
    CHECK(ocd_preview_make((const uint8_t *)"\xFF\xD8\xFF", 3, NULL, &s) == OCD_PREVIEW_MALFORMED);
    CHECK(ocd_preview_make((const uint8_t *)"\x89PNG\r\n\x1a\n", 8, NULL, &s) == OCD_PREVIEW_MALFORMED);
}

/* ---- PDFs (REQ-415, REQ-416) ------------------------------------------------ */

/* The colour at the middle of a page's square, in a PNG this daemon made: 'r', 'g', 'b'. */
static char square_in(const uint8_t *png, size_t n, uint32_t w, uint32_t h) {
    spng_ctx *c = spng_ctx_new(0);
    size_t sz = 0;
    uint8_t *px = NULL;
    char is = 0;
    if (c && spng_set_png_buffer(c, png, n) == 0 && spng_decoded_image_size(c, SPNG_FMT_RGB8, &sz) == 0 && sz == (size_t)w * h * 3 && (px = malloc(sz)) &&
        spng_decode_image(c, px, sz, SPNG_FMT_RGB8, 0) == 0) {
        const uint8_t *p = px + 3 * ((size_t)(h * 19 / 30) * w + w / 2);
        is = p[0] > 200 && p[1] < 50 ? 'r' : p[1] > 200 && p[0] < 50 ? 'g' : p[2] > 200 && p[0] < 50 ? 'b' : '?';
    }
    free(px);
    spng_ctx_free(c);
    return is;
}

static void test_pdf(void) {
    size_t n = 0;
    uint8_t *d = sample_pdf(3, &n);
    ocd_preview_limits lim = small_boxes();
    ocd_preview_set s;
    CHECK(d && ocd_preview_make(d, n, &lim, &s) == OCD_PREVIEW_MADE && s.format == OCD_IMG_PDF && s.width == 200 && s.height == 300);
    CHECK(s.rung[0].width == 32 && s.rung[0].height == 48 && s.rung[1].width == 107 && s.rung[1].height == 160);
    CHECK(strcmp(s.rung[0].mime, "image/png") == 0 && strcmp(s.rung[1].mime, "image/png") == 0);
    CHECK(square_in(s.rung[0].data, s.rung[0].len, 32, 48) == 'r' && square_in(s.rung[1].data, s.rung[1].len, 107, 160) == 'r');
    ocd_preview_set_free(&s);

    /* Any one page, and how many there are. */
    static const char WANT[3] = { 'r', 'g', 'b' };
    ocd_preview_rung r;
    uint32_t pages = 0;
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(ocd_preview_page(d, n, &lim, i, &r, &pages) == OCD_PREVIEW_MADE && pages == 3 && r.width == 107 && r.height == 160);
        CHECK(r.data && square_in(r.data, r.len, r.width, r.height) == WANT[i]);
        free(r.data);
    }
    /* None past the end, and nothing held for it; what is no PDF has no pages. */
    CHECK(ocd_preview_page(d, n, &lim, 3, &r, &pages) == OCD_PREVIEW_MALFORMED && pages == 3 && !r.data);
    CHECK(ocd_preview_page(d, n, &lim, UINT32_MAX, &r, &pages) == OCD_PREVIEW_MALFORMED && !r.data);
    CHECK(ocd_preview_page((const uint8_t *)"hello", 5, &lim, 0, &r, &pages) == OCD_PREVIEW_PASSTHROUGH && pages == 0);

    /* The bounds: bytes, pixels, and time on a clock that moves as it is read. */
    lim.max_bytes = n - 1;
    CHECK(ocd_preview_page(d, n, &lim, 0, &r, &pages) == OCD_PREVIEW_TOO_BIG);
    CHECK(ocd_preview_make(d, n, &lim, &s) == OCD_PREVIEW_TOO_BIG);
    lim = small_boxes();
    lim.max_pixels = 100 * 100;
    CHECK(ocd_preview_page(d, n, &lim, 0, &r, &pages) == OCD_PREVIEW_TOO_MANY_PX && !r.data);
    CHECK(ocd_preview_make(d, n, &lim, &s) == OCD_PREVIEW_TOO_MANY_PX && !s.rung[0].data);
    lim = small_boxes();
    uint64_t t = 0;
    lim.clock_ms = racing;
    lim.clock_ctx = &t;
    lim.timeout_ms = 1;
    CHECK(ocd_preview_page(d, n, &lim, 0, &r, &pages) == OCD_PREVIEW_TIMED_OUT && !r.data);
    CHECK(ocd_preview_make(d, n, &lim, &s) == OCD_PREVIEW_TIMED_OUT && !s.rung[0].data && !s.rung[1].data);
    /* While it draws, and not only before and after: a page with much on it looks at the
     * clock many more times than one with little, which is as tall. */
    lim.timeout_ms = UINT32_MAX;
    uint64_t looks[2] = { 0, 0 };
    for (int k = 0; k < 2; k++) {
        size_t cap = 400000, at = 0;
        char *big = malloc(cap);
        CHECK(big != NULL);
        if (!big) break;
        at += (size_t)snprintf(big, cap, "%%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj "
                                         "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 300]/Contents 4 0 R>>endobj 4 0 obj<</Length 1>>stream\n");
        for (int i = 0; i < (k ? 8000 : 1); i++) at += (size_t)snprintf(big + at, cap - at, "0 0 m 200 300 l 90 0 l f\n");
        at += (size_t)snprintf(big + at, cap - at, "endstream endobj trailer<</Root 1 0 R>>");
        t = 0;
        CHECK(ocd_preview_page((const uint8_t *)big, at, &lim, 0, &r, &pages) == OCD_PREVIEW_MADE);
        free(r.data);
        looks[k] = t / 1000;
        free(big);
    }
    CHECK(looks[1] > looks[0] + 100);
    lim = small_boxes();

    /* Cut short, with no pages, or locked by a password: none. */
    CHECK(ocd_preview_make((const uint8_t *)"%PDF-1.7\n", 9, &lim, &s) == OCD_PREVIEW_MALFORMED && !s.rung[0].data);
    static const char NONE[] = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[]/Count 0>>endobj trailer<</Root 1 0 R>>";
    CHECK(ocd_preview_make((const uint8_t *)NONE, sizeof NONE - 1, &lim, &s) == OCD_PREVIEW_MALFORMED);
    static const char LOCKED[] = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj 3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 9 9]>>endobj "
                                 "4 0 obj<</Filter/Standard/V 2/R 3/Length 128/P -44/O(0123456789abcdef0123456789abcdef)/U(0123456789abcdef0123456789abcdef)>>endobj trailer<</Root 1 0 R/Encrypt 4 0 R/ID[(a)(a)]>>";
    CHECK(ocd_preview_make((const uint8_t *)LOCKED, sizeof LOCKED - 1, &lim, &s) == OCD_PREVIEW_MALFORMED);
    CHECK(ocd_preview_page((const uint8_t *)LOCKED, sizeof LOCKED - 1, &lim, 0, &r, &pages) == OCD_PREVIEW_MALFORMED && pages == 0);
    free(d);
}

/* ---- the transfer worker's job ---------------------------------------------- */

/* Run what was submitted on this thread, as a worker would, and collect the
 * result. */
static ocd_xfer_job *await_job(ocd_xferpool *p) {
    ocd_xferpool_step(p);
    return ocd_xferpool_next_result(p);
}

static int put_blob(ocd_blobstore *bs, const char *key, const uint8_t *d, size_t n) {
    ocd_blob_writer *bw = ocd_blob_put_begin(bs, key, n);
    if (!bw) return -1;
    if (ocd_blob_put_chunk(bw, d, n) != 0) { ocd_blob_put_abort(bw); return -1; }
    return ocd_blob_put_commit(bw);
}

static ocd_xfer_job *preview_job(const char *key) {
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_PREVIEW, 0);
    j->attachment_id = 42;
    j->key = strdup(key);
    j->pv = calloc(1, sizeof *j->pv);
    j->pv->lim = small_boxes();
    for (int i = 0; i < OCD_PREVIEW_RUNGS; i++) {
        j->pv->keys[i] = malloc(strlen(key) + 3);
        sprintf(j->pv->keys[i], "%s-%d", key, i + 1);
    }
    return j;
}

static void test_worker(void) {
    char dir[256];
    CHECK(oc_test_mkdtemp("preview-pool", dir, sizeof dir) == 0);
    ocd_blobstore *bs = ocd_blobstore_open(dir, NULL);
    CHECK(bs != NULL);
    ocd_xferpool *p = bs ? ocd_xferpool_start(bs, 0) : NULL;   /* no workers: stepped here */
    CHECK(p != NULL);
    if (!p) { ocd_blobstore_close(bs); oc_test_rmtree(dir); return; }
    size_t n;
    uint8_t *big = sample_jpeg(200, 150, &n);
    CHECK(big && put_blob(bs, "aa01", big, n) == 0);
    free(big);

    /* Made: both rungs stored under their keys; the result comes back though
     * the job belongs to no connection. */
    ocd_xferpool_submit(p, preview_job("aa01"));
    ocd_xfer_job *j = await_job(p);
    CHECK(j && j->op == OCD_XFER_PREVIEW && j->rc == 0 && j->pv);
    if (j && j->pv) {
        CHECK(j->pv->status == OCD_PREVIEW_MADE && j->pv->stored);
        CHECK(j->pv->width == 200 && j->pv->height == 150);
        CHECK(j->pv->rung_w[0] == 48 && j->pv->rung_h[0] == 36);
        CHECK(j->pv->rung_w[1] == 160 && j->pv->rung_h[1] == 120);
        for (int i = 0; i < OCD_PREVIEW_RUNGS; i++) {
            uint64_t sz = 0;
            ocd_blob_reader *br = ocd_blob_get_begin(bs, j->pv->keys[i], &sz);
            CHECK(br && sz == j->pv->rung_size[i] && sz > 0);
            if (br) ocd_blob_get_close(br);
            CHECK(j->pv->rung_mime[i] && strcmp(j->pv->rung_mime[i], "image/jpeg") == 0);
        }
    }
    ocd_xfer_job_free(j);

    /* A small image: nothing stored, its size still known. */
    uint8_t *small = sample_png(40, 32, 0, &n);
    CHECK(small && put_blob(bs, "aa02", small, n) == 0);
    free(small);
    ocd_xferpool_submit(p, preview_job("aa02"));
    j = await_job(p);
    CHECK(j && j->pv && j->pv->status == OCD_PREVIEW_SMALL && !j->pv->stored);
    CHECK(j && j->pv && j->pv->width == 40 && j->pv->height == 32);
    uint64_t sz;
    ocd_blob_reader *br = ocd_blob_get_begin(bs, "aa02-1", &sz);
    CHECK(br == NULL);
    if (br) ocd_blob_get_close(br);
    ocd_xfer_job_free(j);

    /* Over the byte cap: refused before a byte of it is read. */
    big = sample_png(120, 90, 0, &n);
    CHECK(big && put_blob(bs, "aa03", big, n) == 0);
    free(big);
    ocd_xfer_job *cj = preview_job("aa03");
    cj->pv->lim.max_bytes = n - 1;          /* one byte short of the original */
    ocd_xferpool_submit(p, cj);
    j = await_job(p);
    CHECK(j && j->pv && j->pv->status == OCD_PREVIEW_TOO_BIG && !j->pv->stored);
    ocd_xfer_job_free(j);

    /* No such original: an error, and nothing stored. */
    ocd_xferpool_submit(p, preview_job("aa04"));
    j = await_job(p);
    CHECK(j && j->rc != 0 && j->pv && !j->pv->stored);
    ocd_xfer_job_free(j);

    ocd_xferpool_stop(p);
    ocd_blobstore_close(bs);
    oc_test_rmtree(dir);
}

/* ---- the rows ---------------------------------------------------------------- */

/* The writer's jobs done here, on this thread, and the next result. */
static ocd_dbres *db_wait(ocd_dbwriter *w) {
    ocd_dbwriter_seam_run(w);
    return ocd_dbwriter_next_result(w);
}

static void db_exec(sqlite3 *db, const char *sql) { CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK); }

static int64_t db_scalar(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* PREVIEW_STORE of both rungs of `aid`, keyed `key`-1 and `key`-2: the result. */
static ocd_dbres *store_rows(ocd_dbwriter *w, uint64_t aid, const char *key) {
    ocd_job *j = ocd_job_new(OCD_JOB_PREVIEW_STORE, 0);
    j->attachment_id = aid;
    j->pv_width = 4000; j->pv_height = 3000;
    j->pv_count = 2;
    for (int i = 0; i < 2; i++) {
        j->pv_keys[i] = malloc(strlen(key) + 3);
        sprintf(j->pv_keys[i], "%s-%d", key, i + 1);
        j->pv_mime[i] = strdup("image/jpeg");
        j->pv_w[i] = i ? 1600 : 480; j->pv_h[i] = i ? 1200 : 360;
        j->pv_size[i] = i ? 90000 : 9000;
    }
    ocd_dbwriter_submit(w, j);
    return db_wait(w);
}

static ocd_dbres *lookup(ocd_dbwriter *w, uint64_t user, uint64_t aid, uint8_t rung) {
    ocd_job *j = ocd_job_new(OCD_JOB_PREVIEW_LOOKUP, 21);
    j->user_id = user; j->attachment_id = aid; j->pv_rung = rung;
    ocd_dbwriter_submit(w, j);
    return db_wait(w);
}

static int lookup_err(ocd_dbwriter *w, uint64_t user, uint64_t aid, uint8_t rung) {
    ocd_dbres *r = lookup(w, user, aid, rung);
    int e = !r ? -1 : r->type == OCD_RES_PREVIEW_ERR ? (int)r->err_code : 0;
    if (r) ocd_dbres_free(r);
    return e;
}

/* A storage pass reclaiming at most `batch`: whether `key` was reclaimed, and
 * where in the pass's list. */
static int maint_reclaims(ocd_dbwriter *w, int evict, size_t batch, const char *key, size_t *at) {
    ocd_job *j = ocd_job_new(OCD_JOB_STORAGE_MAINT, 0);
    j->maint_grace_ms = 60ull * 60 * 1000; j->maint_batch = batch; j->maint_evict = evict;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *r = db_wait(w);
    CHECK(r && r->type == OCD_RES_STORAGE_MAINT);
    int found = 0;
    for (size_t i = 0; r && i < r->n_reclaim && !found; i++)
        if (r->reclaim[i].storage_key && strcmp(r->reclaim[i].storage_key, key) == 0) { found = 1; if (at) *at = i; }
    if (r) ocd_dbres_free(r);
    return found;
}

static void test_rows(void) {
    char dir[256], dbp[512];
    CHECK(oc_test_mkdtemp("preview-rows", dir, sizeof dir) == 0);
    oc_test_path(dbp, sizeof dbp, dir, "previews.db");
    ocd_dbwriter *w = ocd_dbwriter_seam_start_inline(dbp);
    CHECK(w != NULL);
    if (!w) { oc_test_rmtree(dir); return; }
    ocd_dbwriter_seam_set_pw_mem(w, 2048);
    uint64_t alice = ocd_dbwriter_register_local(w, "pv-alice", "pw", OCW_ROLE_OWNER, 1000);
    uint64_t bob   = ocd_dbwriter_register_local(w, "pv-bob", "pw", OCW_ROLE_MEMBER, 1000);
    CHECK(alice && bob);
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(dbp, &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    char sql[1024];
    /* 400: a sent picture in the general channel; 401: one in a private
     * channel bob is not in; 402: a picture with no previews. */
    db_exec(db, "INSERT INTO channels(id, kind, name, is_public, created_at_ms) VALUES(77, 'channel', 'private', 0, 1);");
    snprintf(sql, sizeof sql, "INSERT INTO channel_members(channel_id, user_id, joined_at_ms) VALUES(77, %llu, 1);",
             (unsigned long long)alice);
    db_exec(db, sql);
    snprintf(sql, sizeof sql,
             "INSERT INTO messages(id, channel_id, author_id, body, created_at_ms) VALUES(9101, %d, %llu, 'pic', 1);"
             "INSERT INTO messages(id, channel_id, author_id, body, created_at_ms) VALUES(9102, 77, %llu, 'pic', 1);"
             "INSERT INTO attachments(id, channel_id, message_id, uploader_id, storage_key, filename, mime, size,"
             " sha256, created_at_ms) VALUES"
             " (400, %d, 9101, %llu, '0190', 'a.jpg', 'image/jpeg', 5000000, x'00', 1),"
             " (401, 77, 9102, %llu, '0191', 'b.jpg', 'image/jpeg', 5000000, x'00', 1),"
             " (402, %d, 9101, %llu, '0192', 'c.jpg', 'image/jpeg', 5000, x'00', 1);",
             OCD_DEFAULT_CHANNEL, (unsigned long long)alice, (unsigned long long)alice,
             OCD_DEFAULT_CHANNEL, (unsigned long long)alice, (unsigned long long)alice,
             OCD_DEFAULT_CHANNEL, (unsigned long long)alice);
    db_exec(db, sql);

    /* Stored: the rows, and the original's size on the attachment. */
    ocd_dbres *r = store_rows(w, 400, "0190");
    CHECK(r && r->type == OCD_RES_PREVIEW_STORED && !r->pv_drop[0] && !r->pv_drop[1]);
    if (r) ocd_dbres_free(r);
    r = store_rows(w, 401, "0191");
    if (r) ocd_dbres_free(r);
    CHECK(db_scalar(db, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id = 400;") == 2);
    CHECK(db_scalar(db, "SELECT width * 10000 + height FROM attachments WHERE id = 400;") == 40003000);

    /* Served behind the download's gate; a rung never made is PREVIEW_MISSING. */
    r = lookup(w, bob, 400, 1);
    CHECK(r && r->type == OCD_RES_PREVIEW_META && r->pv_key && strcmp(r->pv_key, "0190-1") == 0);
    CHECK(r && r->pv_w == 480 && r->pv_h == 360 && r->pv_size == 9000 && r->pv_mime &&
          strcmp(r->pv_mime, "image/jpeg") == 0);
    if (r) ocd_dbres_free(r);
    r = lookup(w, bob, 400, 2);
    CHECK(r && r->type == OCD_RES_PREVIEW_META && r->pv_key && strcmp(r->pv_key, "0190-2") == 0 && r->pv_w == 1600);
    if (r) ocd_dbres_free(r);
    CHECK(lookup_err(w, bob, 401, 1) == OCW_ERR_FORBIDDEN);
    CHECK(lookup_err(w, alice, 401, 1) == 0);
    CHECK(lookup_err(w, bob, 402, 1) == OCW_ERR_PREVIEW_MISSING);
    CHECK(lookup_err(w, bob, 999, 1) == OCW_ERR_UNKNOWN_ATTACHMENT);

    /* Serving a rung makes it recently used. */
    db_exec(db, "UPDATE attachment_previews SET last_used_ms = 5;");
    ocd_job *j = ocd_job_new(OCD_JOB_PREVIEW_TOUCH, 0);
    j->attachment_id = 400; j->pv_rung = 1;
    ocd_dbwriter_submit(w, j);
    ocd_dbres *tr = db_wait(w);
    if (tr) ocd_dbres_free(tr);
    CHECK(db_scalar(db, "SELECT last_used_ms FROM attachment_previews WHERE attachment_id = 400 AND rung = 1;") > 5);
    CHECK(db_scalar(db, "SELECT last_used_ms FROM attachment_previews WHERE attachment_id = 400 AND rung = 2;") == 5);

    /* The orphan sweep leaves a preview's blob alone while its row stands. */
    uint8_t ref[2] = { 0, 0 };
    const char *keys[2] = { "0190-1", "0190-9" };
    CHECK(ocd_db_blob_referenced(dbp, keys, 2, ref) == 0 && ref[0] == 1 && ref[1] == 0);

    /* Without pressure the previews stay; under pressure the least recently
     * served goes first -- before any attachment, which stays, untombstoned. */
    CHECK(!maint_reclaims(w, 0, 64, "0190-2", NULL));
    CHECK(db_scalar(db, "SELECT COUNT(*) FROM attachment_previews;") == 4);
    size_t at = 99;
    CHECK(maint_reclaims(w, 1, 1, "0190-2", &at) && at == 0);
    CHECK(db_scalar(db, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id = 400 AND rung = 2;") == 0);
    CHECK(db_scalar(db, "SELECT reclaimed_at_ms FROM attachments WHERE id = 400;") == 0);
    CHECK(lookup_err(w, bob, 400, 2) == OCW_ERR_PREVIEW_MISSING);   /* the client falls back to the original */
    CHECK(lookup_err(w, bob, 400, 1) == 0);

    /* They go with their attachment, pressure or not; and previews finished
     * after it went are not recorded, their keys handed back for deletion. */
    db_exec(db, "UPDATE attachments SET reclaimed_at_ms = 1, reclaim_reason = 1 WHERE id = 400;");
    CHECK(maint_reclaims(w, 0, 64, "0190-1", NULL));
    CHECK(db_scalar(db, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id = 400;") == 0);
    CHECK(lookup_err(w, bob, 400, 1) == OCW_ERR_ATTACHMENT_GONE);
    r = store_rows(w, 400, "0190");
    CHECK(r && r->type == OCD_RES_PREVIEW_STORED && r->pv_drop[0] && r->pv_drop[1] &&
          strcmp(r->pv_drop[0], "0190-1") == 0 && strcmp(r->pv_drop[1], "0190-2") == 0);
    if (r) ocd_dbres_free(r);
    CHECK(db_scalar(db, "SELECT COUNT(*) FROM attachment_previews WHERE attachment_id = 400;") == 0);

    sqlite3_close(db);
    ocd_dbwriter_stop(w);
    oc_test_rmtree(dir);
}

int run_preview_tests(void) {
    printf("test_preview: the rungs per format, the fit, none for a small image, passthrough, "
           "the byte, pixel and time bounds, damaged input; the worker's job; the rows -- the gate, touch, "
           "kept from the orphan sweep, reclaimed first under pressure and with their attachment\n");
    test_fit();
    test_sniff();
    test_made_per_format();
    test_small_gets_none();
    test_passthrough();
    test_byte_cap();
    test_pixel_cap();
    test_time_limit();
    test_pdf();
    test_damaged();
    test_worker();
    test_rows();
    return failures;
}
