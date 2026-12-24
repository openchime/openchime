/* pdfkit's drawing (docs/details/PDFKIT.md §5): each fixture page is its committed picture
 * exactly, drawn directly and through a display list. */

#include "pdfpage.h"

static const char *const PAGES[] = {
    "paths",        /* joins, caps, dashes, both fill rules, curves, a hairline, a dot */
    "clip",         /* one inside another, both rules, undone by Q */
    "images",       /* 1 to 16 bits, Indexed, CMYK, stencils, both masks, a colour key, turned, shrunk, inline */
    "codecs",       /* pictures by DCT, JPEG 2000, CCITT and JBIG2 */
    "colors",       /* every colour space, and each kind of function */
    "shadings",     /* the seven types, and one as a pattern */
    "tiles",        /* coloured and not, scaled, along a stroke */
    "blend",        /* the sixteen modes */
    "groups",       /* isolated, knockout, both and neither */
    "softmask",     /* by luminosity, by alpha, through a function, over a backdrop, and taken off */
    "annotations",  /* placed by their matrices, by state, hidden, a highlight */
    "layers",       /* optional content, shown and not */
    "boxes",        /* cropped, turned, its unit larger */
};

static void test_pages(void) { for (size_t i = 0; i < sizeof PAGES / sizeof PAGES[0]; i++) CHECK(page_is(PAGES[i], NULL, NULL, 0)); }
static void test_display_list_matches_direct(void) { for (size_t i = 0; i < sizeof PAGES / sizeof PAGES[0]; i++) CHECK(page_is(PAGES[i], NULL, NULL, 1)); }

/* The four inks, and two over one another, are the colours a press gives, not the screen's own. */
static void test_inks(void) {
    static const struct { const char *ink; int r, g, b; } I[] = { { "1 0 0 0", 0, 174, 239 }, { "0 1 0 0", 236, 1, 140 }, { "0 0 1 0", 255, 241, 0 }, { "0 0 0 1", 35, 31, 32 }, { "0 1 1 0", 238, 28, 36 }, { "0 0 0 0", 255, 255, 255 } };
    for (size_t i = 0; i < sizeof I / sizeof I[0]; i++) {
        char d[600];
        int n = snprintf(d, sizeof d, "%%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj 3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 20 20]/Contents 4 0 R>>endobj "
                                      "4 0 obj<</Length 40>>stream\n%s k 0 0 20 20 re f\nendstream endobj trailer<</Root 1 0 R>>", I[i].ink);
        pk_context *c = pk_new_context(NULL);
        pk_err e = PK_OK;
        pk_pixmap *m = draw(c, (const uint8_t *)d, (size_t)n, NULL, 1, 0, &e, NULL);
        const uint8_t *p = m ? m->samples + 4 * (10 * 20 + 10) : NULL;
        CHECK(p && e == PK_OK && abs(p[0] - I[i].r) <= 3 && abs(p[1] - I[i].g) <= 3 && abs(p[2] - I[i].b) <= 3);
        if (m) pk_drop_pixmap(c, m);
        pk_drop_context(c);
    }
}

/* Plain, blended, then plain again over both: each is over all that came before it. */
static void test_order_kept(void) {
    static const char D[] = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj "
                            "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 40 10]/Contents 4 0 R/Resources<</ExtGState<</M<</BM/Multiply>>/N<</BM/Normal>>>>>>>>endobj "
                            "4 0 obj<</Length 130>>stream\n1 1 0 rg 0 0 30 10 re f /M gs 0 1 1 rg 10 0 20 10 re f /N gs 1 0 0 rg 20 0 20 10 re f /M gs 1 0 1 rg 35 0 5 10 re f\nendstream endobj trailer<</Root 1 0 R>>";
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    pk_pixmap *m = draw(c, (const uint8_t *)D, sizeof D - 1, NULL, 1, 0, &e, NULL);
    CHECK(m && e == PK_OK && dot(m, 5, 5, 255, 255, 0) && dot(m, 15, 5, 0, 255, 0) && dot(m, 25, 5, 255, 0, 0) && dot(m, 32, 5, 255, 0, 0) && dot(m, 37, 5, 255, 0, 0));
    if (m) pk_drop_pixmap(c, m);
    pk_drop_context(c);
}

int run_pdfkit_render_tests(void) {
    printf("pdfkit_render: paths, images, colour, shadings, patterns, transparency, annotations, layers, boxes\n");
    test_pages();
    test_display_list_matches_direct();
    test_inks();
    test_order_kept();
    return failures;
}
