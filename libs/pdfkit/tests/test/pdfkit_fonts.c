/* pdfkit's text (docs/details/PDFKIT.md §6): fonts in the file, of every kind, and what stands in
 * for one that is not. embedded.pdf's letters are our own, drawn by hand in each format. */

#include "pdfpage.h"

static char g_asked[16][32];
static int g_n_asked;
static const uint8_t *asking(void *ctx, const char *name, size_t *len) {
    if (g_n_asked < 16) snprintf(g_asked[g_n_asked++], sizeof g_asked[0], "%s", name);
    return pk_bundled_data(ctx, name, len);
}
static int asked(const char *name) { for (int i = 0; i < g_n_asked; i++) if (strcmp(g_asked[i], name) == 0) return 1; return 0; }

static void test_embedded(void) {
    /* TrueType, Type 1, CFF, CID-keyed both ways by a CMap in the file, upright, Type 3: and nothing asked for. */
    g_n_asked = 0;
    CHECK(page_is("embedded", asking, NULL, 0) && g_n_asked == 0);
    CHECK(page_is("embedded", NULL, NULL, 1));
}

/* A page as people write them: headings, paragraphs, a list, a table and code, in black ink. */
static void test_page_of_text(void) {
    g_n_asked = 0;
    CHECK(page_is("text", asking, NULL, 0) && g_n_asked == 0);
    CHECK(page_is("text", NULL, NULL, 1));
}

static void test_standard_14(void) {
    g_n_asked = 0;
    CHECK(page_is("standard14", asking, NULL, 0));
    CHECK(asked("LiberationSans-Regular") && asked("LiberationSerif-BoldItalic") && asked("LiberationMono-Regular") && asked("LiberationSans-Bold") && asked("NotoSansSymbols2"));
    CHECK(page_is("render_modes", asking, NULL, 0));
}

static void test_cjk(void) {
    pk_bundle b = { NULL, 0 };
    uint8_t *f = slurp("libs/pdfkit/data/noto_sans_cjk_jp.otf", &b.cjk_len);
    b.cjk = f;
    CHECK(f != NULL);
    g_n_asked = 0;
    CHECK(page_is("cjk", asking, &b, 0));
    CHECK(asked("NotoSansCJK") && asked("cmaps"));
    free(f);
}

/* With no data at all, text is left out and said to be. */
static void test_no_data(void) {
    size_t n = 0;
    uint8_t *d = fixture("standard14.pdf", &n);
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    unsigned left = 0;
    pk_pixmap *m = draw(c, d, n, NULL, 1, 0, &e, &left);
    CHECK(m && e == PK_OK && left > 0);
    if (m) pk_drop_pixmap(c, m);
    pk_drop_context(c);
    free(d);
}

int run_pdfkit_fonts_tests(void) {
    printf("pdfkit_fonts: TrueType, Type 1, CFF, CID-keyed, Type 3, the standard 14, CJK, render modes\n");
    test_embedded();
    test_page_of_text();
    test_standard_14();
    test_cjk();
    test_no_data();
    return failures;
}
