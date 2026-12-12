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

int run_pdfkit_render_tests(void) {
    printf("pdfkit_render: paths, images, colour, shadings, patterns, transparency, annotations, layers, boxes\n");
    test_pages();
    test_display_list_matches_direct();
    return failures;
}
