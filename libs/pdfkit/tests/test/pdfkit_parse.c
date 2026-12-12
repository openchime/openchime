/* pdfkit's parser (docs/details/PDFKIT.md §3): files opened by each kind of
 * cross-reference, saved over, damaged and encrypted. Each fixture is one square of a
 * colour that says which revision was read. */

#include <string.h>

#include "pdfpage.h"

/* The colour of the square: 'r', 'g' or 'b'; 0 with *err. */
static char square(const char *name, const char *password, pk_err *err) {
    size_t n = 0;
    uint8_t *d = fixture(name, &n);
    pk_context *c = pk_new_context(NULL);
    *err = PK_OK;
    pk_pixmap *m = d ? draw(c, d, n, password, 1, 0, err, NULL) : NULL;
    char is = 0;
    if (m && !*err) is = dot(m, 50, 50, 255, 0, 0) ? 'r' : dot(m, 50, 50, 0, 255, 0) ? 'g' : dot(m, 50, 50, 0, 0, 255) ? 'b' : '?';
    if (m) pk_drop_pixmap(c, m);
    CHECK(pk_bytes_held(c) == 0);
    pk_drop_context(c);
    free(d);
    return is;
}

static void test_cross_references(void) {
    pk_err e;
    CHECK(square("classic.pdf", NULL, &e) == 'r');
    CHECK(square("streams.pdf", NULL, &e) == 'g');        /* the page itself is in an object stream */
    CHECK(square("updated.pdf", NULL, &e) == 'b');        /* red, saved as green, then as blue: the last is the file */
}

static void test_damaged(void) {
    pk_err e;
    CHECK(square("no_table.pdf", NULL, &e) == 'b');       /* text before it, no table, and lengths that are wrong */
    CHECK(square("wrong_table.pdf", NULL, &e) == 'g');    /* a table that points beside every object */
    /* Cut anywhere, it is read or refused, and nothing is kept of it. */
    size_t n = 0;
    uint8_t *d = fixture("streams.pdf", &n);
    CHECK(d != NULL);
    for (size_t k = 0; d && k < n; k += 7) {
        pk_context *c = pk_new_context(NULL);
        uint8_t *cut = malloc(k + 1);                     /* its own block, so a read past it is seen */
        memcpy(cut, d, k);
        pk_document *doc = pk_open_document(c, cut, k, NULL, &e);
        CHECK(doc || e != PK_OK);
        pk_drop_document(doc);
        CHECK(pk_bytes_held(c) == 0);
        pk_drop_context(c);
        free(cut);
    }
    free(d);
}

static void test_not_a_pdf(void) {
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    CHECK(pk_open_document(c, (const uint8_t *)"hello there", 11, NULL, &e) == NULL && e == PK_E_SYNTAX);
    CHECK(pk_open_document(c, (const uint8_t *)"", 0, NULL, &e) == NULL && e == PK_E_SYNTAX);
    pk_drop_context(c);
}

static void test_encrypted(void) {
    static const struct { const char *name; char is; } F[] = { { "rc4_40.pdf", 'r' }, { "rc4_128.pdf", 'g' }, { "aes_128.pdf", 'b' }, { "aes_256.pdf", 'r' } };
    pk_err e;
    for (size_t i = 0; i < sizeof F / sizeof F[0]; i++) {
        CHECK(square(F[i].name, "user", &e) == F[i].is);
        CHECK(square(F[i].name, "owner", &e) == F[i].is);
        CHECK(square(F[i].name, "wrong", &e) == 0 && e == PK_E_PASSWORD);
        CHECK(square(F[i].name, NULL, &e) == 0 && e == PK_E_PASSWORD);
    }
    CHECK(square("no_password.pdf", NULL, &e) == 'b');    /* encrypted, for anybody to open */
}

static void test_pages(void) {
    size_t n = 0;
    uint8_t *d = fixture("boxes.pdf", &n);
    pk_context *c = pk_new_context(NULL);
    pk_err e = PK_OK;
    pk_document *doc = pk_open_document(c, d, n, NULL, &e);
    CHECK(doc && pk_count_pages(doc) == 1);
    CHECK(pk_load_page(doc, 1, &e) == NULL && e == PK_E_RANGE);
    CHECK(pk_load_page(doc, -1, &e) == NULL && e == PK_E_RANGE);
    /* 120 by 80 shown of it, turned a quarter, at one and a half points to the unit. */
    pk_page *p = pk_load_page(doc, 0, &e);
    pk_rect r = pk_bound_page(p);
    CHECK(r.x0 == 0 && r.y0 == 0 && r.x1 == 120 && r.y1 == 180);
    pk_drop_page(p);
    pk_drop_document(doc);
    pk_drop_context(c);
    free(d);
}

int run_pdfkit_parse_tests(void) {
    printf("pdfkit_parse: cross-references, updates, damage, encryption, pages\n");
    test_cross_references();
    test_damaged();
    test_not_a_pdf();
    test_encrypted();
    test_pages();
    return failures;
}
